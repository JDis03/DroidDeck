"""FOZPRUNE (11-21): Steam keeps every per-launch Fossilize recording (steamapprun_pipeline_cache.<hash>.<N>.foz)
for good: a G925 tablet held 234 of them for RE8 alone (6.4 GB, oldest 11-08) and /data filled up (start failures). Steam's
fossilize_replay only replays the downloaded cache (steam_pipeline_cache.foz / whitelist, shader_log.txt 'Starting replay ... in:'),
the per-launch files are only crawled for upload. At session start, ONLY under 4 GB free: per app keep the newest 4 per-launch files,
never touch steam_pipeline_cache*.foz, subfolders or anything else; one line per app with the MB freed. 4 GB or more: nothing."""
import os
from pathlib import Path
import runpy
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / 'linuxfs/overlay/usr/local/bin'
prune_runs = runpy.run_path(str(BIN / 'droiddeck-steam-shaders'))['prune_runs']


class FozPruneTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.app = self.root / 'steamapps/shadercache/1196590/fozpipelinesv6'
        self.app.mkdir(parents=True)
        for n in range(1, 11):  # 10 launches, older first
            f = self.app / f'steamapprun_pipeline_cache.f23edcac80c9bbae.{n}.foz'
            f.write_bytes(b'x' * (1 << 20))
            os.utime(f, (1000 + n, 1000 + n))
        (self.app / 'steam_pipeline_cache.foz').write_bytes(b'v' * 100)
        (self.app / 'steam_pipeline_cache_whitelist.1.foz').write_bytes(b'w')
        sub = self.app / 'steamapprun_pipeline_cache.eb3c3503f5dca012'
        sub.mkdir()
        (sub / 'steam_pipeline_cache.foz').write_bytes(b's')
        self.lines = []

    def run_(self, free):
        return prune_runs(self.root, free_bytes=free, log=self.lines.append)

    def names(self):
        return sorted(p.name for p in self.app.iterdir())

    def test_under_4_gb_keeps_the_newest_4_and_everything_else(self):
        freed = self.run_(1 << 30)
        self.assertEqual(freed, 6 << 20)
        left = self.names()
        for n in (7, 8, 9, 10):
            self.assertIn(f'steamapprun_pipeline_cache.f23edcac80c9bbae.{n}.foz', left)
        for n in range(1, 7):
            self.assertNotIn(f'steamapprun_pipeline_cache.f23edcac80c9bbae.{n}.foz', left)
        self.assertIn('steam_pipeline_cache.foz', left)
        self.assertIn('steam_pipeline_cache_whitelist.1.foz', left)
        self.assertTrue((self.app / 'steamapprun_pipeline_cache.eb3c3503f5dca012/steam_pipeline_cache.foz').exists())
        self.assertEqual(len(self.lines), 1)
        self.assertIn('app 1196590: 6 old per-launch shader recordings removed (6 MB)', self.lines[0])
        self.assertIn('1024 MB free', self.lines[0])

    def test_4_gb_or_more_changes_nothing(self):
        self.assertEqual(self.run_(4 << 30), 0)
        self.assertEqual(len(self.names()), 13)
        self.assertEqual(self.lines, [])

    def test_four_or_fewer_recordings_are_left_alone(self):
        for n in range(1, 7):
            (self.app / f'steamapprun_pipeline_cache.f23edcac80c9bbae.{n}.foz').unlink()
        self.assertEqual(self.run_(1 << 30), 0)
        self.assertEqual(self.lines, [])

    def test_no_shadercache_folder_is_fine(self):
        self.assertEqual(prune_runs(self.root / 'nothing', free_bytes=1, log=self.lines.append), 0)


if __name__ == '__main__':
    unittest.main()
