import os
from pathlib import Path
import subprocess
import tempfile
import unittest


DESKTOP = (Path(__file__).resolve().parents[1] / 'linuxfs/desktop/droiddeck-desktop').read_text()
# MaliBridge: the KWin-on-OpenGL block is the function droiddeck_kwin_select (it also picks the bridge's render node);
# its marker, /sys/dev/char, the wrapper folder and the node list are test seams (DD_KWIN_MARKER, DD_SYS_CHAR, DD_KWIN_WRAP,
# DD_RENDER_NODE).
START = 'droiddeck_kwin_select() {'
LAUNCH = 'dbus-run-session -- startplasma-wayland'
STUBS = '''
pipewire() { return 0; }
dbus-run-session() { sh -c 'echo "kopper:${LIBGL_KOPPER_DISABLE:-on}"'; }
'''


class DesktopPowerVrTest(unittest.TestCase):
    def kopper_at_plasma_launch(self, gl_present):
        segment = DESKTOP[DESKTOP.index(START):DESKTOP.index(LAUNCH) + len(LAUNCH)]
        with tempfile.TemporaryDirectory() as run:
            segment = segment.replace('/usr/local/bin/droiddeck-pipewire', 'pipewire')
            marker = Path(run) / 'kwin-compositor'
            marker.write_text('opengl\n')
            (Path(run) / 'char').mkdir()
            environment = {key: value for key, value in os.environ.items()
                           if key not in ('DD_STEAM_GL_PRESENT', 'LIBGL_KOPPER_DISABLE', 'DD_CHILD_LIMIT')}
            environment.update(DD_KWIN_MARKER=str(marker), DD_SYS_CHAR=str(Path(run) / 'char'),
                               DD_KWIN_WRAP=str(Path(run) / 'kwin'), DD_RENDER_NODE=str(Path(run) / 'none'))
            if gl_present is not None:
                environment['DD_STEAM_GL_PRESENT'] = gl_present
            result = subprocess.run(['bash', '-c', STUBS + segment], env=environment,
                                    capture_output=True, text=True, timeout=5)
        self.assertEqual(0, result.returncode, result.stderr)
        return result.stdout.strip().splitlines()[-1]

    def test_system_powervr_plasma_starts_with_kopper_off(self):
        self.assertEqual('kopper:true', self.kopper_at_plasma_launch('1'))

    def test_other_drivers_start_plasma_with_kopper(self):
        self.assertEqual('kopper:on', self.kopper_at_plasma_launch(None))
        self.assertEqual('kopper:on', self.kopper_at_plasma_launch('0'))


if __name__ == '__main__':
    unittest.main()
