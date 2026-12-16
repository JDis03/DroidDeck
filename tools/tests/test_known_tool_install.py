"""KNOWN-TOOL-INSTALL: a title the known-games table starts on a DroidDeck-Proton build (Resident Evil 5 -> DroidDeck-Proton 11-11.10)
while no DroidDeck-Proton is installed at all. Before: steam-compatibility printed one session.log line ('MaliBridge starts it on
DroidDeck-Proton 11-11.10, which is not installed') and nothing asked the app for the tool; the game closed at every start (a player
log, Mali-G720 on mobile data: five starts, the end screen's hint each time, the tool never requested). Now the live helper asks the
app for it (compat-notice kind "install", reason "known") once per session, before the new-title ask, and a known title that closes
at start without a frame asks at once (reason "failed"), not after the guard's two failures."""
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_fallback import LIVE, NoToolBase  # noqa: E402
from test_steam_compat_respect import EXT, EXT_DIR, TOOL, VALVE_PREFIX  # noqa: E402

RE5 = "21690"


class KnownToolAskTest(NoToolBase):
    def setUp(self):
        super().setUp()
        (self.steam / ("steamapps/appmanifest_%s.acf" % RE5)).write_text('"AppState" { "appid" "%s" "name" "Resident Evil 5" }' % RE5)
        self.prefix(RE5, VALVE_PREFIX)
        (self.state / "known-games.json").write_text(json.dumps({"version": 1, "games": {RE5: {"valve": False, "dir": EXT_DIR}}}))
        self.write_config({"0": TOOL, RE5: TOOL})
        self.write_state(default=TOOL, tools=self.catalog, own_proton=True, auto={RE5: TOOL})

    def test_a_known_title_whose_droiddeck_proton_is_missing_asks_the_app_once_per_session(self):
        self.live({"0": TOOL, RE5: TOOL}, known=self.without)
        note = self.take_notice()
        self.assertIsNotNone(note, self.said.getvalue())
        self.assertEqual((note["kind"], note["app"], note["title"], note["reason"]), ("install", RE5, "Resident Evil 5", "known"))
        self.assertIn("Resident Evil 5 (21690) starts on DroidDeck-Proton 11-11.11, which is not installed; the app is asked to get it",
                      self.said.getvalue())
        self.live({"0": TOOL, RE5: TOOL}, known=self.without)
        self.assertIsNone(self.notice())  # once per session
        self.helper = LIVE["Helper"](str(self.steam), 1)  # the next session asks again
        self.live({"0": TOOL, RE5: TOOL}, known=self.without)
        self.assertEqual(self.take_notice()["reason"], "known")

    def test_one_start_without_a_frame_of_a_known_title_asks_at_once(self):
        self.helper.install_asked.add("known:" + RE5)  # the session-start ask was made (or not read yet)
        self.end(app=RE5, start=0)
        note = self.take_notice()
        self.assertIsNotNone(note, self.said.getvalue())
        self.assertEqual((note["kind"], note["app"], note["reason"]), ("install", RE5, "failed"))

    def test_nothing_is_asked_when_the_tool_is_installed_or_the_row_names_a_valve_tool(self):
        self.install_tool()
        self.live({"0": TOOL, RE5: TOOL})
        self.assertIsNone(self.notice())
        import shutil
        shutil.rmtree(self.steam / "compatibilitytools.d" / EXT_DIR)
        self.catalog = __import__("test_steam_compat_respect").C["tool_catalog"](str(self.steam))
        (self.state / "known-games.json").write_text(json.dumps({"version": 1, "games": {RE5: {"valve": True, "dir": "Proton - Experimental"}}}))
        self.helper = LIVE["Helper"](str(self.steam), 1)
        self.live({"0": TOOL, RE5: TOOL}, known=self.without)
        self.assertIsNone(self.notice())


if __name__ == "__main__":
    unittest.main()
