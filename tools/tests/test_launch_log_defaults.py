"""LOG-DESIGN G1 with LOG-REVIEW P5: every game launch gets Wine's err class, DXVK info (stderr only) and vkd3d errors in
session.log, set before Proton (whose script only setdefaults its quiet values). Nothing the player, PROTON_LOG, the exit
diagnostics or Game debug logs set is touched; a title whose log grows too fast loses them from its next start."""
import contextlib
import os
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_exit_diag import LaunchBase  # noqa: E402
from test_steam_compat_respect import C, MAD_MAX  # noqa: E402
from test_steam_compat_fallback import LAUNCH, Base, stamp  # noqa: E402

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
GE = runpy.run_path(str(BIN / "droiddeck-game-env"))
DEFAULTS = {"DXVK_LOG_LEVEL": "info", "DXVK_LOG_PATH": "none", "VKD3D_DEBUG": "err", "VKD3D_SHADER_DEBUG": "none",
            "WINEDEBUG": "fixme-all,+msgbox"}


class DefaultsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def defaults(self, env, app="424840"):
        return GE["launch_log_defaults"](app, env, home=self.tmp.name)

    def test_an_unset_environment_gets_all_of_them_and_says_so(self):
        env, line = self.defaults({})
        self.assertEqual({k: env[k] for k in DEFAULTS}, DEFAULTS)
        self.assertIn("WINEDEBUG=fixme-all,+msgbox", line)
        self.assertIn("DD_GAME_LOG_DEFAULTS=0", line)

    def test_a_players_value_keeps_its_whole_pair(self):
        env, _ = self.defaults({"DXVK_LOG_LEVEL": "warn", "WINEDEBUG": "+relay"})
        self.assertEqual(env["DXVK_LOG_LEVEL"], "warn")
        self.assertNotIn("DXVK_LOG_PATH", env)
        self.assertEqual(env["WINEDEBUG"], "+relay")
        self.assertEqual(env["VKD3D_DEBUG"], "err")

    def test_proton_log_the_switch_and_a_spammy_title_get_nothing(self):
        for env in ({"PROTON_LOG": "1"}, {"DD_GAME_LOG_DEFAULTS": "0"}):
            with self.subTest(env=env):
                self.assertEqual(self.defaults(dict(env)), (env, None))
        marker = Path(self.tmp.name) / GE["LOG_DEFAULTS_OFF"] / "424840"
        marker.parent.mkdir(parents=True)
        marker.write_text("1\n")
        env, line = self.defaults({})
        self.assertNotIn("WINEDEBUG", env)
        self.assertIn("stay off", line)
        self.assertEqual(self.defaults({}, app="7")[0]["WINEDEBUG"], "fixme-all,+msgbox")

    def test_the_store_launchers_channels_compose_after_it(self):
        # steam-compatibility's dd_store_launch appends +shell,+winebrowser to a WINEDEBUG already set
        self.assertIn('WINEDEBUG="${WINEDEBUG:+$WINEDEBUG,}+shell,+winebrowser"', (BIN / "steam-compatibility").read_text())


class LaunchDefaultsTest(LaunchBase):
    def test_a_game_launch_gets_them_and_an_exit_diagnostic_launch_keeps_protons_own(self):
        env, err = self.launch()
        self.assertEqual({k: env[k] for k in DEFAULTS}, DEFAULTS)
        self.assertIn("droiddeck-game-env: launch log defaults:", err)
        self.arm()
        env, _ = self.launch()
        self.assertEqual(env["PROTON_LOG"], "1")
        # Proton's own set without +unwind (test30: 235 MB in 6 min of Portal, 68 % trace:unwind)
        self.assertEqual(env["WINEDEBUG"], "+timestamp,+pid,+tid,+seh,+threadname,+debugstr,+loaddll,+mscoree,+msgbox,+process")
        self.assertEqual(env["VKD3D_DEBUG"], "warn")
        env, _ = self.launch(verb="run")
        self.assertNotIn("WINEDEBUG", env)


class SpamWatchTest(unittest.TestCase):
    def test_two_megabytes_within_a_minute_fires_once_and_slower_growth_never(self):
        w = C["LogSpamWatch"](path="/nonexistent")
        self.assertFalse(w.feed(0, 0))
        self.assertFalse(w.feed(30, 1 << 20))
        self.assertTrue(w.feed(55, (2 << 20) + 1))
        self.assertFalse(w.feed(56, 9 << 20))
        slow = C["LogSpamWatch"](path="/nonexistent")
        self.assertFalse(any(slow.feed(t, t * 20_000) for t in range(0, 600, 5)))

    def test_the_marker_is_written_once(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertTrue(C["log_defaults_off"]("424840", directory=d))
            self.assertFalse(C["log_defaults_off"]("424840", directory=d))
            self.assertTrue(os.path.isfile(os.path.join(d, "log-defaults-off", "424840")))
            self.assertFalse(C["log_defaults_off"]("../x", directory=d))


class HelperSpamTest(Base):
    def test_a_steam_title_whose_session_log_floods_loses_the_defaults_from_its_next_start(self):
        log = Path(self.tmp.name) / "session.log"
        log.write_text("")
        games = self.steam / "logs" / "gameprocess_log.txt"
        games.parent.mkdir(parents=True, exist_ok=True)
        games.write_text("")
        clock = [1000.0]
        with mock.patch.dict(os.environ, {"DD_LOG": str(log), "HOME": self.tmp.name}), mock.patch("time.monotonic", lambda: clock[0]):
            self.helper.spam = C["LogSpamWatch"]()
            self.helper.watch_games()
            with games.open("a") as f:
                f.write(LAUNCH % {"when": stamp(0), "app": MAD_MAX, "pid": 1000, "tool": "x", "exe": "MadMax.exe"})
            for step in range(1, 5):
                clock[0] += 10
                with log.open("a") as f:
                    f.write("err:x:spam\n" * 80_000)
                with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
                    self.helper.watch_games()
        self.assertEqual(self.said.getvalue().count("stay off for it from its next start"), 1)
        self.assertTrue((self.state / "log-defaults-off" / MAD_MAX).is_file())


if __name__ == "__main__":
    unittest.main()
