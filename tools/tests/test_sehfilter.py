"""droiddeck-sehfilter and session.log's writer under a Wine +seh flood (LOGFLOOD, log T013, Forza Horizon 6 under FEX:
18k c000001d exceptions/s on one thread, each continued by the game's vectored handler; session.log hit its 256 MB cap ~15 s in
and the rest of the run was never written). The first real fault must never be hidden: a c0000005 nobody continued, in the
middle of 50,000 continued c000001d, stays whole in session.log and in seh-digest.txt."""
import os
import re
import shutil
import signal
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "tools/linuxfs/sehfilter/sehfilter.c"
SESSION = ROOT / "tools/linuxfs/overlay/usr/local/bin/droiddeck-session"
CC = shutil.which("cc") or shutil.which("gcc")

HANDLER = "0000006FF4709848"


def continued_block(ts, tid, addr):
    """One exception as Wine +seh writes it under FEX (log T013 session.log:1042-1059), continued by the vectored handler."""
    p = "%s:0158:%s:" % (ts, tid)
    return "".join([
        p + "trace:seh:RtlInitializeExtendedContext2 context 000000000012D970, context_flags 0x10004b, context_ex 000000000012D968, compaction_mask ffffffffffffffff.\n",
        p + "trace:seh:RtlLocateExtendedFeature2 context_ex 000000000012DE40, feature_id 2, xstate_config 000000007FFE03D8, length 0000000000000000.\n",
        p + "warn:seh:dispatch_exception backtrace: --- Exception 0xc000001d.\n",
        p + "trace:seh:dispatch_exception code=c000001d (EXCEPTION_ILLEGAL_INSTRUCTION) flags=0 addr=%016X\n" % addr,
        p + "trace:seh:dispatch_exception rip=%016x rsp=000000000012eab8 rbp=000000000012ebc0 eflags=00000202\n" % addr,
        p + "trace:seh:dispatch_exception rax=0000000000000001 rbx=0000000001321b50 rcx=00000000013208f0 rdx=0000000001327870\n",
        p + "trace:seh:dispatch_exception rsi=0000000001f8c828 rdi=0000000000000000  r8=0000006fef390000  r9=0000000000000000\n",
        p + "trace:seh:dispatch_exception r10=0000006ff484c04f r11=0000000000000000 r12=00000000013208f0 r13=0000000000000000\n",
        p + "trace:seh:dispatch_exception r14=0000000001327870 r15=0000000000000001 mxcsr=00001fa0 cs=0033 ss=002b\n",
        p + "trace:seh:call_vectored_handlers calling handler at %s code=c000001d flags=0\n" % HANDLER,
        p + "trace:seh:RtlInitializeExtendedContext2 context 0000007FDFF9EEC0, context_flags 0x10000b, context_ex 0000007FDFF9EEB8, compaction_mask ffffffffffffffff.\n",
        p + "trace:seh:call_vectored_handlers handler at %s returned ffffffff\n" % HANDLER,
    ])


def fault_block(ts, tid):
    """A page fault no handler continued: the vectored handler says CONTINUE_SEARCH, the frame handlers decline, Wine gives up."""
    p = "%s:0158:%s:" % (ts, tid)
    return "".join([
        p + "warn:seh:dispatch_exception backtrace: --- Exception 0xc0000005.\n",
        p + "trace:seh:dispatch_exception code=c0000005 (EXCEPTION_ACCESS_VIOLATION) flags=0 addr=00000001400123AB\n",
        p + "trace:seh:dispatch_exception  info[0]=0000000000000000\n",
        p + "trace:seh:dispatch_exception  info[1]=0000000000000010\n",
        p + "trace:seh:dispatch_exception rip=00000001400123ab rsp=000000000012f6c8 rbp=000000000012f801 eflags=00000246\n",
        p + "trace:seh:call_vectored_handlers calling handler at %s code=c0000005 flags=0\n" % HANDLER,
        p + "trace:seh:call_vectored_handlers handler at %s returned 0\n" % HANDLER,
        p + "trace:seh:call_seh_handlers calling handler 00000001400A0000 (rec=000000000012DCF8, frame=12e710 context=000000000012D960, dispatch=000000000012D550)\n",
        p + "trace:seh:call_seh_handlers handler at 00000001400A0000 returned 1\n",
    ])


UNHANDLED = "wine: Unhandled page fault on read access to 0000000000000010 at address 00000001400123AB (thread 01b4), starting debugger...\n"
ADDRS = [0x6FF37FA290 + 7 * i for i in range(20)]
TIDS = ["01b4", "01a0", "015c"]


def flood(path, blocks=50_000, fault_at=25_000):
    """[blocks] continued c000001d on 3 threads and 20 addresses, the c0000005 fault after [fault_at] of them, other lines between."""
    with open(path, "w") as f:
        f.write("== droiddeck-session start\n")
        f.write("113370.000:0158:015c:trace:loaddll:build_module Loaded L\"C:\\\\Games\\\\ForzaHorizon6\\\\forzahorizon6.exe\" at 0000006FEF390000: native\n")
        for i in range(blocks):
            ts = "%.3f" % (113375.0 + i / 18000.0)
            if i == fault_at:
                f.write("E 1B4 Invalid instruction in entry block: 1400123AB\n")
                f.write(fault_block(ts, "01b4"))
                f.write(UNHANDLED)
            f.write(continued_block(ts, TIDS[i % 3], ADDRS[(i // 3) % 20]))
            if i % 5000 == 0:
                f.write("%s:0158:0228:err:sync:RtlpWaitForCriticalSection section 0x6FF9DA9390 wait timed out %d\n" % (ts, i))
        f.write("the last line\n")


def compile_filter(out):
    subprocess.run([CC, "-O2", "-Wall", "-Wextra", "-Werror", "-o", str(out), str(SOURCE)], check=True)


def log_redirect():
    """droiddeck-session's log writer, as in test_session_log.py: from its first line to the `exec > >(...)` that starts it."""
    lines = SESSION.read_text().splitlines()
    start = next(i for i, line in enumerate(lines) if re.match(r"\s*(dd=|session_log_writer\(\))", line))
    end = next(i for i in range(start, len(lines)) if re.match(r"\s*exec > >\(.*\) 2>&1$", lines[i]))
    return "\n".join(line.strip() if i in (start, end) else line for i, line in enumerate(lines[start:end + 1], start))


@unittest.skipUnless(CC, "no C compiler")
class SehFilterTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp())
        cls.bin = cls.tmp / "bin"
        cls.bin.mkdir()
        compile_filter(cls.bin / "droiddeck-sehfilter")
        cls.flood = cls.tmp / "flood.log"
        flood(cls.flood)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, True)

    def setUp(self):
        self.dir = Path(tempfile.mkdtemp(dir=self.tmp))
        self.log = self.dir / "session.log"

    def run_session(self, body, cap=None, path=True, timeout=120):
        script = "DD_LOG=%s\n%s%s\n%s\n" % (self.log, "DD_LOG_CAP=%d\n" % cap if cap else "", log_redirect(), body)
        env = dict(os.environ)
        if path:
            env["PATH"] = "%s:%s" % (self.bin, env["PATH"])
        with open(self.dir / "proot.log", "wb") as err:
            subprocess.run(["bash", "-c", script], timeout=timeout, check=False, env=env, stderr=err)

    def wait_for(self, text, path=None, seconds=20):
        path = path or self.log
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if path.exists() and text in path.read_text(errors="replace"):
                return True
            time.sleep(0.05)
        return False

    # The a player log shape through the real writer, at a 16 MB cap (the flood is ~76 MB, the fault ~38 MB in): before, dd wrote the
    # flood until the cap and the fault was never written; now the fault block is whole, in order, and the log stays small.
    def test_the_first_real_fault_survives_the_flood_in_session_log_and_the_digest(self):
        self.assertGreater(self.flood.stat().st_size, 64 << 20)  # ~76 MB; the fault ~38 MB in, past the 16 MB cap
        self.run_session("cat %s" % self.flood, cap=16 << 20)
        self.assertTrue(self.wait_for("the last line"), "session.log never got its last line (cap hit?)")
        text = self.log.read_text()
        fault = fault_block("%.3f" % (113375.0 + 25_000 / 18000.0), "01b4")
        self.assertIn(fault + UNHANDLED, text)
        self.assertLess(self.log.stat().st_size, 2 << 20)
        self.assertNotIn("reached its cap", text)
        # every line that is not seh passes byte for byte, in order
        want = [l for l in self.flood.read_text().splitlines(True) if ":seh:" not in l]
        got = [l for l in text.splitlines(True) if ":seh:" not in l and not l.startswith("== seh: ")]
        self.assertEqual(want, got)
        # the first 3 of every code+address stay in full (60 addresses x threads share: 20 addresses), the rest is counted
        for addr in ADDRS:
            self.assertGreaterEqual(text.count("code=c000001d (EXCEPTION_ILLEGAL_INSTRUCTION) flags=0 addr=%016X" % addr), 3)
        counted = sum(int(m) for m in re.findall(r"^== seh: 0158:\w+ c000001d x(\d+) more", text, re.M))
        kept = text.count("dispatch_exception code=c000001d")
        self.assertEqual(50_000, counted + kept)
        digest = self.dir / "seh-digest.txt"
        self.assertTrue(self.wait_for("c0000005", digest))
        d = digest.read_text()
        self.assertIn(fault, d)
        self.assertRegex(d, r"c0000005  x1  continued 0  not continued 1")
        self.assertRegex(d, r"c000001d  x50000  continued 50000  not continued 0  addresses 20")
        self.assertIn("forzahorizon6.exe+0x", d)
        self.assertLess(digest.stat().st_size, 256 << 10)
        self.assertEqual([], [p.name for p in self.dir.iterdir() if p.name.startswith(".")])

    def test_file_mode_digests_a_part_of_a_file(self):
        out = self.dir / "steam-1.log.seh-digest.txt"
        subprocess.run([str(self.bin / "droiddeck-sehfilter"), "--digest", str(out), "--no-output", "--label", "steam-1.log",
                        "--range", "0", str(self.flood.stat().st_size), str(self.flood)], check=True, timeout=60)
        d = out.read_text()
        self.assertIn(fault_block("%.3f" % (113375.0 + 25_000 / 18000.0), "01b4"), d)
        self.assertIn("exceptions digest of steam-1.log", d)
        before = out.stat().st_size
        subprocess.run([str(self.bin / "droiddeck-sehfilter"), "--digest", str(out), "--append", "--no-output",
                        "--range", "0", "100000", str(self.flood)], check=True, timeout=60)
        self.assertGreater(out.stat().st_size, before)

    def test_a_block_nothing_closes_goes_out_in_full(self):
        # the game froze inside its handler: the block's lines must reach session.log anyway (after 200 ms)
        p = self.dir / "open.txt"
        block = continued_block("1.000", "01b4", ADDRS[0])
        open_part = block[:block.index("call_vectored_handlers handler at")]
        open_part = open_part[:open_part.rindex("\n") + 1]
        p.write_text(open_part)
        self.run_session("cat %s; sleep 1" % p)
        self.assertTrue(self.wait_for("calling handler at"))
        self.assertIn(open_part, self.log.read_text())

    def test_without_the_binary_the_writer_is_as_before(self):
        self.run_session("echo plain; echo '1.0:0158:01b4:trace:seh:dispatch_exception code=c000001d flags=0 addr=1'", path=False)
        self.assertTrue(self.wait_for("addr=1"))
        self.assertEqual("plain\n1.0:0158:01b4:trace:seh:dispatch_exception code=c000001d flags=0 addr=1\n", self.log.read_text())
        self.assertFalse((self.dir / "seh-digest.txt").exists())

    def test_a_filter_that_dies_is_said_and_the_rest_is_written(self):
        body = ('echo before; sleep 0.5\n'
                'for p in $(ps -eo pid,args | grep "[d]roiddeck-sehfilter --digest %s" | awk \'{print $1}\'); do kill -9 $p; done\n'
                'sleep 0.3; for i in $(seq 1 20); do echo "after $i"; done' % self.dir)
        self.run_session(body)
        self.assertTrue(self.wait_for("after 20"))
        text = self.log.read_text()
        self.assertIn("before\n", text)
        self.assertIn("the seh filter stopped (status 137)", text)

    def test_a_teardown_signal_flushes_and_the_filter_goes_on(self):
        p = subprocess.Popen([str(self.bin / "droiddeck-sehfilter")], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        block = continued_block("1.000", "01b4", ADDRS[0])
        open_part = block[:block.index("call_vectored_handlers handler at")]
        p.stdin.write(open_part.encode())
        p.stdin.flush()
        time.sleep(0.05)
        p.send_signal(signal.SIGTERM)
        time.sleep(0.2)
        p.stdin.write(b"later\n")
        out, _ = p.communicate(timeout=10)
        self.assertEqual(0, p.returncode)
        self.assertEqual(open_part + "later\n", out.decode())

    def test_lines_without_a_newline_and_huge_lines_pass(self):
        p = subprocess.run([str(self.bin / "droiddeck-sehfilter")], input=b"x" * 200_000 + b"\nend", stdout=subprocess.PIPE, timeout=10)
        self.assertEqual(b"x" * 200_000 + b"\nend", p.stdout)


@unittest.skipUnless(CC, "no C compiler")
class ExitDiagDigestTest(unittest.TestCase):
    """exit-diag's Proton log under +seh (droiddeck-game-env EXIT_DIAG_ENV keeps +seh): steam-compatibility's cap cuts it at 32 MB
    keeping its start and last 4 MB; the c0000005 in the middle is cut away from the log but stays in its seh digest."""

    def setUp(self):
        import runpy
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        compile_filter(self.bin / "droiddeck-sehfilter")
        self.c = runpy.run_path(str(ROOT / "tools/linuxfs/overlay/usr/local/bin/steam-compatibility"))
        self.diag = self.tmp / "session/exit-diag"
        self.diag.mkdir(parents=True)
        self.log = self.diag / "steam-2483190.log"
        self.old_path = os.environ["PATH"]
        os.environ["PATH"] = "%s:%s" % (self.bin, self.old_path)
        self.addCleanup(os.environ.__setitem__, "PATH", self.old_path)

    def test_a_fault_cut_out_of_the_log_stays_in_its_digest(self):
        part = self.tmp / "flood.log"
        flood(part, blocks=12_000, fault_at=6_000)   # ~18 MB, the fault ~9 MB in
        data = part.read_bytes()
        mb = 1 << 20
        with open(self.log, "ab") as w:
            w.write(data[:3 * mb])   # past EXIT_DIAG_DIGEST_STEP: its first part is digested in full
            w.flush()
            self.c["cap_exit_diag_logs"](str(self.tmp / "session"), cap=8 * mb, head=1 * mb, tail=1 * mb)
            w.write(data[3 * mb:])
            w.flush()
            said = self.c["cap_exit_diag_logs"](str(self.tmp / "session"), cap=8 * mb, head=1 * mb, tail=1 * mb)
            w.write(b"after the cut\n")
        # ledger 341: the log is filtered in place now, so the continued c000001d flood collapses and it never reaches the cut;
        # the fault, which the cut alone used to lose, stays whole in the log itself (and in the digest, as before)
        self.assertEqual([], said)
        self.assertLess(self.log.stat().st_size, 2 * mb)
        self.assertIn(fault_block("%.3f" % (113375.0 + 6_000 / 18000.0), "01b4") + UNHANDLED, self.log.read_text())
        digest = (self.diag / "steam-2483190.log.seh-digest.txt").read_text()
        self.assertIn(fault_block("%.3f" % (113375.0 + 6_000 / 18000.0), "01b4"), digest)
        self.assertIn("exceptions digest of steam-2483190.log", digest)
        self.assertIn("== steam-2483190.log bytes ", digest)  # the second part, brief
        self.assertLess(len(digest), 256 << 10)
        state = int((self.diag / ".steam-2483190.log.digested").read_text())
        self.assertEqual(state, self.log.stat().st_size - len(b"after the cut\n"))
        tail = self.log.read_bytes()
        self.assertIn(b"\nthe last line\n", tail)   # count lines due at its end may follow it
        self.assertTrue(tail.endswith(b"\nafter the cut\n"))

    def test_without_the_binary_the_cap_is_as_before(self):
        os.environ["PATH"] = self.old_path
        self.log.write_bytes(b"x\n" * 100)
        self.assertEqual([], self.c["cap_exit_diag_logs"](str(self.tmp / "session")))
        self.assertEqual(["steam-2483190.log"], [p.name for p in self.diag.iterdir()])



@unittest.skipUnless(CC, "no C compiler")
class ProtonLogFilterTest(unittest.TestCase):
    """Ledger 341 (T53 pass 11-11, S10+ test53, Portal +seh with the exit diagnostics' PROTON_LOG=1 on, session 2026-11-11-23-steam):
    Proton redirects Wine's stderr into exit-diag/steam-400.log itself, so the session.log stream filter never saw it: 33,564,723 B
    in ~8 min (120,206 lines, 120,096 of them RtlUnwindEx/RtlRestoreContext traces, 0 count lines), cut at 32 MB, and its digest
    said 'collapsed in the log to count lines: 1193' about a file where nothing was collapsed. Its later parts' digest lines had no
    unwind counts ('exceptions 0, not continued 0'). Real trace lines (the Portal unwind fixture, same Proton build): the watcher's
    cap_exit_diag_logs runs between Proton's writes, as on the phone."""

    def setUp(self):
        import runpy
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        compile_filter(self.bin / "droiddeck-sehfilter")
        self.c = runpy.run_path(str(ROOT / "tools/linuxfs/overlay/usr/local/bin/steam-compatibility"))
        self.diag = self.tmp / "session/exit-diag"
        self.diag.mkdir(parents=True)
        self.log = self.diag / "steam-400.log"
        self.old_path = os.environ["PATH"]
        os.environ["PATH"] = "%s:%s" % (self.bin, self.old_path)
        self.addCleanup(os.environ.__setitem__, "PATH", self.old_path)

    HEADER = "======================\nProton: 1793491067 DroidDeck-Proton-11-11.10\nSteamGameId: 400\nCommand: ['hl2.exe']\n======================\n"

    def test_the_proton_log_is_filtered_like_session_log_and_nothing_is_lost(self):
        trace = "".join(fixture_lines("sehfilter_unwind_portal.log"))
        fault = fault_block("29990.000", "0140")
        said, unwinds = [], 0
        with open(self.log, "ab", buffering=0) as w:   # Proton's own handle: O_APPEND
            w.write(self.HEADER.encode())
            for piece in range(40):                    # ~12.8 MB in all, the watcher between Proton's writes
                body = trace * 10
                unwinds += 17 * 10
                if piece == 20:
                    body += "before the fault\n" + fault + UNHANDLED
                if piece == 30:
                    body += "0140:trace:seh:RtlUnwindEx code=80000026 fl"   # a line Proton has not finished yet
                elif piece == 31:
                    body = "ags=2 end_frame=00000001001FF110 target_ip=0000006FFC62DAAC\n" + body
                w.write(body.encode())
                said += self.c["cap_exit_diag_logs"](str(self.tmp / "session"))
            said += self.c["cap_exit_diag_logs"](str(self.tmp / "session"))
            w.write(b"after\n")
        text = self.log.read_text()
        written = 40 * len(trace) * 10
        self.assertEqual([], said)                                    # no 32 MB cut: it stays small
        self.assertLess(len(text), written * 0.15, "%d of %d bytes" % (len(text), written))
        first = "".join(unwind_blocks(fixture_lines("sehfilter_unwind_portal.log"))[0])
        self.assertTrue(text.startswith(self.HEADER + first), "Proton's header and the first trace are not whole at the start")
        self.assertIn("before the fault\n" + fault + UNHANDLED, text)  # the real fault: whole, in order, in the log itself
        self.assertTrue(text.endswith("after\n"))
        self.assertNotIn("code=80000026 fl\n", text)   # the line Proton had not finished was read whole, one part later
        self.assertNotIn("\nags=2 ", text)
        kept = text.count("RtlUnwindEx code=80000026")
        counted = sum(int(m) for m in re.findall(r"^== seh: \S+ unwind 80000026 x(\d+) more", text, re.M))
        self.assertEqual(unwinds + 1, kept + counted)                 # every trace kept or counted (+1: the split one)
        digest = (self.diag / "steam-400.log.seh-digest.txt").read_text()
        self.assertIn("collapsed in the log to count lines", digest)
        brief = re.findall(r"^== steam-400\.log bytes .*$", digest, re.M)
        self.assertTrue(brief)
        self.assertTrue(all("unwinds " in line for line in brief), brief)

    def test_a_digest_of_a_file_left_as_it_is_does_not_say_collapsed(self):
        trace = "".join(fixture_lines("sehfilter_unwind_portal.log")) * 20
        src = self.tmp / "steam-70.log"
        src.write_text(trace)
        digest = self.tmp / "d.txt"
        subprocess.run([str(self.bin / "droiddeck-sehfilter"), "--digest", str(digest), "--no-output", "--range", "0",
                        str(len(trace)), str(src)], check=True, timeout=30)
        text = digest.read_text()
        self.assertNotIn("collapsed in the log", text)
        self.assertIn("this file itself is not collapsed", text)
        self.assertEqual(trace, src.read_text())


FIXTURES = ROOT / "tools/tests/fixtures"


def fixture_lines(name):
    return (FIXTURES / name).read_text().splitlines(True)


def unwind_blocks(lines):
    """Real RtlUnwindEx traces split at their 'RtlUnwindEx code=' line (the fixtures hold whole traces, one thread)."""
    out = []
    for line in lines:
        if "trace:seh:RtlUnwindEx code=" in line:
            out.append([])
        out[-1].append(line)
    return out


@unittest.skipUnless(CC, "no C compiler")
class UnwindCollapseTest(unittest.TestCase):
    """T52 pass 11-11 (Portal, WINEDEBUG=+seh): 22,516 longjmp unwinds (code 80000026, RtlUnwindEx + RtlRestoreContext, ~15 lines
    each) were 338,542 of the 363,670 seh lines: 37 MB in 4.7 min, the 256 MB cap in ~30 min. The fixtures are real lines of such a
    run (log T038 steam-70.log, same Proton build): droiddeck-sehfilter collapses repeated unwinds like c000001d and keeps the first."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp())
        compile_filter(cls.tmp / "droiddeck-sehfilter")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, True)

    def run_filter(self, text, digest=None):
        args = [str(self.tmp / "droiddeck-sehfilter")] + (["--digest", str(digest)] if digest else [])
        p = subprocess.run(args, input=text.encode(), stdout=subprocess.PIPE, timeout=60, check=True)
        return p.stdout.decode()

    def test_repeated_longjmp_unwinds_are_counted_the_first_stays_whole(self):
        trace = fixture_lines("sehfilter_unwind_portal.log")
        blocks = unwind_blocks(trace)
        self.assertEqual(17, len(blocks))
        reps = 300
        text = "".join(trace) * reps
        out = self.run_filter(text)
        in_lines, out_lines = text.count("\n"), out.count("\n")
        self.assertLess(out_lines, in_lines * 0.05, "%d of %d lines" % (out_lines, in_lines))
        self.assertTrue(out.startswith("".join(blocks[0])), "the first unwind is not whole at the start")
        kept = out.count("RtlUnwindEx code=80000026")
        counted = sum(int(m) for m in re.findall(r"^== seh: \S+ unwind 80000026 x(\d+) more", out, re.M))
        self.assertEqual(17 * reps, kept + counted)
        self.assertGreaterEqual(kept, 3)
        self.assertIn("target_ip=0000006FFC62DAAC", out)

    def test_an_unwind_with_another_code_and_a_new_target_pass_whole(self):
        six = fixture_lines("sehfilter_unwind_6ba.log") + fixture_lines("sehfilter_unwind_other.log")
        portal = fixture_lines("sehfilter_unwind_portal.log")
        moved = [l.replace("0000006FFC62DAAC", "0000006FFC62EEEE") for l in portal[:16]]
        text = "".join(six) * 20 + "".join(portal) * 50 + "".join(moved)
        out = self.run_filter(text)
        self.assertEqual(20, out.count("RtlUnwindEx code=6ba"))   # not a longjmp: every one in full
        self.assertEqual(20, out.count("RtlUnwindEx code=40010006"))
        self.assertIn("".join(moved), out)                        # a target not seen before: whole

    def test_exceptions_pass_unchanged_between_unwinds(self):
        portal = fixture_lines("sehfilter_unwind_portal.log")
        fault = fault_block("29990.000", "0140")
        cont = continued_block("29990.100", "0140", ADDRS[0])
        text = "".join(portal) * 40 + "before\n" + fault + UNHANDLED + "".join(portal) * 40 + cont * 400 + "".join(portal) * 40
        d = Path(tempfile.mkdtemp(dir=self.tmp)) / "seh-digest.txt"
        out = self.run_filter(text, d)
        self.assertIn("before\n" + fault + UNHANDLED, out)
        self.assertEqual(199, out.count("dispatch_exception code=c000001d"))   # unchanged: the first 200 exceptions of the session (the fault is one) in full
        got = [l for l in out.splitlines(True) if not l.startswith("== seh: ") and ":seh:Rtl" not in l and ":seh:" not in l]
        self.assertEqual(["before\n", UNHANDLED], got)
        dg = d.read_text()
        self.assertIn(fault, dg)
        self.assertRegex(dg, r"c0000005  x1  continued 0  not continued 1")
        self.assertRegex(dg, r"c000001d  x400  continued 400  not continued 0  addresses 1")
        self.assertRegex(dg, r"unwind 80000026 target_ip 6FFC62DAAC  x2040")

    def test_unwind_lines_of_the_unwind_channel_follow_their_trace_and_other_lines_pass(self):
        raw = fixture_lines("sehfilter_unwind_mixed.log")
        text = "".join(raw) * 30
        out = self.run_filter(text)
        want = [l for l in text.splitlines(True) if not (":trace:seh:" in l or ":trace:unwind:" in l)]
        got = [l for l in out.splitlines(True) if not (":trace:seh:" in l or ":trace:unwind:" in l or l.startswith("== seh: "))]
        self.assertEqual(want, got)       # FEX's own lines, loaddll: byte for byte, in order
        noise = lambda t: sum(1 for l in t.splitlines() if ":trace:seh:" in l or ":trace:unwind:" in l)
        self.assertLess(noise(out), noise(text) * 0.1)
        self.assertTrue(out.startswith("".join(raw[:raw.index(next(l for l in raw if "RtlUnwindEx code=80000026" in l))])))

    def test_an_unwind_nothing_closes_goes_out_in_full(self):
        trace = fixture_lines("sehfilter_unwind_portal.log")
        part = "".join(unwind_blocks(trace)[0][:5])   # cut in the middle: the game froze or the log ended
        self.assertEqual(part, self.run_filter(part))



@unittest.skipUnless(CC, "no C compiler")
class CaughtExceptionCollapseTest(unittest.TestCase):
    """Ledger 343 (T54 pass 11-11, S10+ test54, Balatro with WINEDEBUG=+seh, session 2026-11-11-36-steam / log T039): LuaJIT raises
    its error as exception e24c4a02 (RaiseException, one address 6FFF9F35F0) ~7 times a second; no vectored handler, lua51.dll's
    frame handler catches it and unwinds (RtlUnwindEx ... RtlRestoreContext). The filter kept every one whole as 'not continued':
    session.log 5,830,191 B / 55,229 lines in 4.5 min, digest 'not continued: 1896; collapsed 0'. The fixture is one of them, real
    lines (session.log:10061-10089, with the context-noise line before it). A caught exception repeats like 337's unwinds: the first
    of each code+address(+landing site) whole, then count lines; one no frame handler caught stays whole, always."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp())
        compile_filter(cls.tmp / "droiddeck-sehfilter")
        cls.block = "".join(fixture_lines("sehfilter_luajit_balatro.log"))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, True)

    def run_filter(self, text, digest=None):
        args = [str(self.tmp / "droiddeck-sehfilter")] + (["--digest", str(digest)] if digest else [])
        p = subprocess.run(args, input=text.encode(), stdout=subprocess.PIPE, timeout=60, check=True)
        return p.stdout.decode()

    def uncaught(self):
        """The same exception with no frame handler that unwinds it: Wine gives up on it."""
        lines = self.block.splitlines(True)
        cut = next(i for i, l in enumerate(lines) if "RtlUnwindEx code=" in l)
        return "".join(lines[1:cut]) + "wine: Unhandled exception 0xe24c4a02 in thread 144 at address 0000006FFF9F35F0 (thread 0144), starting debugger...\n"

    def test_caught_luajit_exceptions_are_counted_and_the_first_stay_whole(self):
        text = self.block * 1896
        d = Path(tempfile.mkdtemp(dir=self.tmp)) / "seh-digest.txt"
        out = self.run_filter(text, d)
        self.assertLess(len(out), len(text) * 0.15, "%d of %d bytes" % (len(out), len(text)))
        self.assertTrue(out.startswith(self.block), "the first exception is not whole at the start")
        kept = out.count("dispatch_exception code=e24c4a02")
        counted = sum(int(m) for m in re.findall(r"^== seh: \S+ e24c4a02 x(\d+) more", out, re.M))
        self.assertEqual(1896, kept + counted)
        self.assertGreater(counted, 1500)
        self.assertEqual(out.count("RtlRestoreContext returning to"), kept)   # every one kept, kept whole
        dg = d.read_text()
        self.assertRegex(dg, r"not continued: 1896 \(caught by a frame handler and unwound: 1896\); collapsed in the log to count lines: %d;" % counted)

    def test_a_new_code_or_address_passes_whole(self):
        moved = self.block.replace("addr=0000006FFF9F35F0", "addr=0000006FFF9F3600")
        other = self.block.replace("e24c4a02", "e06d7363")
        out = self.run_filter(self.block * 1000 + moved + self.block * 10 + other)
        whole = lambda b: b.split("\n", 1)[1]   # past the first 200 exceptions Wine's context-noise line before a block is left out
        self.assertIn(whole(moved), out)
        self.assertIn(whole(other), out)

    def test_an_exception_no_frame_handler_caught_stays_whole_and_in_the_digest(self):
        bad = self.uncaught()
        d = Path(tempfile.mkdtemp(dir=self.tmp)) / "seh-digest.txt"
        out = self.run_filter(self.block * 1000 + "before\n" + bad * 5 + self.block * 100, d)
        self.assertIn("before\n" + bad * 5, out)
        body = bad.split("wine: Unhandled")[0]   # the caught ones start the same; this one ends at the frame handler
        self.assertRegex(d.read_text(), re.escape(body) + r"(?:--|\n)")   # among the digest's 'not continued' in full


def _session_log_tests():
    import importlib.util
    spec = importlib.util.spec_from_file_location("session_log_cases", Path(__file__).with_name("test_session_log.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.SessionLogTest


@unittest.skipUnless(CC, "no C compiler")
class SessionLogWithFilterTest(_session_log_tests()):
    """test_session_log.py's writer cases (the last lines survive a kill, the cap holds, signals never stop it, a failing dd
    says why) again with droiddeck-sehfilter in front of the writer, as on the phone."""

    @classmethod
    def setUpClass(cls):
        cls.filter_dir = Path(tempfile.mkdtemp())
        compile_filter(cls.filter_dir / "droiddeck-sehfilter")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.filter_dir, True)

    def run_session(self, body, cap=None, path=None, timeout=60):
        path = "%s:%s" % (path, self.filter_dir) if path else str(self.filter_dir)
        return super().run_session(body, cap=cap, path=path, timeout=timeout)


if __name__ == "__main__":
    unittest.main()
