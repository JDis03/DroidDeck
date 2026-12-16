"""log T047 (a player, POCO X8 Pro, Tomb Raider: Anniversary 8000): every failing start was Steam's "Setup" launch entry
(gameprocess_log: '... waitforexitandrun '.../tra.exe' -setup'): the game's settings dialog only, exit code 0 after OK, no device,
no frame. The guard counted it ('closed after 26 s ... without showing a frame (3 in a row)') and its Proton-move path was armed;
he cycled through 4 Protons. A Setup entry that ends by itself is not a failed start: not counted, no exit diagnostics, no
move; the log and the at-exit file (which the Send logs report's Summary reads) say plainly it was the Setup entry and to
start the game with Play."""
import contextlib
from pathlib import Path
import sys
import unittest
from unittest import mock
import os

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_fallback import LAUNCH, Base, finished, run_text  # noqa: E402
from test_steam_compat_respect import C, MAD_MAX, TOOL  # noqa: E402

SETUP = ("[%(when)s] AppID %(app)s adding PID %(pid)d as a tracked process \"/root/.local/share/Steam/linuxarm64/steam-launch-wrapper "
         "--oom-score-adjust 900 -- /root/.local/share/Steam/steamrtarm64/reaper SteamLaunch AppId=%(app)s -- "
         "'/root/.local/share/Steam/compatibilitytools.d/%(tool)s'/droiddeck-proton-wrap waitforexitandrun  "
         "'/root/.local/share/Steam/steamapps/common/Mad Max/%(exe)s' -setup\"\n")
CONFIG_EXE = SETUP.replace(" -setup\"", "\"")


class SetupEntryTest(Base):
    def setUp(self):
        super().setUp()
        self.session = Path(self.tmp.name) / "2026-11-11-04-steam"
        self.session.mkdir()
        (self.session / "session.log").write_text("")
        patcher = mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(self.session)})
        patcher.start()
        self.addCleanup(patcher.stop)

    def setup_end(self, **kwargs):
        kwargs.setdefault("template", SETUP)
        kwargs.setdefault("exe", "tra.exe")
        run = finished(run_text(**kwargs))[0]
        with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
            self.helper.judge_run(run)
        return run

    def at_exit(self):
        return sorted((self.session / "exit-diag").glob("*-at-exit*.txt")) if (self.session / "exit-diag").is_dir() else []

    def test_the_tracker_keeps_the_words_after_the_exe(self):
        run = finished(run_text(template=SETUP, exe="tra.exe"))[0]
        self.assertEqual(run["args"], ["-setup"])
        self.assertEqual(C["setup_entry"](run), "-setup")
        plain = finished(run_text(exe="tra.exe"))[0]
        self.assertEqual(plain["args"], [])
        self.assertIsNone(C["setup_entry"](plain))

    def test_setup_and_config_words_and_tools_are_known_and_game_words_are_not(self):
        def entry(args, exe="game.exe"):
            return C["setup_entry"]({"args": list(args), "exe": exe})
        for word in ("-setup", "/setup", "--setup", "-SETUP", "-config", "/configure", "-settings"):
            self.assertEqual(entry([word]), word)
        for exe in ("Setup.exe", "config.exe", "Configure.exe", "configurator.exe", "Settings.exe"):
            self.assertEqual(entry([], exe), exe)
        for args in (["-windowed"], ["-dx11", "-skipintro"], ["-nolauncher"], ["-launcher"], ["setup"], ["-configfile=x.ini"]):
            self.assertIsNone(entry(args))
        for exe in ("tra.exe", "Launcher.exe", "re3.exe", "setupgame.exe"):
            self.assertIsNone(entry([], exe))

    def test_three_setup_starts_that_end_by_themselves_are_not_failed_starts(self):
        self.seed()
        for i, pid in enumerate((1000, 1100, 1200)):
            self.setup_end(pid=pid, start=i * 30, length=26, children=(pid + 1,))
        state = self.read_state()
        self.assertNotIn(MAD_MAX, state.get("start_runs", {}))
        self.assertNotIn("fallbacks", state)
        self.assertIsNone(self.notice())
        text = self.said.getvalue()
        self.assertNotIn("in a row", text)
        self.assertIn("app %s (Mad Max): the start at 22:00:00 was the game's Setup entry (launch options: -setup)" % MAD_MAX, text)
        self.assertIn("start the game with Play", text)
        self.assertIn("not counted as a failed start", text)
        self.assertNotIn(C["EXIT_DIAG_SAID"], text)

    def test_its_at_exit_file_says_it_was_the_setup_entry_for_the_send_logs_summary(self):
        self.seed()
        self.setup_end(length=26)
        files = self.at_exit()
        self.assertEqual([f.name for f in files], ["%s-0-at-exit.txt" % MAD_MAX])
        lines = files[0].read_text().splitlines()
        # SessionLogShare.reportWithStarts takes the title from the first line before ": a start that closed" and the Why lines
        self.assertTrue(lines[0].startswith("%s (Mad Max): a start that closed without showing a frame" % MAD_MAX), lines[0])
        self.assertIn("not counted against %s" % TOOL, lines[0])
        why = [line for line in lines if line.startswith("Why: ")]
        self.assertTrue(why[0].startswith("Why: this start was the game's Setup entry (launch options: -setup)"), why)
        self.assertIn("start the game with Play", why[0])

    def test_a_setup_entry_does_not_reset_or_add_to_an_earlier_count(self):
        self.seed(start_runs={MAD_MAX: {TOOL: {"fails": 1, "last": 1}}})
        self.setup_end(length=20)
        self.assertEqual(self.read_state()["start_runs"][MAD_MAX][TOOL]["fails"], 1)

    def test_a_setup_entry_that_crashed_is_still_a_failed_start(self):
        self.seed()
        self.setup_end(length=5, code=1)
        self.assertEqual(self.read_state()["start_runs"][MAD_MAX][TOOL]["fails"], 1)
        self.assertIn("(1 in a row)", self.said.getvalue())

    def test_a_config_tool_entry_is_a_setup_entry_too(self):
        self.seed()
        self.setup_end(template=CONFIG_EXE, exe="Configurator.exe", length=12)
        self.assertNotIn(MAD_MAX, self.read_state().get("start_runs", {}))
        self.assertIn("was the game's Setup entry (Configurator.exe)", self.said.getvalue())

    def test_the_play_entry_without_a_frame_is_still_counted(self):
        self.seed()
        self.setup_end(template=LAUNCH, length=26)
        self.assertEqual(self.read_state()["start_runs"][MAD_MAX][TOOL]["fails"], 1)
        self.assertIn("(1 in a row)", self.said.getvalue())

    def test_a_setup_entry_that_went_on_to_show_frames_is_an_ordinary_good_run(self):
        self.seed(start_runs={MAD_MAX: {TOOL: {"fails": 2, "last": 1}}})
        self.write_frames(1001, "tra.exe", 300)
        self.setup_end(length=40)
        self.assertNotIn(MAD_MAX, self.read_state().get("start_runs", {}))
        self.assertNotIn("Setup entry", self.said.getvalue())


if __name__ == "__main__":
    unittest.main()
