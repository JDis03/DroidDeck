"""LOG-AUDIT: what a player's FIRST Send logs must already hold.

1. A game that closes soon after its first frames (log T030 Resident Evil Village ~9 frames; the log audit item 3b): the exit
   diagnostics armed only after a start with NO frame, and a run that showed frames CLEARED them, so a title that crashes 20 s into
   play never got Proton's log, +seh or FEX's lines. Now a run that showed frames but ended within DD_EARLY_EXIT_SECONDS (120 s)
   of its start, not stopped by the session, arms the same one diagnostic launch: on a test build (DD_DIAG_ALL=1) always, on a
   release only when Wine/Proton named a crash, an error box or an illegal instruction. Once per streak: the marks stay while it
   keeps closing early and go only after a run that lasts past the window (a title that always dies there gets ONE diag launch).
2. Test builds, every launch: vkd3d-proton at "info" (its level order is none < err < info < fixme < warn, libs/vkd3d-common/debug.c
   in v3.0b; every INFO outside VKD3D_CONFIG debug flags is printed once per device/swapchain: build, VKD3D_CONFIG, the game's
   quirks, shader model/DXR enablement, memory topology) and vkd3d-shader errors (VKD3D_SHADER_DEBUG=err: a shader that failed to
   translate, printed once per failure). warn stays in the diagnostic launch only (it includes every FIXME).
3. The diagnostic launch: +process too (kernelbase CreateProcessInternalW: which program a launcher started, with its command
   line; ntdll NtQueryInformationProcess traces per call, so only there)."""
import contextlib
import io
import os
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C, MAD_MAX, TOOL  # noqa: E402
from test_steam_compat_fallback import Base  # noqa: E402
from test_exit_diag import LaunchBase  # noqa: E402
import test_steam_compat_shortcuts as shortcuts  # noqa: E402

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
GE = runpy.run_path(str(BIN / "droiddeck-game-env"))
# a player log-style crash line (Wine prints it on the game's own stderr when nothing handles the fault)
CRASH = "wine: Unhandled page fault on read access to 0000000000000010 at address 0000000140123456 (thread 0124), starting debugger..."


class EarlyExitSteamTest(Base):
    """A Steam session's runs (droiddeck-steam-compat judge_run)."""

    def setUp(self):
        super().setUp()
        self.log = Path(self.tmp.name) / "session.log"
        self.log.write_text("== droiddeck-session run\n")
        os.environ["DD_LOG"] = str(self.log)
        os.environ.pop("DD_DIAG_ALL", None)
        os.environ.pop("DD_EARLY_EXIT_SECONDS", None)

    def flag(self, used=False):
        return self.state / "exit-diag" / (MAD_MAX + (".used" if used else ""))

    def run_with_frames(self, pid, start, length):
        self.write_frames(pid + 1, "MadMax.exe", 500)
        return self.end(pid=pid, start=start, length=length, children=(pid + 1,))

    def test_a_test_build_run_that_closes_soon_after_its_first_frames_arms_one_diagnostic_launch(self):
        self.seed(auto=False)
        os.environ["DD_DIAG_ALL"] = "1"
        self.run_with_frames(1300, 0, 40)
        self.assertTrue(self.flag().is_file())
        self.assertIn("early", self.flag().read_text())
        text = self.said.getvalue()
        self.assertIn("app %s (Mad Max): closed 40 s after its start, after showing frames" % MAD_MAX, text)
        self.assertIn(C["EXIT_DIAG_SAID"], text)

    def test_once_per_streak_and_a_run_past_the_window_clears_it(self):
        self.seed(auto=False)
        os.environ["DD_DIAG_ALL"] = "1"
        self.run_with_frames(1300, 0, 40)
        self.flag().rename(self.flag(used=True))  # the diagnostic launch took it (droiddeck-game-env renames it)
        self.run_with_frames(1400, 100, 30)        # and closed early again: no second one
        self.assertFalse(self.flag().exists())
        self.assertTrue(self.flag(used=True).exists())
        self.assertEqual(self.said.getvalue().count(C["EXIT_DIAG_SAID"]), 1)
        self.run_with_frames(1500, 300, 600)       # a run past the window ends the streak
        self.assertFalse(self.flag().exists())
        self.assertFalse(self.flag(used=True).exists())
        self.run_with_frames(1600, 1000, 20)       # so a later early close gets one again
        self.assertTrue(self.flag().is_file())

    def test_a_release_build_arms_it_only_when_wine_named_a_crash(self):
        self.seed(auto=False)
        self.run_with_frames(1300, 0, 40)
        self.assertFalse(self.flag().exists())
        with self.log.open("a") as f:
            f.write(CRASH + "\n")
        self.run_with_frames(1400, 100, 40)
        self.assertTrue(self.flag().is_file())
        self.assertIn("The game crashed", self.said.getvalue())

    def test_a_long_run_or_the_switch_arms_nothing(self):
        self.seed(auto=False)
        os.environ["DD_DIAG_ALL"] = "1"
        self.run_with_frames(1300, 0, 600)
        self.assertFalse(self.flag().exists())
        os.environ["DD_EARLY_EXIT_SECONDS"] = "0"
        self.run_with_frames(1400, 1000, 40)
        self.assertFalse(self.flag().exists())
        os.environ["DD_EARLY_EXIT_SECONDS"] = ""
        with mock.patch.dict(os.environ, {"DD_EXIT_DIAG": "0"}):
            self.run_with_frames(1500, 2000, 40)
        self.assertFalse(self.flag().exists())

    def test_a_start_without_a_frame_is_judged_as_before(self):
        self.seed(auto=False)
        os.environ["DD_DIAG_ALL"] = "1"
        self.end(start=0, length=6)
        self.assertTrue(self.flag().is_file())
        self.assertNotIn("early", self.flag().read_text())


class EarlyExitHelperTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        patcher = mock.patch.dict(os.environ, {"DD_EXIT_DIAG": "1", "DD_EARLY_EXIT_SECONDS": "", "DD_DIAG_ALL": ""})
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_the_window_and_the_crash_classes(self):
        d = self.tmp.name
        self.assertEqual(C["EARLY_EXIT_SECONDS"], 120)
        armed, reasons = C["exit_diag_after_frames"]("10", 30, [], environ={"DD_DIAG_ALL": "1"}, directory=d)
        self.assertTrue(armed)
        self.assertEqual(reasons, [])
        armed, _ = C["exit_diag_after_frames"]("11", 30, [], environ={}, directory=d)
        self.assertFalse(armed)
        # an error box or an illegal instruction counts as a crash sign on a release build too
        box = "0130:trace:msgbox:MSGBOX_OnInit L\"Failed to initialize Wine helper buffer\""
        armed, reasons = C["exit_diag_after_frames"]("12", 30, [box], environ={}, directory=d)
        self.assertTrue(armed)
        # a DLL the game does without is no crash sign
        dll = "err:module:import_dll Library XINPUT9_1_0.dll (which is needed by L\"C:\\\\game.exe\") not found"
        self.assertFalse(C["exit_diag_after_frames"]("13", 30, [dll], environ={}, directory=d)[0])
        # past the window a crash sign still arms it (a player log, Batman Arkham Origins: exited ~133 s after its launch, no log
        # followed because the window was 120 s)
        self.assertTrue(C["exit_diag_after_frames"]("14", 121, [CRASH], environ={}, directory=d)[0])


class LateExitHelperTest(unittest.TestCase):
    """A run that showed frames and closed after the early window: an abnormal end (a crash sign in its lines, or an exit code
    other than 0) still gets the one diagnostic launch; a clean 0 exit clears the marks as before. A player log (Batman Arkham
    Origins, G720): the game closed ~133 s after its launch at its own loading screen, and its next start had no log either."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        patcher = mock.patch.dict(os.environ, {"DD_EXIT_DIAG": "1", "DD_EARLY_EXIT_SECONDS": "", "DD_DIAG_ALL": ""})
        patcher.start()
        self.addCleanup(patcher.stop)

    def flag(self, app):
        return Path(self.tmp.name) / "exit-diag" / app

    def test_a_late_exit_with_an_error_code_arms_it_and_says_late(self):
        armed, _ = C["exit_diag_after_frames"]("209000", 600, [], environ={}, directory=self.tmp.name, code=5)
        self.assertTrue(armed)
        self.assertIn("late", self.flag("209000").read_text())

    def test_a_late_exit_with_a_crash_line_arms_it_on_a_release(self):
        armed, _ = C["exit_diag_after_frames"]("209001", 900, [CRASH], environ={}, directory=self.tmp.name, code=0)
        self.assertTrue(armed)

    def test_a_late_clean_exit_does_not_and_clears_the_marks(self):
        d = Path(self.tmp.name) / "exit-diag"
        d.mkdir(parents=True)
        (d / "209002").write_text("1700000000000 v2\n")
        armed, _ = C["exit_diag_after_frames"]("209002", 900, [], environ={}, directory=self.tmp.name, code=0)
        self.assertFalse(armed)
        self.assertFalse(self.flag("209002").exists())

    def test_a_late_stop_by_steam_or_an_untracked_status_does_not_arm_it(self):
        # Steam's 'no longer tracking PID <launch>, exit code N' for a normal quit: 130 (SIGINT, Steam's stop) in ~42 % of our
        # runs longer than 120 s, -1 when Steam is not the parent; a SIGTERM/SIGKILL stop is no crash either
        d = Path(self.tmp.name) / "exit-diag"
        d.mkdir(parents=True)
        for app, code in (("209010", -1), ("209011", 130), ("209012", 143), ("209013", 137), ("209014", -15), ("209015", None)):
            (d / app).write_text("1700000000000 v2\n")
            armed, _ = C["exit_diag_after_frames"](app, 900, [], environ={}, directory=self.tmp.name, code=code)
            self.assertFalse(armed, "code %r armed the diagnostic launch" % (code,))
            self.assertFalse(self.flag(app).exists(), "code %r kept the marks" % (code,))

    def test_a_late_crash_signal_arms_it(self):
        for app, code in (("209020", 139), ("209021", -11), ("209022", 134)):
            armed, _ = C["exit_diag_after_frames"](app, 900, [], environ={}, directory=self.tmp.name, code=code)
            self.assertTrue(armed, "code %r did not arm the diagnostic launch" % (code,))


class EarlyExitLaunchTest(LaunchBase):
    def test_the_diagnostic_launch_says_why_it_was_armed(self):
        self.flags.mkdir(parents=True, exist_ok=True)
        (self.flags / "424840").write_text("1700000000000 v2 early\n")
        env, err = self.launch()
        self.assertEqual(env["PROTON_LOG"], "1")
        self.assertIn("droiddeck-game-env: app 424840 closed soon after its first frames at its last start", err)
        self.assertNotIn("without showing a frame", err)


class LateExitLaunchTest(LaunchBase):
    def test_the_diagnostic_launch_after_a_late_abnormal_exit_says_so(self):
        self.flags.mkdir(parents=True, exist_ok=True)
        (self.flags / "424840").write_text("1700000000000 v2 late\n")
        env, err = self.launch()
        self.assertEqual(env["PROTON_LOG"], "1")
        self.assertIn("droiddeck-game-env: app 424840 closed with a crash sign or an error exit at its last start", err)
        self.assertNotIn("without showing a frame", err)


class NoClientEarlyExitTest(shortcuts.ProtonRunTest):
    """A launch without the Steam client (droiddeck-proton-run judge): the stand-in tool writes a frame count and exits 3 at once."""

    def test_a_test_build_arms_it_after_frames_and_a_release_without_a_crash_line_does_not(self):
        self.write_state(default=TOOL, tools=self.catalog, own_proton=True, own_builds=[shortcuts.EXT], auto={shortcuts.SHORTCUT: TOOL})
        self.write_config({"0": TOOL, shortcuts.SHORTCUT: TOOL})
        self.prefix(shortcuts.SHORTCUT, "11.0-100")
        flag = self.state / "exit-diag" / shortcuts.SHORTCUT
        code, out = self.start_game(present=True)
        self.assertEqual(code, 3)
        self.assertFalse(flag.exists())
        code, out = self.start_game(present=True, extra={"DD_DIAG_ALL": "1"})
        self.assertTrue(flag.is_file(), out)
        self.assertIn("after showing frames", out)


class DiagSetTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def test_a_test_build_gets_vkd3d_warn_and_shader_errors_a_release_keeps_todays(self):
        env, line = GE["launch_log_defaults"]("424840", {"DD_DIAG_ALL": "1"}, home=self.tmp.name)
        # warn, not info: vkd3d-proton's levels are none < err < info < fixme < warn < trace, so info dropped every FIXME/WARN
        # line, the cause lines Send logs lacked (11-21: RE8 'Attempting to use FP64 operations in shader ... not supported')
        self.assertEqual((env["VKD3D_DEBUG"], env["VKD3D_SHADER_DEBUG"]), ("warn", "err"))
        self.assertIn("VKD3D_DEBUG=warn", line)
        env, _ = GE["launch_log_defaults"]("424840", {}, home=self.tmp.name)
        self.assertEqual((env["VKD3D_DEBUG"], env["VKD3D_SHADER_DEBUG"]), ("err", "none"))

    def test_the_diagnostic_launch_adds_process(self):
        wine = dict(GE["EXIT_DIAG_ENV"])["WINEDEBUG"].split(",")
        self.assertIn("+process", wine)
        for channel in ("+seh", "+msgbox", "+loaddll"):
            self.assertIn(channel, wine)
        for channel in ("+unwind", "+relay", "+virtual"):
            self.assertNotIn(channel, wine)


if __name__ == "__main__":
    unittest.main()


class Vkd3dWarnSizeTest(unittest.TestCase):
    """A warn-level vkd3d log of a known heavy title stays far under the log-spam watch (steam-compatibility LOG_SPAM_BYTES, 2 MB
    within a minute) even if it were all written in one minute: tools/tests/fixtures/vkd3d-re8-warn.log is a whole Resident Evil
    Village run at vkd3d-proton's default (warn) level (11-21, G925 tablet, 351 lines)."""
    def test_a_whole_re8_run_at_warn_is_under_the_spam_watch(self):
        import re as _re
        fixture = Path(__file__).resolve().parent / "fixtures" / "vkd3d-re8-warn.log"
        text = fixture.read_text(errors="replace")
        self.assertIn(":warn:", text)
        self.assertIn("FP64", text)
        src = (Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin/steam-compatibility").read_text()
        limit = eval(_re.search(r"^LOG_SPAM_BYTES = (.+)$", src, _re.M).group(1))
        self.assertLess(fixture.stat().st_size * 10, limit)
