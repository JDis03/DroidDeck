"""DIAG-EVERYTHING (test29, R1/R2/R6): on a test build (the app sets DD_DIAG_ALL=1) every game launch records what a player would
otherwise be asked for, in the stream every reader already uses (session.log): Wine's err class with time/pid/tid, DLL loads, Wine's
thread names and .NET start, DXVK info, vkd3d errors; Proton's crash reports into the session folder; and one header line naming the
Proton in use, the launch options, the app settings applied and the log settings in force. PROTON_LOG=1 is NOT set: it moves the
game's stderr into steam-<appid>.log (so session.log, the at-exit reason and the spam watch go blind) and turns on +seh/+unwind/
+debugstr, which can print every frame. Nothing the player, PROTON_LOG, the exit diagnostics or Game debug logs set is touched."""
import json
import os
from pathlib import Path
import runpy
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_exit_diag import LaunchBase  # noqa: E402

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
GE = runpy.run_path(str(BIN / "droiddeck-game-env"))
# test30 (T29 S10+ Portal, diag on -2.1 % steady): +seh printed ~1960 lines/s all game long from the game's own thread (the Source
# engine's setjmp/longjmp unwinds, every frame) and +debugstr can do the same in other games: both out of the default set; +seh stays
# in the exit diagnostics (one launch after a start that closed without a frame). Wine's err class (unhandled exceptions) stays on.
DIAG_WINEDEBUG = "+timestamp,+pid,+tid,+threadname,+loaddll,+mscoree,fixme-all,+msgbox"
# MSGBOX-WHY: +msgbox (wine-11.0 user32/msgbox.c:120, its only user) prints a box's text once, when it is shown.
RELEASE_WINEDEBUG = "fixme-all,+msgbox"
LEFT_OUT = ("+seh", "+debugstr", "+unwind", "+relay", "+all")
EXIT_DIAG_WINEDEBUG = "+timestamp,+pid,+tid,+seh,+threadname,+debugstr,+loaddll,+mscoree,+msgbox,+process"  # LOG-AUDIT: +process


class DiagDefaultsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def defaults(self, env, app="424840"):
        return GE["launch_log_defaults"](app, env, home=self.tmp.name)

    def test_a_test_build_gets_the_wider_wine_set_without_per_frame_channels(self):
        env, line = self.defaults({"DD_DIAG_ALL": "1"})
        self.assertEqual(env["WINEDEBUG"], DIAG_WINEDEBUG)
        for channel in ("+loaddll", "+timestamp", "+threadname", "+mscoree"):
            self.assertIn(channel, env["WINEDEBUG"].split(","))
        for channel in LEFT_OUT:
            self.assertNotIn(channel, env["WINEDEBUG"].split(","))
        self.assertNotIn("PROTON_LOG", env)
        # LOG-AUDIT, then 11-21: vkd3d-proton at warn (its FIXME/WARN cause lines) and shader errors on a test build
        self.assertEqual((env["DXVK_LOG_LEVEL"], env["DXVK_LOG_PATH"], env["VKD3D_DEBUG"], env["VKD3D_SHADER_DEBUG"]),
                         ("info", "none", "warn", "err"))
        self.assertIn("WINEDEBUG=" + DIAG_WINEDEBUG, line)

    def test_without_the_test_build_switch_the_set_is_todays(self):
        env, _ = self.defaults({})
        self.assertEqual(env["WINEDEBUG"], RELEASE_WINEDEBUG)
        env, _ = self.defaults({"DD_DIAG_ALL": "0"})
        self.assertEqual(env["WINEDEBUG"], RELEASE_WINEDEBUG)

    def test_the_players_values_proton_log_and_the_spam_watch_still_win(self):
        env, _ = self.defaults({"DD_DIAG_ALL": "1", "WINEDEBUG": "+relay"})
        self.assertEqual(env["WINEDEBUG"], "+relay")
        self.assertEqual(self.defaults({"DD_DIAG_ALL": "1", "PROTON_LOG": "1"})[1], None)
        marker = Path(self.tmp.name) / GE["LOG_DEFAULTS_OFF"] / "424840"
        marker.parent.mkdir(parents=True)
        marker.write_text("1\n")
        # a title the spam watch turned off loses only the noisy channels: err, DXVK info and vkd3d err stay (its reason line at exit)
        env, line = self.defaults({"DD_DIAG_ALL": "1"})
        self.assertEqual(env["WINEDEBUG"], RELEASE_WINEDEBUG)
        for channel in ("+seh", "+debugstr", "+loaddll", "+timestamp"):
            self.assertNotIn(channel, env["WINEDEBUG"])
        self.assertEqual((env["DXVK_LOG_LEVEL"], env["VKD3D_DEBUG"]), ("info", "err"))
        self.assertIn("noisy log channels stay off", line)
        # a release build: as before, nothing
        env, line = self.defaults({})
        self.assertNotIn("WINEDEBUG", env)
        self.assertIn("stay off", line)


class CrashDirTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def test_crash_reports_go_to_the_session_folder_on_a_test_build(self):
        env, line = GE["proton_crash_dir"]({"DD_DIAG_ALL": "1"}, self.tmp.name)
        self.assertEqual(env["PROTON_CRASH_REPORT_DIR"], os.path.join(self.tmp.name, "proton-crash"))
        self.assertTrue(os.path.isdir(env["PROTON_CRASH_REPORT_DIR"]))
        self.assertIn("proton-crash", line)

    def test_a_players_crash_dir_or_a_release_build_is_left_alone(self):
        env = {"DD_DIAG_ALL": "1", "PROTON_CRASH_REPORT_DIR": "/mine"}
        self.assertEqual(GE["proton_crash_dir"](dict(env), self.tmp.name)[0]["PROTON_CRASH_REPORT_DIR"], "/mine")
        self.assertNotIn("PROTON_CRASH_REPORT_DIR", GE["proton_crash_dir"]({}, self.tmp.name)[0])
        self.assertNotIn("PROTON_CRASH_REPORT_DIR", GE["proton_crash_dir"]({"DD_DIAG_ALL": "1"}, "relative/dir")[0])


class HeaderTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.tool = Path(self.tmp.name) / "DroidDeck-Proton"
        self.tool.mkdir()
        (self.tool / "version").write_text("1761000000 proton-10.0-3-droiddeck\n")
        (self.tool / "proton").write_text("#!/bin/sh\n")

    def header(self, env, config=None, args=("game.exe", "-dx11", "-skipintro")):
        command = [str(self.tool / "proton"), "waitforexitandrun", *args]
        return GE["launch_header"]("424840", command, env, config or {"version": 1})

    def test_it_names_the_proton_build_the_launch_options_and_the_log_settings(self):
        line = self.header({"DD_DIAG_ALL": "1", "WINEDEBUG": DIAG_WINEDEBUG, "DXVK_LOG_LEVEL": "info", "VKBRIDGE_BC_CACHE": "1",
                            "PROTON_USE_WINED3D": "1", "HOME": "/root"})
        self.assertIn("app 424840", line)
        self.assertIn("DroidDeck-Proton", line)
        self.assertIn("proton-10.0-3-droiddeck", line)
        self.assertIn("-dx11 -skipintro", line)
        self.assertIn("WINEDEBUG=" + DIAG_WINEDEBUG, line)
        self.assertIn("VKBRIDGE_BC_CACHE=1", line)
        self.assertIn("PROTON_USE_WINED3D=1", line)
        self.assertNotIn("HOME=", line)
        self.assertNotIn("\n", line)

    def test_it_names_the_games_own_app_settings(self):
        config = {"version": 1, "shared": {"DXVK_HUD": "fps"}, "games": {"424840": {"PROTON_ENABLE_HDR": "1", "LONG": "x" * 500}},
                  "dxvkConfigGames": {"424840": "dxgi.maxFrameLatency = 1"}}
        line = self.header({"DD_DIAG_ALL": "1"}, config)
        self.assertIn("app settings for this game: LONG=(500 chars) PROTON_ENABLE_HDR=1", line)
        self.assertIn("shared: DXVK_HUD=fps", line)
        self.assertIn("dxvk.conf for this game: dxgi.maxFrameLatency = 1", line)

    def test_a_missing_version_file_or_an_odd_command_still_gives_a_line(self):
        (self.tool / "version").unlink()
        self.assertIn("version file missing", self.header({"DD_DIAG_ALL": "1"}))
        line = GE["launch_header"]("424840", ["/bin/true"], {"DD_DIAG_ALL": "1"}, {})
        self.assertIn("app 424840", line)

    def test_only_on_a_test_build(self):
        self.assertIsNone(self.header({}))


class DiagLaunchTest(LaunchBase):
    def test_a_test_build_launch_gets_the_set_the_crash_dir_and_the_header_and_still_no_proton_log(self):
        env, err = self.launch(DD_DIAG_ALL="1")
        self.assertEqual(env["WINEDEBUG"], DIAG_WINEDEBUG)
        self.assertNotIn("PROTON_LOG", env)
        self.assertEqual(env["PROTON_CRASH_REPORT_DIR"], str(self.session / "proton-crash"))
        self.assertIn("droiddeck-game-env: launch header: app 424840", err)

    def test_an_exit_diagnostic_launch_gets_protons_set_without_unwind(self):
        # T29 S10+: Proton's own set wrote 235 MB in 6 min of Portal (68 % of it trace:unwind); +seh stays for the exit's exceptions
        self.arm()
        env, _ = self.launch(DD_DIAG_ALL="1")
        self.assertEqual(env["PROTON_LOG"], "1")
        self.assertEqual(env["WINEDEBUG"], EXIT_DIAG_WINEDEBUG)
        self.arm()
        env, _ = self.launch(DD_DIAG_ALL="1", WINEDEBUG="+relay")
        self.assertEqual(env["WINEDEBUG"], "+relay")
        self.assertEqual(env["PROTON_CRASH_REPORT_DIR"], str(self.session / "proton-crash"))

    def test_dd_diag_all_0_from_the_switch_file_turns_every_guest_recorder_off(self):
        # the app passes DD_DIAG_ALL=0 when droiddeck-env says so (logging-cost A/B): the launch is a release launch
        env, err = self.launch(DD_DIAG_ALL="0")
        self.assertEqual(env["WINEDEBUG"], RELEASE_WINEDEBUG)
        self.assertNotIn("PROTON_CRASH_REPORT_DIR", env)
        self.assertNotIn("launch header", err)

    def test_a_release_launch_is_unchanged(self):
        env, err = self.launch()
        self.assertEqual(env["WINEDEBUG"], RELEASE_WINEDEBUG)
        self.assertNotIn("PROTON_CRASH_REPORT_DIR", env)
        self.assertNotIn("launch header", err)


if __name__ == "__main__":
    unittest.main()
