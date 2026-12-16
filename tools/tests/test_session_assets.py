import importlib.util
from pathlib import Path
import tempfile
import unittest
from zipfile import ZipFile


spec = importlib.util.spec_from_file_location(
    'check_session_assets', Path(__file__).resolve().parents[1] / 'release/check_session_assets.py')
assets = importlib.util.module_from_spec(spec)
spec.loader.exec_module(assets)


class SessionAssetsTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.overlay = self.root / 'overlay'
        self.helper = self.overlay / 'usr/local/bin/droiddeck-login1'
        self.helper.parent.mkdir(parents=True)
        self.helper.write_bytes(b'current helper')
        self.apk = self.root / 'app.apk'
        self.name = 'assets/linuxfs/usr/local/bin/droiddeck-login1'

    def test_missing_required_helper_rejects_cached_bundle(self):
        with ZipFile(self.apk, 'w') as package:
            package.writestr('classes.dex', b'classes')
        self.assertEqual(['missing ' + self.name], assets.check(self.apk, self.overlay))

    def test_stale_helper_rejects_cached_bundle(self):
        with ZipFile(self.apk, 'w') as package:
            package.writestr(self.name, b'old helper')
        self.assertEqual(['stale ' + self.name], assets.check(self.apk, self.overlay))

    def test_current_helper_passes(self):
        with ZipFile(self.apk, 'w') as package:
            package.writestr(self.name, self.helper.read_bytes())
        self.assertEqual([], assets.check(self.apk, self.overlay))

    def test_bundled_helper_must_also_be_extracted(self):
        self.assertEqual(['not extracted at session start: usr/local/bin/droiddeck-login1'],
                         assets.check_extraction(self.overlay, ''))
        mapping = '"usr/local/bin/droiddeck-login1" to "usr/local/bin/droiddeck-login1"'
        self.assertEqual([], assets.check_extraction(self.overlay, mapping))

    def test_helper_extracted_under_another_name_counts(self):
        mapping = '"usr/local/bin/droiddeck-login1" to "usr/local/bin/login1"'
        self.assertEqual([], assets.check_extraction(self.overlay, mapping))
        mapping = '"usr/local/bin/droiddeck-login1" to "usr/local/bin/sub/login1"'
        self.assertEqual(['not extracted at session start: usr/local/bin/droiddeck-login1'],
                         assets.check_extraction(self.overlay, mapping))

    def test_stage_refreshes_a_changed_helper(self):
        target = self.root / 'main'
        assets.stage(target, self.overlay)
        self.helper.write_bytes(b'new helper')
        assets.stage(target, self.overlay)
        self.assertEqual(b'new helper', (target / self.name).read_bytes())


class MaliBridgePayloadTest(unittest.TestCase):
    # MaliBridge: RE5 FEX + movie files and the FFmpeg libs + LGPL notice (FIXES ledger 362/378/509) must reach the APK.
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.overlay = self.root / 'overlay'
        self.payload = ['usr/local/lib/droiddeck-fex/re5/winedmo.so', 'usr/local/share/licenses/mb-ffmpeg/NOTICE']
        for name in self.payload:
            (self.overlay / name).parent.mkdir(parents=True, exist_ok=True)
            (self.overlay / name).write_bytes(name.encode())
        self.apk = self.root / 'app.apk'

    def test_the_real_list_names_every_payload_file(self):
        for name in ['usr/local/lib/droiddeck-fex/re5/libwow64fex.dll', 'usr/local/lib/droiddeck-fex/re5/winedmo.dll',
                     'usr/local/lib/droiddeck-fex/re5/winedmo.so', 'usr/local/share/licenses/mb-ffmpeg/NOTICE']:
            self.assertIn(name, assets.MALIBRIDGE_PAYLOAD)
        self.assertEqual(5, len([n for n in assets.MALIBRIDGE_PAYLOAD if n.startswith('usr/local/lib/mb-ffmpeg/lib')]))
        self.assertEqual([], assets.missing_payload(), 'a MaliBridge payload file is missing from the source tree')

    def test_stage_copies_the_payload(self):
        target = self.root / 'main'
        assets.stage(target, self.overlay, self.payload)
        for name in self.payload:
            self.assertEqual(name.encode(), (target / 'assets/linuxfs' / name).read_bytes())

    def test_stage_fails_when_a_payload_file_is_gone(self):
        (self.overlay / self.payload[0]).unlink()
        with self.assertRaises(SystemExit):
            assets.stage(self.root / 'main', self.overlay, self.payload)

    def test_apk_without_a_payload_file_is_rejected(self):
        with ZipFile(self.apk, 'w') as package:
            package.writestr('assets/linuxfs/' + self.payload[1], self.payload[1].encode())
        self.assertEqual(['MaliBridge payload missing from the APK: assets/linuxfs/' + self.payload[0],
                          'missing assets/linuxfs/' + self.payload[0]], assets.check(self.apk, self.overlay, self.payload))

    def test_apk_with_the_payload_passes(self):
        with ZipFile(self.apk, 'w') as package:
            for name in self.payload:
                package.writestr('assets/linuxfs/' + name, name.encode())
        self.assertEqual([], assets.check(self.apk, self.overlay, self.payload))
