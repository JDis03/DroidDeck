"""LOGJUDGE (11-28): a game exe that lives under about a second is never seen by exe_watch (it looks once the run shows up in
Steam's gameprocess_log, read once a second): Mafia II Classic's mafia2.exe (50130, Galaxy Tab S10+, 11-27) lived 0.66 s by its
own Proton log, Steam kept the run 60 s, the judge said nothing ('ignored'): no count, no exit-diagnostics start. With game debug
logs on, the launch's own Proton log says when the exe's process started and when it ended (+timestamp,+pid): that life decides
when exe_watch knows none. Logs off, a launcher that hands over to another exe, or a log without the exe: unchanged."""
import contextlib
import os
from pathlib import Path
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C, MAD_MAX, TOOL  # noqa: E402
from test_steam_compat_fallback import Base, run_text  # noqa: E402

FIXTURE = Path(__file__).resolve().parent / "data" / "logjudge-mafia2-50130.log"


def lines(text):
    return text.splitlines()


def proton_line(ts, pid, tid, rest):
    return "%.3f:%s:%s:%s" % (ts, pid, tid, rest)


class LogExeLifeTest(unittest.TestCase):
    def life(self, text, exe):
        return C["log_exe_life"](lines(text), exe)

    def test_mafia2_lives_two_thirds_of_a_second_by_its_own_log(self):
        life = self.life(FIXTURE.read_text(), "mafia2.exe")
        self.assertIsNotNone(life)
        self.assertAlmostEqual(life, 0.667, delta=0.05)  # 513390.397 (created) .. 513391.064 (its last line)

    def test_a_long_lived_exe_gives_its_long_life(self):
        text = "\n".join([
            proton_line(100.000, "0020", "0024", 'trace:process:NtCreateUserProcess L"\\\\??\\\\S:\\\\g\\\\game.exe" pid 0158 tid 015c handles 0xe4/0xe8'),
            proton_line(100.050, "0158", "015c", 'trace:loaddll:build_module Loaded L"S:\\\\g\\\\game.exe" at 00400000: native'),
            proton_line(250.000, "0158", "0170", "trace:seh:dispatch_exception code=406d1388 (EXCEPTION_WINE_NAME_THREAD)"),
            proton_line(400.000, "0158", "015c", "trace:process:NtTerminateProcess handle (nil), exit_code 0, process_exiting 0."),
        ])
        self.assertAlmostEqual(self.life(text, "game.exe"), 300.0, delta=0.01)

    def test_a_launcher_that_hands_over_to_another_exe_stays_unknown(self):
        text = "\n".join([
            proton_line(10.000, "0020", "0024", 'trace:process:NtCreateUserProcess L"\\\\??\\\\S:\\\\g\\\\launcher.exe" pid 0158 tid 015c handles 0xe4/0xe8'),
            proton_line(10.050, "0158", "015c", 'trace:loaddll:build_module Loaded L"S:\\\\g\\\\launcher.exe" at 00400000: native'),
            proton_line(11.000, "0158", "015c", 'trace:process:NtCreateUserProcess L"\\\\??\\\\S:\\\\g\\\\game.exe" pid 0170 tid 0174 handles 0xf0/0xf4'),
            proton_line(11.900, "0158", "015c", "trace:process:NtTerminateProcess handle (nil), exit_code 0, process_exiting 0."),
            proton_line(13.000, "0170", "0174", 'trace:loaddll:build_module Loaded L"S:\\\\g\\\\game.exe" at 00400000: native'),
        ])
        self.assertIsNone(self.life(text, "launcher.exe"))

    def test_a_log_without_the_exe_or_without_timestamps_is_unknown(self):
        self.assertIsNone(self.life(FIXTURE.read_text(), "other.exe"))
        no_ts = "\n".join(line.split(":", 1)[1] if line[:1].isdigit() else line for line in FIXTURE.read_text().splitlines())
        self.assertIsNone(self.life(no_ts, "mafia2.exe"))
        self.assertIsNone(self.life("", "mafia2.exe"))
        self.assertIsNone(C["log_exe_life"](None, "mafia2.exe"))
        self.assertIsNone(C["log_exe_life"](lines(FIXTURE.read_text()), None))


class HelperLogJudgeTest(Base):
    def game_log(self, text):
        games = Path(self.tmp.name) / "debug" / "games" / ("20261127-173131-abcdefgh-%s" % MAD_MAX)
        games.mkdir(parents=True)
        (games / ("steam-%s.log" % MAD_MAX)).write_text(text)
        return str(Path(self.tmp.name) / "debug")

    def judge(self, run):
        with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
            self.helper.judge_run(run)

    def test_the_mafia_shape_is_counted_from_its_own_log(self):
        self.seed()
        debug = self.game_log(FIXTURE.read_text().replace("mafia2.exe", "MadMax.exe"))
        run = C["GameRunTracker"]().feed(run_text(start=0, length=62))[0]
        self.assertNotIn("exe_life", run)  # exe_watch never saw it
        with mock.patch.dict(os.environ, {"DD_DEBUG_DIR": debug}):
            self.judge(run)
        self.assertEqual(self.read_state()["start_runs"][MAD_MAX][TOOL]["fails"], 1)
        self.assertIn("by its own log", self.said.getvalue())

    def test_a_long_lived_exe_in_its_log_stays_uncounted(self):
        self.seed()
        text = "\n".join([
            proton_line(100.000, "0020", "0024", 'trace:process:NtCreateUserProcess L"\\\\??\\\\S:\\\\g\\\\MadMax.exe" pid 0158 tid 015c handles 0xe4/0xe8'),
            proton_line(160.000, "0158", "015c", "trace:process:NtTerminateProcess handle (nil), exit_code 0, process_exiting 0."),
        ])
        debug = self.game_log(text)
        run = C["GameRunTracker"]().feed(run_text(start=0, length=62))[0]
        with mock.patch.dict(os.environ, {"DD_DEBUG_DIR": debug}):
            self.judge(run)
        self.assertEqual(self.read_state().get("start_runs", {}), {})

    def test_without_game_logs_it_is_todays_judgement(self):
        self.seed()
        run = C["GameRunTracker"]().feed(run_text(start=0, length=62))[0]
        with mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(Path(self.tmp.name) / "nologs")}):
            self.judge(run)
        self.assertEqual(self.read_state().get("start_runs", {}), {})


if __name__ == "__main__":
    unittest.main()
