"""The known-games table can name a DroidDeck-Proton build (valve false) for one title: Resident Evil 5 (21690) reaches gameplay only on
DroidDeck-Proton 11-11.10 (MaliBridge's FEX and movie fixes act there; other Protons close it ~1.3 s after start, FIXES ledger 362/378).
A title that follows the default moves to it; a pick in Steam's menu or the app stays (plan_mapping, unchanged), and in both cases where the
table's tool is not used the guest says so in one line instead of leaving it silent."""
import json
from pathlib import Path
import runpy
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
COMPAT = runpy.run_path(str(BIN / "steam-compatibility"))
DD = {"name": "DroidDeck-Proton-11-11.10", "display": "DroidDeck-Proton 11-11.10", "dir": "DroidDeck-Proton 11-11.10", "valve": False}
CATALOG = [
    {"name": COMPAT["TOOL"], "display": "Proton Experimental ARM64", "dir": "Proton Experimental (ARM64)", "valve": True},
    DD,
]
NAMES = [t["name"] for t in CATALOG]
TABLE = {"version": 1, "games": {"21690": {"valve": False, "dir": "DroidDeck-Proton 11-11.10"}}}


def manifest(root, app, name):
    apps = Path(root, "steamapps")
    apps.mkdir(parents=True, exist_ok=True)
    Path(apps, "appmanifest_%s.acf" % app).write_text('"AppState" { "appid" "%s" "name" "%s" }' % (app, name))


class KnownToolTest(unittest.TestCase):
    def test_an_own_build_in_the_table_resolves_and_takes_a_follower(self):
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "known-games.json").write_text(json.dumps(TABLE))
            suggested = COMPAT["suggested_games"](CATALOG, NAMES, directory=tmp)
            self.assertEqual(suggested, {"21690": "DroidDeck-Proton-11-11.10"})
            changes, auto = COMPAT["plan_mapping"]({"0": COMPAT["TOOL"], "21690": COMPAT["TOOL"]}, ["21690"], NAMES, COMPAT["TOOL"],
                                                    {"21690": COMPAT["TOOL"]}, suggested=suggested)
            self.assertEqual(changes, {"21690": "DroidDeck-Proton-11-11.10"})

    def test_not_installed_says_so(self):
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "known-games.json").write_text(json.dumps(TABLE))
            manifest(tmp, "21690", "Resident Evil 5")
            catalog = CATALOG[:1]
            lines = COMPAT["known_game_notes"](tmp, catalog, [t["name"] for t in catalog], {"0": COMPAT["TOOL"]}, ["21690"],
                                               COMPAT["TOOL"], {}, {}, directory=tmp)
            self.assertEqual(len(lines), 1)
            self.assertIn("Resident Evil 5 (21690)", lines[0])
            self.assertIn("DroidDeck-Proton 11-11.10, which is not installed", lines[0])
            self.assertIn("Proton list", lines[0])

    def test_the_players_own_pick_is_kept_and_said(self):
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "known-games.json").write_text(json.dumps(TABLE))
            manifest(tmp, "21690", "Resident Evil 5")
            current = {"0": COMPAT["TOOL"], "21690": COMPAT["TOOL"]}
            lines = COMPAT["known_game_notes"](tmp, CATALOG, NAMES, current, ["21690"], COMPAT["TOOL"], {}, {}, directory=tmp)
            self.assertEqual(len(lines), 1)
            self.assertIn("your own pick", lines[0])
            self.assertIn("Properties > Compatibility", lines[0])
            # A follower (MaliBridge's own earlier choice) is moved by plan_mapping, so no line for it.
            self.assertEqual(COMPAT["known_game_notes"](tmp, CATALOG, NAMES, current, ["21690"], COMPAT["TOOL"],
                                                        {"21690": COMPAT["TOOL"]}, {}, directory=tmp), [])
            # On the table's tool already: nothing to say.
            self.assertEqual(COMPAT["known_game_notes"](tmp, CATALOG, NAMES, {"21690": DD["name"]}, ["21690"], COMPAT["TOOL"], {}, {},
                                                        directory=tmp), [])
            # The app's per-game pick: the app's own choice, said elsewhere; no line here.
            self.assertEqual(COMPAT["known_game_notes"](tmp, CATALOG, NAMES, current, ["21690"], COMPAT["TOOL"], {},
                                                        {"21690": COMPAT["TOOL"]}, directory=tmp), [])


if __name__ == "__main__":
    unittest.main()
