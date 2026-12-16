"""TSORETRY: a game that closes at its start with FEX TSO off (a per-game preset 'Performance') gets ONE automatic retry of
that launch with TSO on (KOTOR II closed after 1 frame 3/3 with TSO off, ran 9/9 with TSO on, same build). The player's saved
preset is not touched, a run of normal length arms nothing, a TSO-on early exit arms no TSO retry, and the at-exit report says it."""
import os
from pathlib import Path
import runpy
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C  # noqa: E402

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
APP = "208580"
OFF = {"FEX_TSOENABLED": "0", "FEX_VECTORTSOENABLED": "0", "FEX_MEMCPYSETTSOENABLED": "0", "FEX_HALFBARRIERTSOENABLED": "0",
       "FEX_X87REDUCEDPRECISION": "1", "FEX_MULTIBLOCK": "1"}
ON = dict(OFF, FEX_TSOENABLED="1")


class Fx(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.home = Path(self.tmp.name)
        self.folder = str(self.home / ".local/share/droiddeck-compat")
        os.makedirs(self.folder)

    def launch(self, env):
        return MODULE["take_tso_retry"](APP, dict(env), home=str(self.home))

    def judge(self, life, code=0, lines=()):
        return C["exit_diag_after_frames"](APP, life, list(lines), environ={}, directory=self.folder, code=code)

    def said(self, reasons):
        return " | ".join(plain for plain, _, _ in reasons)


class TsoRetry(Fx):
    def test_early_exit_with_tso_off_says_so_and_arms_one_retry_with_tso_on(self):
        env, line = self.launch(OFF)
        self.assertIsNone(line)
        self.assertEqual(env["FEX_TSOENABLED"], "0")
        armed, reasons = self.judge(15)
        self.assertTrue(armed)
        text = self.said(reasons)
        self.assertIn("FEX TSO off", text)
        self.assertIn("Performance", text)
        self.assertIn("retried with TSO on", text)
        self.assertTrue(C["tso_why"](reasons))
        env, line = self.launch(OFF)  # the player's own settings still say TSO off; only this launch is changed
        self.assertEqual(env["FEX_TSOENABLED"], "1")
        self.assertIn("retry", line)
        self.assertEqual(env["FEX_VECTORTSOENABLED"], "0")

    def test_the_retry_is_one_launch_only_and_never_a_second_retry(self):
        self.launch(OFF)
        self.judge(15)
        self.launch(OFF)  # the retry
        armed, reasons = self.judge(15)  # closed again even with TSO on
        self.assertNotIn("retried with TSO on", self.said(reasons))
        env, line = self.launch(OFF)
        self.assertEqual(env["FEX_TSOENABLED"], "0")
        self.judge(15)
        env, line = self.launch(OFF)
        self.assertEqual(env["FEX_TSOENABLED"], "0", "the one retry per streak was used")

    def test_a_normal_length_run_arms_nothing(self):
        self.launch(OFF)
        self.judge(400)
        env, line = self.launch(OFF)
        self.assertEqual(env["FEX_TSOENABLED"], "0")
        self.assertIsNone(line)

    def test_a_tso_on_early_exit_arms_no_tso_retry(self):
        self.launch(ON)
        armed, reasons = self.judge(15)
        self.assertNotIn("TSO off", self.said(reasons))
        env, line = self.launch(ON)
        self.assertIsNone(line)

    def test_a_quit_after_a_minute_of_play_with_tso_off_is_not_retried(self):
        self.launch(OFF)
        self.judge(90)
        env, line = self.launch(OFF)
        self.assertEqual(env["FEX_TSOENABLED"], "0")

    def test_game_without_fex_settings_or_off_switch(self):
        env, line = self.launch({})
        self.assertIsNone(line)
        self.launch(OFF)
        C["exit_diag_after_frames"](APP, 15, [], environ={"DD_TSO_RETRY": "0"}, directory=self.folder, code=0)
        env, line = self.launch(OFF)
        self.assertEqual(env["FEX_TSOENABLED"], "0")


if __name__ == "__main__":
    unittest.main()
