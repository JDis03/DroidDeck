"""Host scheduling test for the fake pad report loop (app/src/main/cpp/fakeinput_pacing.h), on a fake clock."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(shutil.which("g++"), "needs g++")
class FakeinputPacingSimTest(unittest.TestCase):
    def test_the_paced_loop_matches_the_old_loop_while_input_changes_and_is_quiet_when_idle(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "sim"
            subprocess.run(["g++", "-std=c++17", "-O1", "-Wall", "-I", str(ROOT / "app/src/main/cpp"), "-o", str(binary),
                            str(ROOT / "tools/tests/fakeinput_pacing_sim.cpp")], check=True)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
        print(run.stdout[-3000:])
        self.assertEqual(run.returncode, 0, run.stdout[-3000:])
        self.assertRegex(run.stdout, r"checks: \d+ passed, 0 failed")


if __name__ == "__main__":
    unittest.main()
