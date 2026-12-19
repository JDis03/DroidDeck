"""Nexus: droiddeck-proton-run --tool NAME runs the launch on that Proton when it is installed (WoW Forever+ on
DroidDeck-Proton 11-12.1, ForeverPlusBundle.PROTON), and otherwise keeps its own choice."""
from pathlib import Path
import runpy
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"

AVAILABLE = {
    "DroidDeck-Proton-11-11.10": ("/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton 11-11.10", "proton"),
    "DroidDeck-Proton-11-12.1": ("/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton 11-12.1", "proton"),
}


class ProtonRunToolTest(unittest.TestCase):
    def setUp(self):
        self.named = runpy.run_path(str(BIN / "droiddeck-proton-run"))["named_tool"]

    def test_the_steam_name_or_the_folder_names_the_tool(self):
        self.assertEqual(self.named("DroidDeck-Proton-11-12.1", AVAILABLE), "DroidDeck-Proton-11-12.1")
        self.assertEqual(self.named("DroidDeck-Proton 11-12.1", AVAILABLE), "DroidDeck-Proton-11-12.1")
        self.assertEqual(self.named("droiddeck-proton_11-11.10", AVAILABLE), "DroidDeck-Proton-11-11.10")

    def test_a_tool_that_is_not_installed_or_none_asked_leaves_the_choice(self):
        self.assertIsNone(self.named("DroidDeck-Proton-11-12.1", {"DroidDeck-Proton-11-11.10": AVAILABLE["DroidDeck-Proton-11-11.10"]}))
        self.assertIsNone(self.named(None, AVAILABLE))
        self.assertIsNone(self.named("DroidDeck-Proton-11-12", AVAILABLE))


if __name__ == "__main__":
    unittest.main()
