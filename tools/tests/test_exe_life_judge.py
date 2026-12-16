"""Two player logs (Mafia II Classic, 50130, Galaxy Tab S10+, 2026-11-27): mafia2.exe loaded steamclient.dll and quit 1.2 s later
(NtTerminateProcess, status 0, no frame, Direct3D never created) but Steam kept the run's Wine tree 61-63 s. The judge read the
tree's life (62 s > START_FAIL_SECONDS) with evidence "nothing" as "ignored": no 'closed without showing a frame' line, no count, no
exit diagnostics for the next start. A run whose game exe is known to be gone within START_FAIL_SECONDS (run["exe_life"]) and that
showed nothing is a failed start whatever the tree's life; without that value, or with frames, nothing changes."""
import contextlib
import io
import os
from pathlib import Path
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C, MAD_MAX, TOOL  # noqa: E402
from test_steam_compat_fallback import Base, run_text  # noqa: E402

SECONDS = C["START_FAIL_SECONDS"]


def run(life=62, exe_life="absent", code=0, exe="mafia2.exe", **extra):
    found = {"app": MAD_MAX, "tool": TOOL, "start": 1000, "end": 1000 + life, "pids": {1, 2}, "code": code, "exe": exe, "args": []}
    if exe_life != "absent":
        found["exe_life"] = exe_life
    found.update(extra)
    return found


class ExeLifeJudgeTest(unittest.TestCase):
    def outcome(self, found, evidence="nothing", **kwargs):
        state = {}
        kind = C["start_run_outcome"](state, found, evidence, **kwargs)
        return kind, state

    def test_a_tree_that_outlived_its_exe_without_a_frame_is_a_failed_start(self):
        kind, state = self.outcome(run(life=62, exe_life=2))
        self.assertEqual(kind, "fail")
        self.assertEqual(state["start_runs"][MAD_MAX][TOOL]["fails"], 1)

    def test_the_sup1_switch_off_brings_back_the_tree_life_judgement(self):
        with mock.patch.dict(os.environ, {"DD_EXE_LIFE_JUDGE": "0"}):
            kind, state = self.outcome(run(life=62, exe_life=2))
        self.assertNotEqual(kind, "fail")
        self.assertNotIn(MAD_MAX, state.get("start_runs", {}))

    def test_an_exe_that_lived_as_long_as_the_tree_is_ignored_as_before(self):
        kind, state = self.outcome(run(life=62, exe_life=62))
        self.assertEqual(kind, "ignored")
        self.assertEqual(state["start_runs"], {})
        self.assertEqual(self.outcome(run(life=62, exe_life=SECONDS))[0], "ignored")  # the limit itself is not 'under'

    def test_a_run_with_frames_is_ok_whatever_the_exe_life(self):
        for evidence in ("presented", "gpu"):
            self.assertEqual(self.outcome(run(life=62, exe_life=2), evidence)[0], "ok")
            self.assertEqual(self.outcome(run(life=62, exe_life=62), evidence)[0], "ok")

    def test_without_an_exe_life_it_is_todays_judgement(self):
        self.assertEqual(self.outcome(run(life=62))[0], "ignored")
        self.assertEqual(self.outcome(run(life=62, exe_life=None))[0], "ignored")
        self.assertEqual(self.outcome(run(life=62, exe_life="garbage"))[0], "ignored")
        self.assertEqual(self.outcome(run(life=20))[0], "fail")
        self.assertEqual(self.outcome(run(life=20, exe_life=None))[0], "fail")

    def test_no_evidence_session_stays_unjudged(self):
        self.assertEqual(self.outcome(run(life=62, exe_life=2), "unknown")[0], "ignored")

    def test_a_setup_entry_or_a_2d_window_that_closed_is_still_not_a_failed_start(self):
        self.assertEqual(self.outcome(run(life=62, exe_life=3, exe="tra.exe", args=["-setup"]))[0], "setup")
        self.assertEqual(self.outcome(run(life=62, exe_life=3), window="launcher.exe")[0], "window")
        # a nonzero status is no Setup/window case
        self.assertEqual(self.outcome(run(life=62, exe_life=3, code=1))[0], "fail")


class FakeProc:
    """A /proc with a comm file per process."""

    def __init__(self, root):
        self.root = Path(root)

    def set(self, **names):
        for child in self.root.iterdir():
            for f in child.iterdir():
                f.unlink()
            child.rmdir()
        for pid, name in names.items():
            (self.root / pid.lstrip("p")).mkdir()
            (self.root / pid.lstrip("p") / "comm").write_text(name + "\n")


class ExeWatchTest(unittest.TestCase):
    def setUp(self):
        import tempfile
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.proc = FakeProc(self.tmp.name)

    def look(self, run, now):
        C["exe_watch"](run, now, proc=self.tmp.name)

    def test_the_exe_seen_and_then_gone_alone_gives_its_life(self):
        run = {"exe": "mafia2.exe"}
        self.proc.set(p1="explorer.exe", p2="mafia2.exe", p3="steam.exe")
        self.look(run, 100.0)
        self.look(run, 100.5)
        self.assertNotIn("exe_life", run)
        self.proc.set(p1="explorer.exe", p3="steam.exe", p4="wineserver")
        self.look(run, 101.5)
        self.assertEqual(run["exe_life"], 1)
        self.look(run, 150.0)  # later looks do not move it
        self.assertEqual(run["exe_life"], 1)

    def test_the_wine_services_of_a_real_prefix_do_not_hold_it_unknown(self):
        # a G720 tablet's process names (comm) in a running Proton prefix, 11-27 13:2x (Elden Ring): lsass.exe stays for the whole tree
        prefix = dict(p1="steam.exe", p2="services.exe", p3="winedevice.exe", p4="svchost.exe", p5="plugplay.exe", p6="winedevice.exe",
                      p7="lsass.exe", p8="explorer.exe", p9="rpcss.exe", p10="tabtip.exe", p11="wineboot.exe")
        run = {"exe": "mafia2.exe"}
        self.proc.set(p12="mafia2.exe", **prefix)
        self.look(run, 100.0)
        self.proc.set(**prefix)
        self.look(run, 102.0)
        self.assertEqual(run.get("exe_life"), 2)

    def test_an_exe_never_seen_stays_unknown(self):
        run = {"exe": "mafia2.exe"}
        self.proc.set(p1="explorer.exe")
        self.look(run, 100.0)
        self.look(run, 101.0)
        self.assertNotIn("exe_life", run)

    def test_another_game_program_alive_when_the_exe_goes_keeps_it_unknown(self):
        # a launcher that started the real exe, a relaunch, an anti-cheat helper
        run = {"exe": "launcher.exe"}
        self.proc.set(p1="launcher.exe")
        self.look(run, 100.0)
        self.proc.set(p1="game.exe", p2="explorer.exe")
        self.look(run, 102.0)
        self.proc.set(p2="explorer.exe")  # the real game is gone too, later: still no verdict from the launcher's end
        self.look(run, 105.0)
        self.assertNotIn("exe_life", run)

    def test_an_exe_that_shows_again_clears_its_life(self):
        run = {"exe": "game.exe"}
        self.proc.set(p1="game.exe")
        self.look(run, 100.0)
        self.proc.set(p2="explorer.exe")
        self.look(run, 101.0)
        self.assertEqual(run["exe_life"], 1)
        self.proc.set(p3="game.exe")
        self.look(run, 102.0)
        self.assertNotIn("exe_life", run)

    def test_a_long_name_is_matched_on_its_first_15_characters_and_any_case(self):
        run = {"exe": "A Very Long Game Name.EXE"}
        self.proc.set(p1="a very long gam")
        self.look(run, 100.0)
        self.proc.set(p2="explorer.exe")
        self.look(run, 101.0)
        self.assertEqual(run["exe_life"], 1)

    def test_no_exe_or_a_missing_proc_is_unknown(self):
        run = {"exe": None}
        self.look(run, 100.0)
        self.assertNotIn("exe_life", run)
        run = {"exe": "x.exe"}
        C["exe_watch"](run, 100.0, proc=self.tmp.name + "/none")
        self.assertNotIn("exe_life", run)

    def test_nothing_is_set_after_the_start_window(self):
        run = {"exe": "game.exe"}
        self.proc.set(p1="game.exe")
        self.look(run, 100.0)
        self.proc.set(p2="explorer.exe")
        self.look(run, 100.0 + C["START_FAIL_SECONDS"] + 10)
        self.assertNotIn("exe_life", run)


class HelperJudgeTest(Base):
    def test_the_helper_counts_the_mafia_shape_and_arms_the_diagnostics(self):
        self.seed()
        run = C["GameRunTracker"]().feed(run_text(start=0, length=62))[0]
        run["exe_life"] = 2
        with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
            self.helper.judge_run(run)
        self.assertEqual(self.read_state()["start_runs"][MAD_MAX][TOOL]["fails"], 1)
        self.assertIn("its exe was gone after 2 s; Steam kept the run 62 s", self.said.getvalue())

    def test_the_helper_leaves_a_long_run_without_exe_life_uncounted(self):
        self.seed()
        self.end(start=0, length=62)
        self.assertEqual(self.read_state().get("start_runs", {}), {})
