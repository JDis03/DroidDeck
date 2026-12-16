"""The Steam client ended by a signal (log T045: launcher signal 11): session.log names the signal and the crash dumps Steam
wrote for it (names and sizes only; the dumps never leave the phone)."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
import unittest

SESSION = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin/droiddeck-session"


class SteamExitNoteTest(unittest.TestCase):
    def note(self, rc, dumps):
        source = SESSION.read_text()
        function = re.search(r'^steam_exit_note\(\) \{\n.*?^\}\n', source, re.M | re.S)
        self.assertIsNotNone(function)
        return subprocess.run(["bash", "-c", function.group() + '\nsteam_exit_note "$@"', "s", str(rc), str(dumps)],
                              capture_output=True, text=True, timeout=10).stdout

    def test_a_client_ended_by_a_signal_is_named_with_its_dumps_and_a_normal_end_says_nothing(self):
        with tempfile.TemporaryDirectory() as d:
            dumps = Path(d)
            (dumps / "crash_20261107.dmp").write_bytes(b"x" * 10)
            old = dumps / "old.dmp"
            old.write_bytes(b"y")
            os.utime(old, (time.time() - 7200, time.time() - 7200))
            out = self.note(139, dumps)
            self.assertIn("== steam: the client was ended by signal 11 (SEGV)", out)
            self.assertIn("crash_20261107.dmp 10 bytes", out)
            self.assertNotIn("old.dmp", out)
            self.assertEqual(self.note(0, dumps), "")
            self.assertEqual(self.note(1, dumps), "")


if __name__ == "__main__":
    unittest.main()
