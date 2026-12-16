import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


DESKTOP = (Path(__file__).resolve().parents[1] / 'linuxfs/desktop/droiddeck-desktop').read_text()
# MaliBridge: the KWin-on-OpenGL block is the function droiddeck_kwin_select (see test_desktop_powervr.py for its seams).
START = 'droiddeck_kwin_select() {'
LINE = '\n  [ "${DD_STEAM_GL_PRESENT:-}" = 1 ] && export MOZ_ACCELERATED=0\n'


class DesktopFirefoxSoftwareTest(unittest.TestCase):
    def firefox_environment(self, gl_present):
        head = DESKTOP[:DESKTOP.index('\n', DESKTOP.index('export MOZ_ENABLE_WAYLAND=1'))]
        head = head[head.rindex('\n') + 1:]
        start = DESKTOP.index(START)
        block = DESKTOP[start:DESKTOP.index('\n}\n', start) + 3] + 'droiddeck_kwin_select\n'
        run = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, run, True)
        (Path(run) / 'kwin-compositor').write_text('opengl\n')
        (Path(run) / 'char').mkdir()
        environment = {key: value for key, value in os.environ.items()
                       if key not in ('DD_STEAM_GL_PRESENT', 'MOZ_ENABLE_WAYLAND', 'MOZ_ACCELERATED')}
        environment.update(DD_KWIN_MARKER=str(Path(run) / 'kwin-compositor'), DD_SYS_CHAR=str(Path(run) / 'char'),
                           DD_KWIN_WRAP=str(Path(run) / 'kwin'), DD_RENDER_NODE=str(Path(run) / 'none'))
        if gl_present is not None:
            environment['DD_STEAM_GL_PRESENT'] = gl_present
        script = head + '\n' + block + '\nsh -c \'echo "wayland:${MOZ_ENABLE_WAYLAND:-unset} accelerated:${MOZ_ACCELERATED:-unset}"\''
        result = subprocess.run(['bash', '-c', script], env=environment, capture_output=True,
                                text=True, timeout=5)
        self.assertEqual(0, result.returncode, result.stderr)
        return result.stdout.strip().splitlines()[-1]

    def test_system_powervr_desktop_runs_firefox_on_wayland_with_software_rendering(self):
        self.assertEqual('wayland:1 accelerated:0', self.firefox_environment('1'))

    def test_other_drivers_keep_firefox_hardware_rendering(self):
        self.assertEqual('wayland:1 accelerated:unset', self.firefox_environment(None))
        self.assertEqual('wayland:1 accelerated:unset', self.firefox_environment('0'))

    def test_override_is_set_before_plasma(self):
        self.assertLess(DESKTOP.index(LINE), DESKTOP.index('dbus-run-session -- startplasma-wayland'))


if __name__ == '__main__':
    unittest.main()
