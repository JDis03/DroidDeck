"""EPIC-DIRECT (11-08 screenshot 'Please use the Epic launcher to start the game'): an Epic game started without the Epic
Games Launcher waits long enough for the app's sign-in (a token refresh plus an exchange on a slow phone network), never hands on
an ownership-token file from an earlier launch, and removes the one it got once the game has exited."""
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / 'linuxfs/overlay/usr/local/bin'


def load(name):
    loader = importlib.machinery.SourceFileLoader(name.replace('-', '_') + '_epic_direct', str(BIN / name))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


store = load('droiddeck-store-launch')


def game(root, cloud=False):
    folder = Path(root) / 'Games/Stores/Epic/Mortal Shell'
    folder.mkdir(parents=True)
    sidecar = {'store': 'epic', 'id': 'Fig', 'title': 'Mortal Shell', 'exe': 'MortalShell.exe', 'cloud': cloud}
    (folder / store.SIDECAR).write_text(json.dumps(sidecar))
    (folder / store.LAUNCHER).write_text('@echo off\r\n')
    return folder


class EpicDirect(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.env = dict(os.environ)
        os.environ['DD_LAUNCH_DIR'] = str(self.root / 'session')
        os.environ['HOME'] = str(self.root / 'home')
        os.environ.pop('STEAM_COMPAT_DATA_PATH', None)
        os.environ.pop(store.EPIC_HANDLED, None)
        self.asked = []
        self.original = store.ask

    def tearDown(self):
        store.ask = self.original
        os.environ.clear()
        os.environ.update(self.env)
        self.tmp.cleanup()

    def run_main(self, folder, answer):
        def fake(channel, request, timeout=store.TIMEOUT):
            self.asked.append((request, timeout))
            if request.get('op') == 'epic-code' and answer.get('ovt'):
                (folder / store.EPIC_OVT).write_bytes(b'\x01\x02')
            return answer
        store.ask = fake
        return store.main([str(folder / store.LAUNCHER)])

    def test_the_code_wait_covers_a_refresh_and_an_exchange_on_a_slow_network(self):
        folder = game(self.root)
        self.run_main(folder, {'ok': True, 'code': True, 'reason': 'ok'})
        request, timeout = self.asked[0]
        self.assertEqual('epic-code', request['op'])
        self.assertGreaterEqual(timeout, 30.0)
        self.assertEqual(store.EPIC_CODE_TIMEOUT, timeout)
        self.assertEqual(5.0, store.TIMEOUT, 'other requests keep their short wait')

    def test_a_token_file_from_an_earlier_launch_is_dropped_before_asking(self):
        folder = game(self.root)
        (folder / store.EPIC_OVT).write_bytes(b'old')
        seen = []
        def fake(channel, request, timeout=store.TIMEOUT):
            seen.append((folder / store.EPIC_OVT).exists())
            return {'ok': True, 'code': True, 'reason': 'ok'}
        store.ask = fake
        store.main([str(folder / store.LAUNCHER)])
        self.assertEqual([False], seen)

    def test_a_game_with_a_token_is_waited_for_and_the_token_removed_after_it(self):
        folder = game(self.root, cloud=False)
        rc = self.run_main(folder, {'ok': True, 'code': True, 'reason': 'ok', 'ovt': True})
        self.assertEqual(store.STORE_GAME, rc, 'the exit hook must run to remove the token')
        self.assertTrue((folder / store.EPIC_OVT).exists())
        self.assertEqual(0, store.main(['--exited', str(folder / store.LAUNCHER)]))
        self.assertFalse((folder / store.EPIC_OVT).exists())

    def test_a_game_without_a_token_and_without_cloud_saves_is_unchanged(self):
        folder = game(self.root, cloud=False)
        self.assertEqual(0, self.run_main(folder, {'ok': True, 'code': True, 'reason': 'ok', 'ovt': False}))
        self.assertEqual(['epic-code'], [r['op'] for r, _ in self.asked])

    def test_a_timeout_is_logged_with_the_wait(self):
        folder = game(self.root)
        lines = []
        original_log = store.log
        store.log = lines.append
        try:
            store.ask = lambda channel, request, timeout=store.TIMEOUT: None
            store.main([str(folder / store.LAUNCHER)])
        finally:
            store.log = original_log
        self.assertIn('epic launch id=Fig code=no reason=timeout wait=%ds' % int(store.EPIC_CODE_TIMEOUT), lines)


if __name__ == '__main__':
    unittest.main()
