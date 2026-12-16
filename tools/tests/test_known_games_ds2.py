"""Ledger 403 (11-17, a Mali-G925 tablet, test70 bridge): DARK SOULS II: Scholar of the First Sin (335300) shows
only black on DroidDeck-Proton 11-11.10 (four starts, 60 fps, one 2D screen drawn black that never moves on), and the same black
with Proton Experimental's own DXVK dropped beside the game; on Proton Experimental (ARM64) it draws its title screen at 60 fps.
The known-games table puts it on Proton Experimental in bridge sessions."""
import json
import unittest
from pathlib import Path

ASSET = Path(__file__).resolve().parents[2] / "app/src/main/assets/known-games.json"


class KnownGamesDs2Test(unittest.TestCase):
    def test_dark_souls_2_runs_on_proton_experimental_in_bridge_sessions(self):
        table = json.loads(ASSET.read_text())
        entries = table["games"].get("335300")
        self.assertTrue(entries, "no known-games row for DARK SOULS II: Scholar of the First Sin (335300)")
        self.assertEqual(entries[-1].get("tool"), "proton-experimental-arm64")
        self.assertEqual(entries[-1].get("when"), {"bridge": True})
        self.assertIn("Proton Experimental", entries[-1].get("source", ""))


if __name__ == "__main__":
    unittest.main()
