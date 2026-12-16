"""test30: the exit diagnostics' Proton log is size-guarded (T29 S10+: one Portal launch wrote 235 MB in 6 min), and Proton's crash
reports reach the session folder under Steam too (Steam sets PROTON_CRASH_REPORT_DIR=/tmp/proton_crashreports itself)."""
import os
from pathlib import Path
import runpy
import tempfile
import time
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
C = runpy.run_path(str(BIN / "steam-compatibility"))
MB = 1 << 20


def lines(n_bytes, tag):
    one = ("%s trace:seh:RtlUnwindEx calling handler 0000006FFC6CC830 (rec=00000001001FE458)\n" % tag).encode()
    return one * (n_bytes // len(one) + 1)


class ExitDiagCapTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.session = Path(self.tmp.name)
        self.diag = self.session / "exit-diag"
        self.diag.mkdir()
        self.log = self.diag / "steam-400.log"

    def cap(self):
        return C["cap_exit_diag_logs"](str(self.session), cap=8 * MB, head=1 * MB, tail=1 * MB)

    def test_a_log_over_the_cap_keeps_its_start_and_its_last_part_and_goes_on_from_zero(self):
        self.log.write_bytes(b"======================\nProton: experimental\n" + lines(4 * MB, "early"))
        writer = open(self.log, "ab")  # Proton opens it with "a": O_APPEND
        writer.write(lines(5 * MB, "late"))
        writer.flush()
        said = self.cap()
        self.assertEqual(1, len(said))
        self.assertIn("steam-400.log", said[0])
        self.assertIn("8 MB", said[0])
        head = (self.diag / "steam-400.log.head").read_bytes()
        self.assertTrue(head.startswith(b"======================\nProton: experimental\n"))
        self.assertLessEqual(len(head), 1 * MB)
        self.assertTrue(head.endswith(b"\n"))
        before = (self.diag / "steam-400.log.before-cut").read_bytes()
        self.assertLessEqual(len(before), 1 * MB + 200)
        self.assertIn(b"late trace:seh", before)
        self.assertTrue(before.rstrip().endswith(b"(rec=00000001001FE458)"))
        self.assertLess(self.log.stat().st_size, 4096)
        writer.write(b"after the cut\n")
        writer.flush()
        text = self.log.read_bytes()
        self.assertIn(b"cut by MaliBridge", text)
        self.assertTrue(text.endswith(b"after the cut\n"))  # O_APPEND: no hole, the next line follows the marker
        writer.close()

    def test_under_the_cap_nothing_changes_and_a_second_cut_keeps_the_first_start(self):
        self.log.write_bytes(lines(2 * MB, "small"))
        self.assertEqual([], self.cap())
        self.assertFalse((self.diag / "steam-400.log.head").exists())
        self.log.write_bytes(b"first start\n" + lines(9 * MB, "one"))
        self.assertEqual(1, len(self.cap()))
        with open(self.log, "ab") as f:
            f.write(lines(9 * MB, "two"))
        self.assertEqual([], self.cap())  # said once per file
        self.assertTrue((self.diag / "steam-400.log.head").read_bytes().startswith(b"first start\n"))
        self.assertIn(b"two trace", (self.diag / "steam-400.log.before-cut").read_bytes())
        self.assertLess(self.log.stat().st_size, 4096)

    def test_only_protons_logs_in_exit_diag_are_cut(self):
        other = self.diag / "400-1-at-exit.txt"
        other.write_bytes(lines(9 * MB, "x"))
        self.assertEqual([], self.cap())
        self.assertEqual(other.stat().st_size, len(lines(9 * MB, "x")))
        self.assertEqual([], C["cap_exit_diag_logs"](str(self.session / "missing")))

    def test_the_watchers_call_the_guard(self):
        self.assertIn('COMPAT["cap_exit_diag_logs"]', (BIN / "droiddeck-steam-compat").read_text())
        self.assertIn('c["cap_exit_diag_logs"]', (BIN / "droiddeck-proton-run").read_text())
        self.assertEqual(32 * MB, C["EXIT_DIAG_LOG_CAP"])


class DebugRootCapTest(unittest.TestCase):
    """Game debug logs on (droiddeck-game-debug: PROTON_LOG_DIR = the session folder itself): that Proton log had no cap at all,
    only exit-diag's copy was cut (upstream DroidDeck #3337 caps it head-only at 64 MiB). Ours: the same 32 MB rule as exit-diag
    (start kept once, the part before each cut kept, digest before the cut), and only once the file passes the cap: a debug log
    under it is left exactly as Proton wrote it."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.session = Path(self.tmp.name)
        self.log = self.session / "steam-123.log"

    def cap(self):
        return C["cap_exit_diag_logs"](str(self.session), cap=8 * MB, head=1 * MB, tail=1 * MB)

    def test_a_debug_log_over_the_cap_is_cut_like_exit_diag(self):
        self.log.write_bytes(b"======================\nProton: 11.0\n" + lines(4 * MB, "early"))
        writer = open(self.log, "ab")
        writer.write(lines(5 * MB, "late"))
        writer.flush()
        said = self.cap()
        self.assertEqual(1, len(said))
        self.assertIn("steam-123.log", said[0])
        self.assertIn("game debug logs", said[0])
        self.assertTrue((self.session / "steam-123.log.head").read_bytes().startswith(b"======================\nProton: 11.0\n"))
        self.assertIn(b"late trace:seh", (self.session / "steam-123.log.before-cut").read_bytes())
        self.assertLess(self.log.stat().st_size, 4096)
        writer.write(b"after the cut\n")
        writer.flush()
        self.assertTrue(self.log.read_bytes().endswith(b"after the cut\n"))
        writer.close()
        self.assertEqual([], self.cap())   # said once per file

    def test_a_debug_log_under_the_cap_and_other_files_stay_as_written(self):
        small = lines(2 * MB, "small")
        self.log.write_bytes(small)
        other = self.session / "session.log"
        other.write_bytes(lines(9 * MB, "x"))
        dxvk = self.session / "hl2_d3d11.log"
        dxvk.write_bytes(lines(9 * MB, "y"))
        self.assertEqual([], self.cap())
        self.assertEqual(small, self.log.read_bytes())
        self.assertFalse((self.session / "steam-123.log.head").exists())
        self.assertEqual(len(lines(9 * MB, "x")), other.stat().st_size)
        self.assertEqual(len(lines(9 * MB, "y")), dxvk.stat().st_size)

    def test_both_folders_are_capped_in_one_call(self):
        diag = self.session / "exit-diag"
        diag.mkdir()
        (diag / "steam-123.log").write_bytes(lines(9 * MB, "d"))
        self.log.write_bytes(lines(9 * MB, "r"))
        said = self.cap()
        self.assertEqual(2, len(said))
        self.assertLess((diag / "steam-123.log").stat().st_size, 4096)
        self.assertLess(self.log.stat().st_size, 4096)


class CrashReportsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.session = Path(self.tmp.name) / "session"
        self.session.mkdir()
        self.src = Path(self.tmp.name) / "proton_crashreports"
        self.src.mkdir()

    def collect(self, since, diag="1"):
        return C["collect_crash_reports"](str(self.session), str(self.src), since, {"DD_DIAG_ALL": diag})

    def test_text_reports_are_copied_and_binaries_named_with_their_size(self):
        start = time.time() - 10
        (self.src / "1234_hl2.exe.txt").write_text("Unhandled exception: page fault on read access\nBacktrace:\n=>0 0x1400\n")
        (self.src / "1234.dmp").write_bytes(b"MDMP\0\0" + bytes(5000))
        old = self.src / "old.txt"
        old.write_text("from an earlier session\n")
        os.utime(old, (start - 3600, start - 3600))
        line = self.collect(start)
        out = self.session / "proton-crash"
        self.assertIn("Unhandled exception", (out / "1234_hl2.exe.txt").read_text())
        self.assertFalse((out / "1234.dmp").exists())
        self.assertIn("1234.dmp 5006 bytes", (out / "binaries.txt").read_text())
        self.assertFalse((out / "old.txt").exists())
        self.assertIn("1 text", line)
        self.assertIn("1 binary", line)
        self.assertIsNone(self.collect(start))  # nothing new: nothing said, nothing copied twice

    def test_nothing_on_a_release_build_or_without_reports(self):
        (self.src / "a.txt").write_text("x\n")
        self.assertIsNone(self.collect(0, diag="0"))
        self.assertFalse((self.session / "proton-crash").exists())
        self.assertIsNone(C["collect_crash_reports"](str(self.session), str(self.src / "none"), 0, {"DD_DIAG_ALL": "1"}))

    def test_the_watchers_collect_at_each_run_end(self):
        self.assertIn('COMPAT["collect_crash_reports"]', (BIN / "droiddeck-steam-compat").read_text())
        self.assertIn('c["collect_crash_reports"]', (BIN / "droiddeck-proton-run").read_text())


if __name__ == "__main__":
    unittest.main()
