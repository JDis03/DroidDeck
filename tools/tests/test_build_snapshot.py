import importlib.util
import json
from pathlib import Path
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "library/build_snapshot.py"
spec = importlib.util.spec_from_file_location("build_snapshot", SCRIPT)
bs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bs)


def result(rid, note="", app="malibridge", driver=None):
    route = {"app": {"stack": app, "version": "v0.5.5.3"}}
    if driver:
        route["driver"] = {"stack": driver}
    return {"id": rid, "deviceId": "dev-a", "date": "2026-11-10", "evidence": "player", "source": "player_report",
            "rating": "playable", "fps": {"min": 30, "max": 40}, "route": route, "note": note}


def site(games):
    meta = {"devices": [{"id": "dev-a", "name": "Phone A", "gpuModel": "Mali-G615"}],
            "families": [{"id": "mali-g615", "gpuModel": "Mali-G615", "label": "G615"}]}
    return {"version": "abc", "generated": "2026-11-12T00:00:00Z", "meta": json.dumps(meta), "reports": [],
            "games": {g["game"]["id"]: json.dumps(g) for g in games}}


def game(gid, name, results):
    return {"game": {"id": gid, "name": name, "appid": 1}, "results": results}


class BuildSnapshotTest(unittest.TestCase):
    def test_schema_is_set(self):
        snap = bs.build(site([game("hades", "Hades", [result("r1")])]))
        self.assertEqual(1, snap["schema"])

    def test_other_stacks_and_banned_notes_are_left_out(self):
        snap = bs.build(site([game("hades", "Hades", [result("r1", note="ran with PanVK"), result("r2", driver="turnip")])]))
        rows = snap["games"][0]["r"]
        self.assertEqual(1, len(rows))
        self.assertNotIn("n", rows[0])

    def test_full_text_scan_catches_a_banned_word_outside_notes(self):
        snap = bs.build(site([game("winlator-thing", "Winlator Thing", [result("r1")])]))
        self.assertTrue(bs.banned_hits(json.dumps(snap)))

    def test_allowlisted_game_name_passes(self):
        snap = bs.build(site([game("black-mesa", "Black Mesa", [result("r1")])]))
        self.assertEqual([], bs.banned_hits(json.dumps(snap)))

    def test_allowlist_is_exact_not_a_loophole(self):
        # "Black Mesa" allowed; "mesa" elsewhere in the same text is still caught
        snap = bs.build(site([game("black-mesa", "Black Mesa", [result("r1")]), game("mesa-driver", "Mesa Driver Pack", [result("r2")])]))
        self.assertTrue(bs.banned_hits(json.dumps(snap)))


if __name__ == "__main__":
    unittest.main()
