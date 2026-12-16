"""STEAMWAIT: when a game closes, Steam crawls the game's shader recordings, registers them, uploads them and (after a
download) replays them. The session used to end Steam at once, so that work never finished (shader_log.txt at the exit: 'Processing FOZ
cache file ...', 'Done; 0 already registered, 76 succeeded', 'Writing 76 hit entries', then the session ended). Before ending Steam the
session now waits, bounded, while shader_log.txt shows work that is not done or a fossilize_replay process is alive. Nothing pending: no wait."""
from datetime import datetime, timedelta
from pathlib import Path
import runpy
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / 'linuxfs/overlay/usr/local/bin'
SHADERS = runpy.run_path(str(BIN / 'droiddeck-steam-shaders'))
wait_pending = SHADERS['wait_pending']

T0 = datetime(2026, 11, 25, 15, 44, 55)
APP = '/root/.local/share/Steam/steamapps/shadercache/1337520'


def line(at, text):
    return f"[{(T0 + timedelta(seconds=at)):%Y-%m-%d %H:%M:%S}] {text}\n"


EXITED = [(0, 'AppID 1337520 exited.'),
          (0, f'Finding FOZ pipeline cache files for archive version 6, base directory: {APP}/fozpipelinesv6.'),
          (0, f'Processing FOZ cache file at {APP}/fozpipelinesv6/steamapp_pipeline_cache.foz'),
          (0, 'Crawling complete, found 4 different buckets:')]
DONE = [(1, 'Done; 0 already registered, 76 succeeded, 0 failed, 0 busy.'),
        (1, 'Writing 76 hit entries to cache file /root/.local/share/Steam/userdata/1/config/shaderhitcache/x/1337520_pbuf.')]
UPLOAD_START = [(1, 'CUploadShadersJob start.')]
UPLOAD_END = [(2, 'CUploadShadersJob end; uploaded 35 shaders.')]
REPLAY_START = [(0, 'Starting replay of FOZ databases for AppID 1337520 with /root/.local/share/Steam/steamapps/shadercache/1337520/x in:')]
REPLAY_END = [(5, 'Done with replay, merging validation whitelist in /x'),
              (6, 'Done with merging potential NVIDIA fragments.'),
              (6, '[ App ID 1337520 ] fossilize_replay completed, remove from build queue.')]


class Clock:
    """Fake time: sleep() advances it and lets the test add log lines that 'Steam writes' at a given second."""
    def __init__(self, log, script=()):
        self.t = 0.0
        self.log = log
        self.script = sorted(script, key=lambda s: s[0])
        self.slept = 0.0

    def now(self):
        return (T0 + timedelta(seconds=self.t)).timestamp()

    def sleep(self, s):
        self.t += s
        self.slept += s
        while self.script and self.script[0][0] <= self.t:
            _, extra = self.script.pop(0)
            with open(self.log, 'a') as f:
                f.write(''.join(line(at, text) for at, text in extra))


class WaitPendingTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        (self.root / 'logs').mkdir()
        self.log = self.root / 'logs/shader_log.txt'
        self.said = []

    def write(self, events):
        self.log.write_text(''.join(line(at, text) for at, text in events))

    def run_(self, events, script=(), procs=lambda: False, start=2.0, **kw):
        self.write(events)
        clock = Clock(self.log, script)
        clock.t = start
        waited = wait_pending([self.root], now=clock.now, sleep=clock.sleep, procs=procs, log=self.said.append, **kw)
        return waited, clock

    def test_nothing_pending_does_not_wait(self):
        waited, clock = self.run_(EXITED + DONE + UPLOAD_START + UPLOAD_END)
        self.assertEqual(waited, 0)
        self.assertEqual(clock.slept, 0)
        self.assertEqual(self.said, [])

    def test_no_log_does_not_wait(self):
        clock = Clock(self.log)
        self.assertEqual(wait_pending([self.root], now=clock.now, sleep=clock.sleep, procs=lambda: False, log=self.said.append), 0)
        self.assertEqual(clock.slept, 0)

    def test_a_crawl_without_done_waits_until_done_and_upload_end(self):
        waited, clock = self.run_(EXITED, script=[(4, DONE + UPLOAD_START), (7, UPLOAD_END)])
        self.assertGreater(waited, 0)
        self.assertLess(clock.slept, 12)
        self.assertTrue(any('finishing' in s for s in self.said))
        self.assertTrue(any('finished' in s for s in self.said))

    def test_an_upload_that_started_and_did_not_end_waits(self):
        waited, clock = self.run_(EXITED + DONE + UPLOAD_START, script=[(5, UPLOAD_END)])
        self.assertGreater(waited, 0)
        self.assertLess(clock.slept, 8)

    def test_a_replay_without_its_end_waits_until_it_ends(self):
        waited, clock = self.run_(REPLAY_START, script=[(8, REPLAY_END)])
        self.assertGreater(waited, 0)
        self.assertLess(clock.slept, 12)

    def test_a_replay_that_ended_does_not_wait(self):
        waited, clock = self.run_(REPLAY_START + REPLAY_END)
        self.assertEqual(waited, 0)

    def test_a_live_replay_process_waits_even_with_a_quiet_log(self):
        alive = {'n': 3}

        def procs():
            alive['n'] -= 1
            return alive['n'] >= 0
        waited, clock = self.run_(EXITED + DONE + UPLOAD_START + UPLOAD_END, procs=procs)
        self.assertGreater(waited, 0)
        self.assertLess(clock.slept, 10)

    def test_the_bound_ends_the_wait_with_a_log_line(self):
        waited, clock = self.run_(EXITED, bound=20)
        self.assertGreaterEqual(clock.slept, 20)
        self.assertLess(clock.slept, 24)
        self.assertTrue(any('still pending after' in s and 'ending the session' in s for s in self.said), self.said)

    def test_the_default_bound_is_60_s(self):
        waited, clock = self.run_(EXITED)
        self.assertGreaterEqual(clock.slept, 60)
        self.assertLess(clock.slept, 64)

    def test_zero_bound_never_waits(self):
        waited, clock = self.run_(EXITED, bound=0)
        self.assertEqual(clock.slept, 0)

    def test_work_left_open_long_ago_is_not_pending(self):
        # Steam crashed or was killed mid-crawl in an earlier session: its last open line is old, nothing is running now
        waited, clock = self.run_(EXITED, start=600.0)
        self.assertEqual(clock.slept, 0)

    def test_a_finished_crawl_then_a_new_game_exit_waits_again(self):
        waited, clock = self.run_(EXITED + DONE + UPLOAD_START + UPLOAD_END +
                                  [(10, 'AppID 1337520 exited.'), (10, 'Finding FOZ pipeline cache files for archive version 6, base directory: x')],
                                  start=11.0, script=[(14, [(14, 'Done; 0 already registered, 3 succeeded, 0 failed, 0 busy.')])])
        self.assertGreater(clock.slept, 0)
        self.assertLess(clock.slept, 6)


if __name__ == '__main__':
    unittest.main()
