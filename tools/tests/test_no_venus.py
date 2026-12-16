"""MaliBridge has no Venus route: nothing in the source builds or bundles a Venus part,
and the APK check fails on one (shown on a planted APK)."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[2]
CHECK = ROOT / 'tools' / 'check_apk_no_venus.py'


class NoVenusSourceTest(unittest.TestCase):
    def test_no_venus_session_component(self):
        self.assertFalse((ROOT / 'app/src/main/java/com/droiddeck/launcher/session/VenusComponent.kt').exists())

    def test_the_venus_preload_is_not_built(self):
        self.assertFalse((ROOT / 'tools/linuxfs/preload/venus.c').exists())

    def test_the_venus_gl_probe_is_neither_built_nor_staged(self):
        for f in ('tools/build_local.sh', '.github/workflows/build.yml',
                  'app/src/main/java/com/droiddeck/launcher/session/SessionFiles.kt'):
            self.assertNotIn('glprobe', (ROOT / f).read_text(), f)

    def test_ci_does_not_fetch_the_venus_component(self):
        self.assertNotIn('venus.tzst', (ROOT / '.github/workflows/build.yml').read_text())

    def test_the_session_script_has_no_venus_branch(self):
        self.assertNotIn('DD_VENUS', (ROOT / 'tools/linuxfs/overlay/usr/local/bin/droiddeck-session').read_text())

    def test_no_venus_string_in_any_language(self):
        for strings in sorted((ROOT / 'app/src/main/res').glob('values*/strings.xml')):
            self.assertNotIn('venus', strings.read_text(encoding='utf-8').lower(), strings)


class NoVenusApkCheckTest(unittest.TestCase):
    def run_check(self, files):
        with tempfile.TemporaryDirectory() as d:
            apk = Path(d) / 'a.apk'
            with zipfile.ZipFile(apk, 'w') as z:
                for name, data in files.items():
                    z.writestr(name, data)
            return subprocess.run([sys.executable, '-I', str(CHECK), str(apk)], capture_output=True, text=True)

    def test_a_clean_apk_passes(self):
        r = self.run_check({'classes.dex': b'dex', 'assets/linuxfs/libddsession.so': b'elf'})
        self.assertEqual(0, r.returncode, r.stdout)
        self.assertIn('2 files read, 0 hit(s)', r.stdout)

    def test_each_venus_part_fails(self):
        for files in ({'assets/venus/libvulkan_virtio.so': b''},
                      {'lib/arm64-v8a/libvirgl_test_server.so': b''},
                      {'assets/linuxfs/usr/local/bin/droiddeck-glprobe': b''},
                      {'assets/linuxfs/usr/local/lib/droiddeck-mali/libVkLayer_droiddeck_mali_compat.so': b''},
                      {'assets/linuxfs/libddsession.so': b'..VN_DEBUG..'},
                      {'classes2.dex': b'..VenusComponent..'}):
            r = self.run_check(files)
            self.assertEqual(1, r.returncode, (files, r.stdout))
            self.assertIn('NOVENUS HIT', r.stdout)

    @unittest.skipUnless(os.environ.get('NOVENUS_APK'), 'set NOVENUS_APK to check a built APK')
    def test_the_built_apk(self):
        r = subprocess.run([sys.executable, '-I', str(CHECK), os.environ['NOVENUS_APK']], capture_output=True, text=True)
        self.assertEqual(0, r.returncode, r.stdout)


if __name__ == '__main__':
    unittest.main()
