"""Exit-at-start diagnostics: a title that closed at its start without showing a frame (the start-failure guard's "fail",
steam-compatibility start_run_outcome) gets Proton's log, DXVK at info and vkd3d warnings for its NEXT launch only, into the
session's log folder (exit-diag/), so the next Send logs already holds the cause (Little Nightmares log T020, Stray log T021:
closed 6-8 s after the start, no frame, the bridge clean, no Proton log). Launches of titles that ran get nothing."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C, MAD_MAX, TOOL  # noqa: E402
from test_steam_compat_fallback import Base  # noqa: E402

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))


class ArmTest(Base):
    def flag(self, app=MAD_MAX, used=False):
        return self.state / "exit-diag" / (app + (".used" if used else ""))

    def test_a_start_without_a_frame_arms_one_diagnostic_launch_and_says_so(self):
        self.seed()
        self.end(start=0, length=6)
        self.assertTrue(self.flag().is_file())
        text = self.said.getvalue()
        self.assertIn("app %s (Mad Max): its next start writes Proton's log" % MAD_MAX, text)
        self.assertIn("DD_EXIT_DIAG=0", text)

    def test_it_is_armed_once_while_armed_and_not_again_after_the_diagnostic_launch_failed_too(self):
        self.seed(auto=False)
        self.end(start=0, length=6)
        self.end(pid=1100, start=20, length=6)
        self.assertEqual(self.said.getvalue().count("its next start writes Proton's log"), 1)
        # the diagnostic launch took it (droiddeck-game-env renames it), and that launch closed again: no second one
        self.flag().rename(self.flag(used=True))
        self.end(pid=1200, start=40, length=6)
        self.assertFalse(self.flag().exists())
        self.assertEqual(self.said.getvalue().count("its next start writes Proton's log"), 1)

    def test_a_run_that_shows_frames_clears_it_so_a_later_failure_gets_one_again(self):
        self.seed(auto=False)
        self.end(start=0, length=6)
        self.flag().rename(self.flag(used=True))
        self.write_frames(1301, "MainThread", 500)
        self.end(pid=1300, start=30, length=40, children=(1301,))
        self.assertFalse(self.flag().exists())
        self.assertFalse(self.flag(used=True).exists())
        self.end(pid=1400, start=100, length=6)
        self.assertTrue(self.flag().is_file())

    def test_a_long_run_or_a_session_without_frame_counts_arms_nothing(self):
        self.seed()
        self.end(start=0, length=300)
        self.assertFalse(self.flag().exists())
        (self.frames / "vkbridge-frames-9000.txt").unlink()
        self.end(pid=1100, start=400, length=6)
        self.assertFalse(self.flag().exists())

    def test_the_switch_turns_it_off(self):
        self.seed()
        with mock.patch.dict(os.environ, {"DD_EXIT_DIAG": "0"}):
            self.end(start=0, length=6)
        self.assertFalse(self.flag().exists())
        self.assertNotIn("its next start writes Proton's log", self.said.getvalue())

    def test_the_launch_without_the_client_arms_it_too(self):
        state = {}
        kind, _, _ = C["judge_launch"](state, str(self.steam), MAD_MAX, TOOL, 0, 6, "nothing")
        self.assertEqual(kind, "fail")
        self.assertTrue(C["arm_exit_diag"](MAD_MAX))
        self.assertFalse(C["arm_exit_diag"](MAD_MAX))
        C["clear_exit_diag"](MAD_MAX)
        self.assertFalse(self.flag().exists())


class LaunchBase(unittest.TestCase):
    """droiddeck-game-env takes the flag at the game's launch (one rename) and sets the logs for that launch only."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.home = Path(self.tmp.name)
        self.session = self.home / "session"
        self.session.mkdir()
        self.flags = self.home / ".local/share/droiddeck-compat/exit-diag"
        self.probe = self.home / "proton"
        self.probe.write_text("#!" + sys.executable + "\nimport json, os\nprint(json.dumps(dict(os.environ)))\n")
        self.probe.chmod(0o755)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("PROTON_", "DXVK_", "VKD3D_", "WINEDEBUG", "DD_EXIT"))}
        self.env.update(HOME=self.tmp.name, STEAM_COMPAT_DATA_PATH=str(self.home / "compatdata/424840"), DD_DEBUG_DIR=str(self.session))

    def launch(self, verb="waitforexitandrun", **extra):
        r = subprocess.run([sys.executable, str(BIN / "droiddeck-game-env"), str(self.probe), verb, "game.exe"],
                           env={**self.env, **extra}, text=True, capture_output=True, check=True)
        return json.loads(r.stdout), r.stderr

    def arm(self, app="424840"):
        self.flags.mkdir(parents=True, exist_ok=True)
        (self.flags / app).write_text("1\n")


class LaunchTest(LaunchBase):
    def test_a_launch_without_the_flag_gets_no_log_settings(self):
        env, err = self.launch()
        for key in ("PROTON_LOG", "PROTON_LOG_DIR"):
            self.assertNotIn(key, env)
        # only the launch log defaults (test_launch_log_defaults): to stderr, never a file in the game folder
        self.assertEqual((env["DXVK_LOG_LEVEL"], env["DXVK_LOG_PATH"], env["VKD3D_DEBUG"]), ("info", "none", "err"))
        self.assertNotIn("exit-diag", err)
        self.assertFalse((self.session / "exit-diag").exists())

    def test_the_armed_launch_gets_the_logs_once_and_takes_the_flag(self):
        self.arm()
        env, err = self.launch()
        out = str(self.session / "exit-diag")
        self.assertEqual((env["PROTON_LOG"], env["PROTON_LOG_DIR"], env["DXVK_LOG_PATH"]), ("1", out, out))
        self.assertEqual((env["DXVK_LOG_LEVEL"], env["VKD3D_DEBUG"]), ("info", "warn"))
        self.assertTrue(os.path.isdir(out))
        self.assertIn("droiddeck-game-env: app 424840 closed at its last start without showing a frame", err)
        self.assertIn("this launch only", err)
        self.assertFalse((self.flags / "424840").exists())
        self.assertTrue((self.flags / "424840.used").exists())
        env, err = self.launch()
        self.assertNotIn("PROTON_LOG", env)

    def test_another_title_or_a_non_game_verb_does_not_take_it(self):
        self.arm("999")
        env, _ = self.launch()
        self.assertNotIn("PROTON_LOG", env)
        self.arm()
        env, _ = self.launch(verb="run")
        self.assertNotIn("PROTON_LOG", env)
        self.assertTrue((self.flags / "424840").exists())

    def test_the_players_own_log_settings_are_kept(self):
        self.arm()
        env, err = self.launch(PROTON_LOG="1", PROTON_LOG_DIR="/sdcard/mine", DXVK_LOG_LEVEL="debug")
        self.assertEqual((env["PROTON_LOG_DIR"], env["DXVK_LOG_LEVEL"]), ("/sdcard/mine", "debug"))
        self.assertEqual(env["VKD3D_DEBUG"], "warn")

    def test_without_a_session_log_folder_nothing_is_set_and_it_says_why(self):
        self.arm()
        env, err = self.launch(DD_DEBUG_DIR="")
        self.assertNotIn("PROTON_LOG", env)
        self.assertIn("exit diagnostics skipped", err)

    def test_the_switch_turns_it_off_at_launch_too(self):
        self.arm()
        env, _ = self.launch(DD_EXIT_DIAG="0")
        self.assertNotIn("PROTON_LOG", env)


# DXVK's own log lines (the info lines that matter; device feature dumps left out).
# a player log (POCO X6 Pro, Mali-G615 r44p1): God of War took an 11_0 device and closed before a swapchain
# (exit-diag/GoW_d3d11.log:242-249); its window said "Version Not Supported".
GOW_11_0 = """info:  Game: GoW.exe
info:  DXVK: v3.1.1
info:  D3D11InternalCreateDevice: Maximum supported feature level: D3D_FEATURE_LEVEL_11_0
info:  D3D11InternalCreateDevice: Using feature level D3D_FEATURE_LEVEL_11_0
info:  DXGI: VK_FORMAT_A8_UNORM_KHR -> VK_FORMAT_R8_UNORM
warn:  D3D11DXGIDevice::QueryInterface: Unknown interface query
warn:  OpenXR: Unable to get required Vulkan instance extensions size
warn:  OpenXR: Unable to get required Vulkan Device extensions size
"""
# Dark Souls III on the S10+ (v055-d2d3-s10plus D2A4 DarkSoulsIII_d3d11.log:267-275): 11_0 and a swapchain = it runs.
DS3_11_0 = """info:  Game: DarkSoulsIII.exe
info:  D3D11InternalCreateDevice: Maximum supported feature level: D3D_FEATURE_LEVEL_11_0
info:  D3D11InternalCreateDevice: Using feature level D3D_FEATURE_LEVEL_11_0
info:  Presenter: Actual swapchain properties:
info:    Format:          VK_FORMAT_B8G8R8A8_UNORM
"""
ONLY_11_1 = """info:  D3D11InternalCreateDevice: Maximum supported feature level: D3D_FEATURE_LEVEL_11_0
err:   D3D11InternalCreateDevice: Minimum required feature level D3D_FEATURE_LEVEL_11_1 not supported
"""
ONLY_12_0 = ONLY_11_1.replace("D3D_FEATURE_LEVEL_11_1 not", "D3D_FEATURE_LEVEL_12_0 not")
OFFERED_11_1 = GOW_11_0.replace("Maximum supported feature level: D3D_FEATURE_LEVEL_11_0",
                                "Maximum supported feature level: D3D_FEATURE_LEVEL_11_1")
FL = "d3d11.maxFeatureLevel=11_1"


class SteamApiSnoopTest(LaunchBase):
    """Two player logs (Mafia II Classic): mafia2.exe quits 0.17 s after loading steamclient.dll with no traced Steam API call. Wine's
    +relay covers only builtin DLLs; +snoop traces calls into NATIVE ones (steam_api.dll), and the prefix registry value
    HKCU\\Software\\Wine\\Debug SnoopInclude="steam_api.*" limits it to that DLL (proved on a G720 tablet, wow64+FEX, 11-27: 'CALL
    steam_api.SteamAPI_RestartAppIfNecessary(0000c3d2)' / 'RET ... retval=00000001', other.dll not traced). The exit-diagnostics launch
    only: the value is written into the prefix's user.reg, and +snoop is added only when it reads back (never an unfiltered +snoop)."""

    HEAD = "[Software\\\\Wine\\\\Debug] 1793491063"

    def user_reg(self, text):
        reg = self.home / "compatdata/424840/pfx/user.reg"
        reg.parent.mkdir(parents=True, exist_ok=True)
        reg.write_text(text)
        return reg

    def test_the_armed_launch_snoops_steam_api_through_the_prefix_registry(self):
        reg = self.user_reg("WINE REGISTRY Version 2\n\n%s\n#time=1dd69939e8d34be\n\"RelayExclude\"=\"ntdll.RtlEnterCriticalSection\"\n\n"
                            "[Software\\\\Wine\\\\X] 1\n\"a\"=\"b\"\n" % self.HEAD)
        self.arm()
        env, err = self.launch()
        self.assertIn("+snoop", env["WINEDEBUG"].split(","))
        text = reg.read_text()
        section = text[text.index(self.HEAD):text.index("[Software\\\\Wine\\\\X]")]
        self.assertIn('"SnoopInclude"="steam_api.*"', section)
        self.assertIn('"RelayExclude"="ntdll.RtlEnterCriticalSection"', section)
        self.assertEqual(text.count('"SnoopInclude"'), 1)
        self.assertIn("steam_api", err)
        # the next armed launch does not add it twice
        self.arm()
        self.launch()
        self.assertEqual(reg.read_text().count('"SnoopInclude"'), 1)

    def test_a_prefix_without_the_section_gets_one(self):
        reg = self.user_reg("WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\X] 1\n\"a\"=\"b\"\n")
        self.arm()
        env, err = self.launch()
        self.assertIn("+snoop", env["WINEDEBUG"].split(","))
        self.assertIn('[Software\\\\Wine\\\\Debug]', reg.read_text())
        self.assertIn('"SnoopInclude"="steam_api.*"', reg.read_text())

    def test_no_registry_no_snoop_and_no_flag_no_change(self):
        self.arm()
        env, err = self.launch()  # no pfx/user.reg yet (a new prefix): no +snoop at all
        self.assertNotIn("+snoop", env["WINEDEBUG"].split(","))
        reg = self.user_reg("WINE REGISTRY Version 2\n")
        env, err = self.launch()  # not armed: nothing written, nothing set
        self.assertNotIn("PROTON_LOG", env)
        self.assertNotIn("SnoopInclude", reg.read_text())

    def test_the_players_own_winedebug_is_kept_without_snoop(self):
        self.user_reg("WINE REGISTRY Version 2\n")
        self.arm()
        env, err = self.launch(WINEDEBUG="+relay")
        self.assertEqual(env["WINEDEBUG"], "+relay")


class WatchedTitleTest(LaunchBase):
    """RE5-FABLE: Resident Evil 5 (21690) closes at its start and the one diagnostic launch per streak missed it twice (log T022
    sent before it, log T023 after the used mark). A watched title's every start is a diagnostic launch until a run shows a frame."""
    RE5 = "21690"
    EXTRA = "+volume,+module,+ver,+reg,+toolhelp,+service,+iphlpapi,+wbemprox,warn+file,warn+virtual"

    def setUp(self):
        super().setUp()
        self.env["STEAM_COMPAT_DATA_PATH"] = str(self.home / "compatdata" / self.RE5)

    def test_every_start_is_a_diagnostic_launch_with_or_without_marks(self):
        out = str(self.session / "exit-diag")
        for marks in ((), (".used",), ("",)):  # fresh install; his phone today (used mark, version 2); armed
            for name in (self.RE5, self.RE5 + ".used"):
                (self.flags / name).unlink(missing_ok=True)
            self.flags.mkdir(parents=True, exist_ok=True)
            for suffix in marks:
                (self.flags / (self.RE5 + suffix)).write_text("1 v2\n")
            for _ in range(2):  # and again at the next start: no once-per-streak limit
                env, err = self.launch()
                self.assertEqual((env["PROTON_LOG"], env["PROTON_LOG_DIR"], env["FEX_SILENTLOG"]), ("1", out, "0"), marks)
                self.assertTrue(env["WINEDEBUG"].endswith("+process," + self.EXTRA), env["WINEDEBUG"])
                self.assertIn("+seh", env["WINEDEBUG"])
                self.assertIn("droiddeck-game-env: app 21690 ", err)
                self.assertIn("this launch only", err)
            self.assertIn("app 21690 has not shown a frame on this install yet", err)  # the start no flag armed

    def test_a_run_that_showed_a_frame_ends_it_for_good(self):
        self.assertTrue(C["exit_diag_watch_ok"](self.RE5, str(self.flags.parent)))
        self.assertTrue((self.flags / (self.RE5 + ".ok")).is_file())
        env, err = self.launch()
        self.assertNotIn("PROTON_LOG", env)
        self.assertNotIn("exit-diag", err)
        self.arm(self.RE5)  # a later failure streak: the normal one launch, with the same extra channels
        env, err = self.launch()
        self.assertEqual(env["PROTON_LOG"], "1")
        self.assertIn("app 21690 closed at its last start without showing a frame", err)
        self.assertTrue(env["WINEDEBUG"].endswith(self.EXTRA))
        env, err = self.launch()
        self.assertNotIn("PROTON_LOG", env)

    def test_the_frames_judge_leaves_the_ok_mark_only_for_watched_titles(self):
        folder = str(self.flags.parent)
        C["exit_diag_after_frames"](self.RE5, 600, [], environ={}, directory=folder)
        self.assertTrue((self.flags / (self.RE5 + ".ok")).is_file())
        C["exit_diag_after_frames"]("424840", 600, [], environ={}, directory=folder)
        self.assertEqual(sorted(p.name for p in self.flags.iterdir()), [self.RE5 + ".ok"])
        self.assertFalse(C["exit_diag_watch_ok"]("424840", folder))

    def test_the_two_lists_name_the_same_titles_and_other_titles_are_untouched(self):
        self.assertEqual(sorted(MODULE["EXIT_DIAG_WATCH"]), sorted(C["EXIT_DIAG_WATCH"]))
        self.assertEqual(MODULE["EXIT_DIAG_WATCH"][self.RE5], self.EXTRA)
        self.env["STEAM_COMPAT_DATA_PATH"] = str(self.home / "compatdata/424840")
        env, err = self.launch()  # no flag: nothing
        self.assertNotIn("PROTON_LOG", env)
        self.arm()
        env, err = self.launch()  # its one armed launch: the set as before, no extra channels
        self.assertEqual(env["WINEDEBUG"], "+timestamp,+pid,+tid,+seh,+threadname,+debugstr,+loaddll,+mscoree,+msgbox,+process")
        self.assertFalse((self.flags / "424840.ok").exists())

    def test_the_players_own_winedebug_and_the_off_switch_are_kept(self):
        env, err = self.launch(WINEDEBUG="+relay")
        self.assertEqual((env["WINEDEBUG"], env["PROTON_LOG"]), ("+relay", "1"))
        env, err = self.launch(DD_EXIT_DIAG="0")
        self.assertNotIn("PROTON_LOG", env)


class FeatureLevelFromTheGamesOwnLogTest(LaunchBase):
    """D3D11 titles that need feature level 11_1 (God of War: "You need at least D3D_FEATURE_LEVEL_11_1"). DXVK offers
    11_1 only with logicOp AND vertexPipelineStoresAndAtomics (d3d11_features.cpp:199-202, DXVK 3.1.1+); no Mali driver
    reports vertexPipelineStoresAndAtomics, r44p1 and older not logicOp either. A title not on the list (row 181/226)
    is known by its own DXVK log from the diagnostic launch after a start without a frame: from the launch after that,
    it is offered 11_1 on the Mali bridge. A title that runs never gets a diagnostic launch, so never this."""

    def setUp(self):
        super().setUp()
        self.env.update(DD_VKBRIDGE="1")
        self.learned = self.home / ".local/share/droiddeck-compat/fl11_1"

    def diag_launch(self, log=None, exe="GoW", app="424840"):
        """A start without a frame armed the flag; this launch is the diagnostic one; the game writes `log` and closes."""
        self.arm(app)
        env, err = self.launch(STEAM_COMPAT_DATA_PATH=str(self.home / ("compatdata/" + app)))
        self.assertNotIn("DXVK_CONFIG", env)  # the diagnostic launch itself is at the game's usual level
        if log is not None:
            Path(env["DXVK_LOG_PATH"], exe + "_d3d11.log").write_text(log)
        return env

    def offered(self, app="424840", **extra):
        env, err = self.launch(STEAM_COMPAT_DATA_PATH=str(self.home / ("compatdata/" + app)), **extra)
        return env.get("DXVK_CONFIG"), [l for l in err.splitlines() if "feature level 11_1" in l]

    def test_the_log_lines_that_mean_the_game_wants_11_1(self):
        wants = MODULE["dxvk_wants_fl11_1"]
        self.assertIn("closed before making a swapchain", wants(GOW_11_0))
        self.assertIn("asks for at least D3D_FEATURE_LEVEL_11_1", wants(ONLY_11_1))
        # It runs at 11_0, 11_1 would not be enough, DXVK already offered 11_1, or no D3D11 device at all: nothing.
        for text in (DS3_11_0, ONLY_12_0, OFFERED_11_1, "", "info:  D3D9DeviceEx: ...\n"):
            self.assertIsNone(wants(text), text)
        # The last device counts: one made after an 11_0 device with a swapchain closed it is what the game did last.
        self.assertIsNotNone(wants(DS3_11_0 + GOW_11_0))
        self.assertIsNone(wants(GOW_11_0 + DS3_11_0))

    def test_a_title_that_stopped_at_11_0_is_offered_11_1_from_the_launch_after_its_diagnostic_launch(self):
        self.diag_launch(GOW_11_0)
        value, lines = self.offered()
        self.assertEqual(value, FL)
        self.assertEqual(len(lines), 1)
        self.assertIn("app 424840", lines[0])
        self.assertIn("GoW_d3d11.log", lines[0])
        self.assertTrue((self.learned / "424840").is_file())
        # Kept: a run that showed frames clears the exit-diag marks, not this.
        for mark in (self.flags / "424840.used", self.flags / "424840.logs"):
            if mark.exists():
                mark.unlink()
        self.assertEqual(self.offered()[0], FL)
        # Only on the Mali bridge; a player's own feature level stays theirs.
        self.assertEqual(self.offered(DD_VKBRIDGE="0"), (None, []))
        self.assertEqual(self.offered(DXVK_CONFIG="d3d11.maxFeatureLevel=11_0")[0], "d3d11.maxFeatureLevel=11_0")

    def test_a_game_asking_only_for_11_1_is_offered_it_too(self):
        self.diag_launch(ONLY_11_1, exe="Game-Win64-Shipping")
        self.assertEqual(self.offered()[0], FL)

    def test_titles_whose_log_does_not_show_it_get_nothing(self):
        for app, log in (("101", DS3_11_0), ("102", ONLY_12_0), ("103", OFFERED_11_1), ("104", None)):
            self.diag_launch(log, app=app)
            self.assertEqual(self.offered(app), (None, []), app)
            self.assertFalse((self.learned / app).exists(), app)

    def test_another_titles_diagnostic_log_in_the_same_folder_is_not_taken(self):
        self.diag_launch(None, app="201")              # title 201 closed: its log says nothing about 11_1
        self.diag_launch(GOW_11_0, app="202")          # title 202's diagnostic launch, later, in the same session folder
        self.assertEqual(self.offered("201"), (None, []))
        self.assertEqual(self.offered("202")[0], FL)

    def test_a_listed_game_is_said_once(self):
        # God of War is on the list (rows 181/226): 11_1 from its first start, the diagnostic one included, one line each.
        self.arm("1593500")
        for _ in range(2):
            value, lines = self.offered("1593500")
            self.assertEqual((value, len(lines)), (FL, 1))
            self.assertIn("God of War", lines[0])


if __name__ == "__main__":
    unittest.main()
