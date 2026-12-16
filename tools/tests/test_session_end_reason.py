import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

SESSION = Path(__file__).resolve().parents[1] / 'linuxfs/overlay/usr/local/bin/droiddeck-session'


class SessionEndReasonTest(unittest.TestCase):
    """log T040 (Pixel 10 Pro XL, test47): gamescope aborted (session.log 'line 245: ... Aborted'), run_gamescope
    passed 134 on, but proot exited 0 (proot returns the status of whichever traced process exited LAST:
    termux proot src/tracee/event.c:504-505 'last_exit_status = WEXITSTATUS' for every tracee), so the app said
    'session ended: 0' and went back to the main screen with no error. log T041, same crash, got 134 by timing.
    The session's own status goes to $DD_LAUNCH_DIR/run-status, which the app already prefers over proot's
    (SessionService: stopSession(program ?: status)); a clean end writes nothing, as before."""

    def run_gamescope(self, compositor_status, child_status=0):
        function = re.search(r'^run_gamescope\(\) \(\n.*?^\)\n', SESSION.read_text(), re.M | re.S)
        self.assertIsNotNone(function)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            launch = root / 'launch'
            launch.mkdir()
            compositor = root / 'gamescope'
            compositor.write_text('#!/bin/bash\n"$@"\nexit ' + str(compositor_status) + '\n')
            compositor.chmod(0o755)
            child = root / 'steam'
            child.write_text('#!/bin/bash\nexit "$1"\n')
            child.chmod(0o755)
            env = dict(os.environ, PATH=str(root) + os.pathsep + os.environ['PATH'], XDG_RUNTIME_DIR=str(root),
                       DD_LAUNCH_DIR=str(launch))
            result = subprocess.run(['bash', '-c', function.group() + '\nrun_gamescope "$@"', 'session', str(child),
                                     str(child_status)], env=env, capture_output=True, text=True, timeout=10)
            status = launch / 'run-status'
            return result.returncode, status.read_text().strip() if status.exists() else None

    def test_compositor_abort_is_written_for_the_app(self):
        self.assertEqual(self.run_gamescope(134), (134, '134'))

    def test_steam_crash_is_written_for_the_app(self):
        rc, written = self.run_gamescope(0, child_status=0)
        self.assertEqual((rc, written), (0, None))

    def test_clean_end_writes_nothing(self):
        self.assertEqual(self.run_gamescope(0), (0, None))

    def test_a_program_status_already_written_wins(self):
        # program mode: run_program wrote the game's own status first; a compositor abort at teardown must not replace it
        function = re.search(r'^run_gamescope\(\) \(\n.*?^\)\n', SESSION.read_text(), re.M | re.S)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory); launch = root / 'launch'; launch.mkdir()
            (launch / 'run-status').write_text('0\n')
            (root / 'gamescope').write_text('#!/bin/bash\n"$@"\nexit 134\n'); (root / 'gamescope').chmod(0o755)
            (root / 'prog').write_text('#!/bin/bash\nexit 0\n'); (root / 'prog').chmod(0o755)
            env = dict(os.environ, PATH=str(root) + os.pathsep + os.environ['PATH'], XDG_RUNTIME_DIR=str(root), DD_LAUNCH_DIR=str(launch))
            subprocess.run(['bash', '-c', function.group() + '\nrun_gamescope "$@"', 's', str(root / 'prog')], env=env, timeout=10)
            self.assertEqual((launch / 'run-status').read_text().strip(), '0')

    def test_no_mode_execs_gamescope(self):
        # an exec'd gamescope killed by a signal leaves no status at all: proot records only normal exits (event.c:504-511)
        self.assertNotRegex(SESSION.read_text(), r'(?m)^\s*exec gamescope ')

    def test_no_temp_file_left(self):
        self.run_gamescope(134)


if __name__ == '__main__':
    unittest.main()
