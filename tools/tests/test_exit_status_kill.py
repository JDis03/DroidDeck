"""Ledger 355 (PIXEL-T55-RE3, 2026-11-12): re3.exe was SIGKILLed (a memory guard's 'kill 23201 re3.exe'), yet the guard line and
the at-exit file said "exit code 0 (the game ended itself, status 0)". The code is the status Steam logs when it stops tracking the
SteamLaunch wrapper (gameprocess_log 'no longer tracking PID 22845, exit code 0'; the exe itself is logged as -1), or proton's own
status in a direct launch: a game's own exit and a killed exe both give 0 there. So status 0 is said neutrally, and a kill line in
the launch's own lines that names one of its processes is quoted as the end. Nonzero codes, signals and the never-started path
keep their text; the Setup entry's check (code == 0) is not touched."""
import contextlib
import os
from pathlib import Path
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C  # noqa: E402
from test_steam_compat_fallback import Base, run_text  # noqa: E402
import test_at_exit_snapshot as T  # noqa: E402
from test_at_exit_snapshot import UA58_SESSION_LOG  # noqa: E402

GUARD_KILL = "10:35:24.047 kill 23201 re3.exe"
OOM_KILL = "Out of memory: Killed process 23201 (re3.exe) total-vm:8123456kB"
CLIENT_SIGNAL = "== steam: the client was ended by signal 9 (KILL); its last lines are above"
BRIDGE_EXIT = "10:35:25.026 vkbridge-server I process 23201 exited without destroying instance 34; cleaning up"


class StatusZeroTextTest(unittest.TestCase):
    def test_status_zero_alone_is_not_called_the_games_own_end(self):
        said = C["exit_summary"](0, [])
        self.assertNotIn("ended itself", said)
        self.assertTrue(said.startswith("exit code 0 ("), said)
        self.assertIn("kill", said)  # says that a kill gives the same status
        self.assertNotIn("ended itself", C["exit_text"](0))

    def test_a_kill_line_naming_the_exe_or_its_pid_is_the_end(self):
        for line in (GUARD_KILL, OOM_KILL):
            said = C["exit_summary"](0, [], lines=["info: x", line], pids={22845, 23201}, exe="/games/re3/re3.exe")
            self.assertIn("ended by a kill (%s)" % line.strip(), said)
            self.assertNotIn("ended itself", said)
        # the exe's name alone (no pid list) is enough, any case
        said = C["exit_summary"](0, [], lines=["kill 4242 RE3.EXE"], exe="C:\\games\\re3.exe")
        self.assertIn("ended by a kill (kill 4242 RE3.EXE)", said)

    def test_the_steam_clients_own_kill_is_the_end(self):
        said = C["exit_summary"](0, [], lines=[CLIENT_SIGNAL], pids={1000})
        self.assertIn("ended by a kill (%s)" % CLIENT_SIGNAL, said)

    def test_a_kill_of_another_process_or_the_bridges_normal_exit_line_is_not(self):
        other = C["exit_summary"](0, [], lines=["kill 999 other.exe", BRIDGE_EXIT, "process 23201 gone"], pids={23201},
                                  exe="/g/re3.exe")
        self.assertNotIn("ended by a kill", other)
        self.assertEqual(other, C["exit_summary"](0, []))
        # our own verdict lines quote exit texts: never read back as a kill
        own = "droiddeck-steam-compat: app 1 (x): ...; exit code 0 (ended by a kill (kill 23201 re3.exe))"
        self.assertNotIn("ended by a kill", C["exit_summary"](0, [], lines=[own], pids={23201}, exe="re3.exe"))

    def test_nonzero_codes_signals_and_never_started_keep_their_text(self):
        self.assertEqual(C["exit_summary"](1, [], lines=[GUARD_KILL], pids={23201}),
                         "exit code 1 (the game ended itself: ExitProcess/exit)")
        self.assertIn("signal 9 (SIGKILL)", C["exit_summary"](-9, [], lines=[GUARD_KILL], pids={23201}))
        never = [("Windows could not find the game's exe", "err:steam:run_process Failed", True)]
        self.assertEqual(C["exit_summary"](0, never, lines=[GUARD_KILL], pids={23201}),
                         "exit code 0 (the game's exe never started; its launcher ended)")
        self.assertIn("not known", C["exit_summary"](None, [], lines=[GUARD_KILL], pids={23201}))


class SnapshotKillTest(unittest.TestCase):
    setUp = T.SnapshotTest.setUp
    snap = T.SnapshotTest.snap
    def test_the_at_exit_file_names_the_kill(self):
        path = self.snap(code=0, pids={23856}, lines=["info: x", "kill 23856 re3.exe"])
        text = Path(path).read_text()
        self.assertIn("How it ended: exit code 0 (ended by a kill (kill 23856 re3.exe)", text)
        self.assertNotIn("ended itself", text)

    def test_status_zero_without_a_kill_is_neutral_in_the_file(self):
        text = Path(self.snap(code=0)).read_text()
        self.assertNotIn("ended itself", text)
        self.assertIn("How it ended: exit code 0 (", text)


class GuardKillTest(Base):
    """Through droiddeck-steam-compat's judge_run: the guard line of a failed start whose exe was killed."""

    def setUp(self):
        super().setUp()
        self.session = Path(self.tmp.name) / "session"
        self.session.mkdir()

    def judge(self, log):
        (self.session / "session.log").write_text(log)
        run = C["GameRunTracker"]().feed(run_text(start=0, length=4, code=0, exe="re3.exe"), log_from=0)[0]
        with mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(self.session)}):
            self.seed(auto=False)
            with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
                self.helper.judge_run(run)
        return self.said.getvalue()

    def test_a_killed_exe_is_said_as_killed_in_the_line_and_the_file(self):
        said = self.judge("info: start\nkill 1001 re3.exe\n")
        self.assertIn("without showing a frame", said)
        self.assertIn("exit code 0 (ended by a kill (kill 1001 re3.exe)", said)
        self.assertNotIn("ended itself", said)
        snap = next((self.session / "exit-diag").glob("*-at-exit.txt")).read_text()
        self.assertIn("ended by a kill (kill 1001 re3.exe)", snap)

    def test_status_zero_without_a_kill_line_is_neutral(self):
        said = self.judge("info: start\n")
        self.assertIn("without showing a frame", said)
        self.assertNotIn("ended itself", said)

    def test_the_ua58_never_started_launch_is_unchanged(self):
        said = self.judge(UA58_SESSION_LOG)
        self.assertIn("exit code 0 (the game's exe never started; its launcher ended)", said)


if __name__ == "__main__":
    unittest.main()
