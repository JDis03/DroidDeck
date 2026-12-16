import os
import re
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

SESSION = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin/droiddeck-session"


def log_redirect():
    """droiddeck-session's log writer: from its first line (the writer function or `dd=`) to the `exec > >(...)` that starts it."""
    lines = SESSION.read_text().splitlines()
    start = next(i for i, line in enumerate(lines) if re.match(r"\s*(dd=|session_log_writer\(\))", line))
    end = next(i for i in range(start, len(lines)) if re.match(r"\s*exec > >\(.*\) 2>&1$", lines[i]))
    return "\n".join(line.strip() if i in (start, end) else line for i, line in enumerate(lines[start:end + 1], start))


class SessionLogTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.log = self.tmp / "session.log"
        self.stderr = self.tmp / "proot.log"

    def run_session(self, body, cap=None, path=None, timeout=60):
        script = "DD_LOG=%s\n%s%s\n%s\n" % (self.log, "DD_LOG_CAP=%d\n" % cap if cap else "", log_redirect(), body)
        env = dict(os.environ)
        if path:
            env["PATH"] = "%s:%s" % (path, env["PATH"])
        with open(self.stderr, "wb") as err:
            subprocess.run(["bash", "-c", script], timeout=timeout, check=False, env=env, stderr=err)

    def wait_for(self, text, seconds=10):
        """The writer runs on after the session's shell exits (it drains the pipe): wait for its last line."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if self.log.exists() and text in self.log.read_text():
                return
            time.sleep(0.05)

    def test_the_last_lines_survive_the_writer_being_killed(self):
        self.run_session('for i in $(seq 1 60); do echo "line $i"; done\nsleep 0.5\n'
                         'for p in $(pgrep -P $$); do kill -9 $(pgrep -P $p) $p 2>/dev/null; done')
        lines = self.log.read_text().splitlines()
        self.assertEqual(60, len(lines))
        self.assertEqual("line 60", lines[-1])

    def test_the_log_keeps_its_first_bytes_and_says_it_reached_its_cap(self):
        self.run_session("printf 'abcdefghij\\nklmnop\\n'\nsleep 0.5", cap=5)
        self.wait_for("cap")
        text = self.log.read_text()
        self.assertTrue(text.startswith("abcde"), text)
        self.assertNotIn("fghij", text)
        self.assertIn("session.log reached its cap of 5 bytes", text)
        self.assertIn("session.log reached its cap of 5 bytes", self.stderr.read_text())

    # T29 S10+ (Portal, diag on): GNU dd's count counts READS ("records", partial ones too), so count_bytes count=256 MB bs=64 KB
    # stopped after 4096 reads, ~15 s into the game's start burst, and `cat` threw the rest of the session away, silently.
    def test_many_small_writes_and_signals_never_stop_the_log(self):
        body = ('for i in $(seq 1 6000); do echo "line $i"; '
                '[ $((i % 1500)) = 0 ] && for p in $(pgrep -P $$); do kill -USR1 $p 2>/dev/null; kill -HUP $p 2>/dev/null; '
                'for q in $(pgrep -P $p); do kill -USR1 $q 2>/dev/null; done; done; done\n'
                'echo "the last line"')
        # one write per line: `echo` in a loop is a write(2) each, like Wine's per-line debug output
        self.run_session(body, timeout=120)
        self.wait_for("the last line")
        lines = self.log.read_text().splitlines()
        got = [line for line in lines if line.startswith("line ")]
        self.assertEqual(6000, len(got), "session.log stopped at %r" % (got[-1:],))
        self.assertEqual("the last line", [line for line in lines if not line.startswith("== ")][-1])

    def test_the_cap_holds_across_the_writers_passes(self):
        self.run_session('for i in $(seq 1 30000); do echo "line $i"; done', cap=100000, timeout=120)
        self.wait_for("cap of 100000")
        data = self.log.read_bytes()
        expected = b"".join(b"line %d\n" % i for i in range(1, 30001))[:100000]
        self.assertEqual(expected, data[:100000])
        self.assertIn(b"session.log reached its cap of 100000 bytes", data[100000:])

    def test_a_failing_writer_says_why_and_writes_again(self):
        fake = self.tmp / "bin"
        fake.mkdir()
        flag = self.tmp / "failed-once"
        real = shutil.which("dd")
        (fake / "gnudd").write_text(
            "#!/bin/bash\nif [ ! -e %s ]; then touch %s; head -c 10 >/dev/null; echo 'dd: error writing session.log: No space left on device' >&2; exit 1; fi\n"
            "exec %s \"$@\"\n" % (flag, flag, real))
        (fake / "gnudd").chmod(0o755)
        self.run_session('echo first; sleep 0.3; for i in $(seq 1 40); do echo "later $i"; sleep 0.1; done', path=str(fake), timeout=120)
        self.wait_for("later 40")
        text = self.log.read_text()
        self.assertIn("No space left on device", text)
        self.assertIn("later 40", text)
        self.assertIn("No space left on device", self.stderr.read_text())


    # Ledger 401 (11-17): two writers of finished pytest runs spun for hours at ~11 % CPU each: their session.log folder was
    # gone and their stdin at EOF, so dd failed every round and the back-off 'timeout $wait cat' returned at once (EOF), no wait, no end.
    def test_a_writer_whose_log_folder_is_gone_ends_when_its_input_ends(self):
        logdir = self.tmp / "logs"
        logdir.mkdir()
        self.log = logdir / "session.log"
        pids = self.tmp / "pids"
        self.run_session('echo first\nsleep 0.3\n'
                         'for p in $(pgrep -P $$); do echo $p; pgrep -P $p; done > %s\n'
                         'rm -rf %s' % (pids, logdir))
        alive = [int(x) for x in pids.read_text().split()]
        self.assertTrue(alive, "no writer pids found")
        def kill_left():
            for pid in alive:
                try:
                    os.kill(pid, 9)
                except OSError:
                    pass
        self.addCleanup(kill_left)
        end = time.monotonic() + 8
        while time.monotonic() < end:
            alive = [pid for pid in alive if os.path.exists("/proc/%d" % pid) and not open("/proc/%d/stat" % pid).read().split(") ")[1].startswith("Z")]
            if not alive:
                break
            time.sleep(0.2)
        self.assertEqual([], alive, "the log writer still runs 8 s after its input ended with its folder gone")

if __name__ == "__main__":
    unittest.main()
