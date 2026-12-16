"""KNOWN-GAME-PICK: a title in the known-games table (Resident Evil 5 -> DroidDeck-Proton 11-11.10) that the player put on another
tool herself (GE-Proton11-12, kept by the respect rule) and that closed at start without a frame on it. Before this, the only trace
was a session.log line (known_game_notes) and the start-failure guard decided only on Proton Experimental, so nothing reached her
screen. Now one failed start on her own pick, with the table's tool installed, writes compat-notice kind "known_pick" naming the
game, her tool and the working tool; the app shows a notification with [Use <tool>] and [Keep mine]. Nothing changes without a tap:
[Use] writes known-pick-use.json, applied at the next planning the way a guard move is (state "fallbacks"); [Keep mine] writes
known-pick-kept.json and that game and tool are never offered again."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import sys
import types
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_fallback import Base, finished, run_text  # noqa: E402
from test_steam_compat_respect import BIN, C, GE_PREFIX, MAD_MAX, TOOL, VALVE_PREFIX, FakePage  # noqa: E402

RE5 = "21690"
GE = "GE-Proton11-12"
DD = "DroidDeck-Proton-11-11.10"
DD_DIR = "DroidDeck-Proton 11-11.10"
TABLE = {"version": 1, "games": {RE5: {"valve": False, "dir": DD_DIR}}}


class KnownPickBase(Base):
    def setUp(self):
        super().setUp()
        self.install(GE, GE)
        self.install(DD, DD_DIR)
        self.catalog = C["tool_catalog"](str(self.steam))
        self.names = [t["name"] for t in self.catalog]
        self.assertIn(GE, self.names)
        self.assertIn(DD, self.names)
        (self.steam / ("steamapps/appmanifest_%s.acf" % RE5)).write_text('"AppState" { "appid" "%s" "name" "Resident Evil 5" }' % RE5)
        self.prefix(RE5, VALVE_PREFIX)
        (self.state / "known-games.json").write_text(json.dumps(TABLE))

    def install(self, name, folder):
        tool = self.steam / "compatibilitytools.d" / folder
        tool.mkdir(parents=True, exist_ok=True)
        (tool / "toolmanifest.vdf").write_text('"manifest" { "commandline" "/proton %verb%" }')
        (tool / "compatibilitytool.vdf").write_text(C["EXTRA_COMPAT_TOOL_VDF"] % (name, folder))
        (tool / C["EXTRA_WRAPPER"]).write_text("#!/bin/sh\n")
        (tool / "proton").write_text('#!/usr/bin/env python3\nCURRENT_PREFIX_VERSION = "%s"\n' % VALVE_PREFIX)

    def seed_pick(self, tool=GE, app=RE5, **extra):
        state = dict(default=TOOL, tools=self.catalog, own_proton=True, own_builds=[DD], auto={},
                     chosen={app: {"name": tool, "at": C["now_ms"]() - 60000}})
        state.update(extra)
        self.write_state(**state)
        self.write_config({"0": TOOL, app: tool})

    def close_at_start(self, pid=1000, start=0, app=RE5, tool=GE, frames=False):
        run = finished(run_text(app=app, pid=pid, start=start, tool=tool, exe="Launcher.exe"))[0]
        if frames:
            self.write_frames(pid, "re5dx9.exe", 300)
        with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
            self.helper.judge_run(run)
        return run


class OfferTest(KnownPickBase):
    def test_one_start_without_a_frame_on_her_own_pick_offers_the_working_tool(self):
        self.seed_pick()
        self.close_at_start()
        note = self.notice()
        self.assertIsNotNone(note)
        self.assertEqual(note["kind"], "known_pick")
        self.assertEqual(note["app"], RE5)
        self.assertEqual(note["title"], "Resident Evil 5")
        self.assertEqual(note["from"], GE)
        self.assertEqual(note["to"], DD)
        self.assertEqual(note["dir"], DD_DIR)
        self.assertIs(note["valve"], False)
        # nothing changes without her tap
        state = self.read_state()
        self.assertNotIn("fallbacks", state)
        self.assertEqual(state["chosen"][RE5]["name"], GE)
        self.assertEqual(self.mapping()[RE5], GE)
        self.assertIn("offered %s" % DD, self.said.getvalue())

    def test_her_pick_that_showed_frames_is_never_offered(self):
        self.seed_pick()
        self.close_at_start(frames=True)
        self.assertIsNone(self.notice())

    def test_after_keep_mine_that_game_and_tool_is_not_offered_again(self):
        self.seed_pick()
        (self.state / "known-pick-kept.json").write_text(json.dumps({"version": 1, "kept": {RE5: [GE]}}))
        self.close_at_start()
        self.close_at_start(pid=1100, start=20)
        self.assertIsNone(self.notice())

    def test_keep_mine_for_one_tool_still_offers_for_another_tool_that_fails(self):
        self.install("GE-Proton11-13", "GE-Proton11-13")
        self.catalog = C["tool_catalog"](str(self.steam))
        self.seed_pick(tool="GE-Proton11-13")
        (self.state / "known-pick-kept.json").write_text(json.dumps({"version": 1, "kept": {RE5: [GE]}}))
        self.close_at_start(tool="GE-Proton11-13")
        self.assertEqual(self.notice()["kind"], "known_pick")
        self.assertEqual(self.notice()["from"], "GE-Proton11-13")

    def test_a_game_not_in_the_table_gets_no_offer(self):
        self.seed_pick(app=MAD_MAX)
        self.close_at_start(app=MAD_MAX)
        self.close_at_start(app=MAD_MAX, pid=1100, start=20)
        self.assertIsNone(self.notice())

    def test_no_offer_while_the_working_tool_is_not_installed(self):
        tool = self.steam / "compatibilitytools.d" / DD_DIR
        for f in tool.iterdir():
            f.unlink()
        tool.rmdir()
        self.catalog = C["tool_catalog"](str(self.steam))
        self.seed_pick()
        self.close_at_start()
        self.assertIsNone(self.notice())

    def test_a_game_that_follows_the_default_is_not_offered(self):
        # not her pick: the known-games table moves it on its own (plan_mapping), nobody needs to be asked
        self.write_state(default=TOOL, tools=self.catalog, own_proton=True, own_builds=[DD], auto={RE5: TOOL})
        self.write_config({"0": TOOL, RE5: TOOL})
        self.close_at_start(tool=TOOL)
        self.assertNotEqual((self.notice() or {}).get("kind"), "known_pick")


    # Ledger 403 (11-17, DARK SOULS II on a G925 tablet, test71-PRE): a title that follows the default, its known-games tool
    # installed, but its prefix made by the other Proton family: plan_mapping's prefix guard keeps it where it is ('kept
    # DroidDeck-Proton-11-11.10 (it would move to droiddeck-proton-arm64: the known-games table suggests it)') and the game runs on,
    # showing frames but only black. One start then offers the table's tool (held: true), once; nothing moves without a tap.
    def test_a_follower_the_prefix_guard_kept_off_its_known_tool_is_offered_after_a_start(self):
        self.prefix(RE5, GE_PREFIX)
        self.write_state(default=TOOL, tools=self.catalog, own_proton=True, own_builds=[DD], auto={RE5: TOOL})
        self.write_config({"0": TOOL, RE5: TOOL})
        self.close_at_start(tool=TOOL, frames=True)
        note = self.notice()
        self.assertIsNotNone(note)
        self.assertEqual(note["kind"], "known_pick")
        self.assertEqual((note["from"], note["to"]), (TOOL, DD))
        self.assertIs(note.get("held"), True)
        self.assertIn("prefix", self.said.getvalue())
        # a title its prefix does not hold back (the same family) is moved by plan_mapping, not offered
        self.prefix(RE5, VALVE_PREFIX)
        (self.launch / "compat-notice").unlink(missing_ok=True)
        self.close_at_start(pid=1001, tool=TOOL, frames=True)
        self.assertNotEqual((self.notice() or {}).get("kind"), "known_pick")

class UseTest(KnownPickBase):
    def use(self):
        (self.state / "known-pick-use.json").write_text(json.dumps({"version": 1, "app": RE5, "dir": DD_DIR, "valve": False}))

    def test_use_at_the_session_start_moves_the_game_and_says_it_was_her_choice(self):
        self.seed_pick()
        self.use()
        _, out = self.session_start(apps=(MAD_MAX, RE5))
        self.assertEqual(self.mapping()[RE5], DD)
        self.assertIn("the player chose %s for Resident Evil 5 from the notice" % DD, out)
        self.assertFalse((self.state / "known-pick-use.json").exists())
        # applied once: the next start keeps it and says nothing more about the notice
        _, out = self.session_start(apps=(MAD_MAX, RE5))
        self.assertEqual(self.mapping()[RE5], DD)
        self.assertNotIn("from the notice", out)

    def test_use_while_steam_runs_moves_the_game_for_its_next_launch(self):
        self.seed_pick()
        self.use()
        page = self.live({"0": TOOL, RE5: GE})
        self.assertIn((RE5, DD), page.sets)
        self.assertIn("the player chose %s for Resident Evil 5 from the notice" % DD, self.said.getvalue())
        self.assertFalse((self.state / "known-pick-use.json").exists())

    def test_use_for_a_pick_made_in_the_app_changes_the_apps_pick(self):
        self.write_state(default=TOOL, tools=self.catalog, own_proton=True, own_builds=[DD], auto={})
        self.write_config({"0": TOOL, RE5: GE})
        (self.state / "games.json").write_text(json.dumps({"version": 1, "games": {RE5: {"valve": False, "dir": GE}}}))
        self.use()
        _, out = self.session_start(apps=(MAD_MAX, RE5))
        self.assertEqual(self.mapping()[RE5], DD)
        games = json.loads((self.state / "games.json").read_text())["games"]
        self.assertEqual(games[RE5], {"valve": False, "dir": DD_DIR})
        self.assertIn("from the notice", out)

    def test_a_use_for_a_tool_that_is_gone_changes_nothing(self):
        self.seed_pick()
        (self.state / "known-pick-use.json").write_text(json.dumps({"version": 1, "app": RE5, "dir": "DroidDeck-Proton 9", "valve": False}))
        _, out = self.session_start(apps=(MAD_MAX, RE5))
        self.assertEqual(self.mapping()[RE5], GE)
        self.assertFalse((self.state / "known-pick-use.json").exists())


class ProtonRunTest(KnownPickBase):
    """The same offer through droiddeck-proton-run's judge (a launch without the Steam client), on any tool."""

    def judge(self, evidence="nothing"):
        pr = runpy.run_path(str(BIN / "droiddeck-proton-run"))
        c = dict(C)
        c.update(launch_evidence=lambda *a, **k: evidence, launch_log_lines=lambda *a, **k: [],
                 steam_link_in_log=lambda lines: False, steam_api_fail_in_log=lambda lines: None)
        pr["judge"].__globals__["_compat"] = c
        out = []
        with mock.patch.dict(pr["judge"].__globals__, say=out.append):
            pr["judge"](types.SimpleNamespace(appid=RE5), GE, str(self.steam), 0.0, 1000.0, 1003.0, code=1, env={},
                        exe="/root/re5/Launcher.exe")
        return out

    def test_a_start_without_the_client_on_her_pick_offers_the_working_tool(self):
        self.seed_pick()
        self.judge()
        self.assertEqual(self.read_state()["start_runs"][RE5][GE]["fails"], 1)
        self.assertEqual(self.notice()["kind"], "known_pick")
        self.assertEqual(self.notice()["to"], DD)

    def test_frames_without_the_client_offer_nothing(self):
        self.seed_pick()
        self.judge(evidence="presented")
        self.assertIsNone(self.notice())


if __name__ == "__main__":
    unittest.main()
