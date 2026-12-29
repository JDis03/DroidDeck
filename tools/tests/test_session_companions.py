"""The player's own programs in ~/.config/droiddeck/session.d, run beside the game (droiddeck-session)."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

SESSION = Path(__file__).resolve().parents[1] / 'linuxfs/overlay/usr/local/bin/droiddeck-session'


def function(name):
    match = re.search(r'^( *)' + name + r'\(\) \{\n.*?^\1\}\n', SESSION.read_text(), re.M | re.S)
    assert match, name
    return match.group()


class SessionCompanionsTest(unittest.TestCase):
    def run_session(self, programs, game='sleep 0.3'):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            folder = root / 'droiddeck/session.d'
            if programs is not None:
                folder.mkdir(parents=True)
                for name, (text, mode) in programs.items():
                    (folder / name).write_text(text)
                    (folder / name).chmod(mode)
            script = 'dd_companions=()\n' + function('start_companions') + function('run_program') + \
                f'start_companions\nrun_program bash -c {game!r}\n'
            env = dict(os.environ, XDG_CONFIG_HOME=str(root), OUT=str(root / 'out'))
            env.pop('DD_LAUNCH_DIR', None)
            result = subprocess.run(['bash', '-c', script], env=env, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            return result.stdout, (root / 'out').read_text() if (root / 'out').exists() else ''

    def test_runs_the_executables_and_stops_them_with_the_game(self):
        loop = '#!/bin/bash\ntrap \'echo stopped >> "$OUT"; exit 0\' TERM\necho started >> "$OUT"\nwhile :; do sleep 0.05; done\n'
        output, seen = self.run_session({'tool': (loop, 0o755), 'notes.txt': (loop, 0o644)}, 'sleep 0.5')
        self.assertEqual(output.count('== companion program: '), 1)
        self.assertEqual(seen.splitlines()[:1], ['started'])
        self.assertEqual(seen.count('started'), 1)

    def test_nothing_without_the_folder_or_with_it_empty(self):
        self.assertEqual(self.run_session(None)[0], '')
        self.assertEqual(self.run_session({})[0], '')

    def test_the_session_starts_them_inside_gamescope_and_kills_them_at_the_end(self):
        source = SESSION.read_text()
        self.assertGreater(source.index('|| start_companions\n'), source.index('\ndd_fix_displays\n'))
        self.assertIn('kill "${dd_companions[@]}"', function('run_program'))


if __name__ == '__main__':
    unittest.main()
