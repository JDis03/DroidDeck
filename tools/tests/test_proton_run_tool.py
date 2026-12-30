"""Nexus: droiddeck-proton-run --tool NAME runs the launch on that Proton when it is installed (WoW Forever+ on
DroidDeck-Proton 11-19.12, ForeverPlusBundle.PROTON), and otherwise keeps its own choice. A launch with no Steam game behind it
(Battle.net) runs on the Proton picked in the app."""
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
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


BATTLENET = "2596113170"
LATER = 9 * 10 ** 15  # request.json's seq is the time of the pick


class AppPickTest(unittest.TestCase):
    """Battle.net's launch on a throwaway home laid out as the app leaves it: config.vdf is there before the first Proton, and
    steam-compatibility runs after each Proton install and at no other time."""

    def setUp(self):
        self.home = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.home, True)
        self.steam = self.home / ".local/share/Steam"
        self.compat = self.home / ".local/share/droiddeck-compat"
        self.compat.mkdir(parents=True)
        (self.steam / "config").mkdir(parents=True)
        (self.steam / "config/config.vdf").write_text(
            '"InstallConfigStore"\n{\n\t"Software"\n\t{\n\t\t"Valve"\n\t\t{\n\t\t\t"Steam"\n\t\t\t{\n\t\t\t}\n\t\t}\n\t}\n}\n')
        self.client = self.home / "Battle.net Launcher.exe"
        self.client.write_bytes(b"MZ")

    def env(self):
        return {"PATH": os.environ["PATH"], "HOME": str(self.home), "DD_PROTON_VALIDATED_FILE": str(self.home / "none")}

    def install(self, version):
        tool = self.steam / ("compatibilitytools.d/DroidDeck-Proton " + version)
        tool.mkdir(parents=True)
        (tool / "compatibilitytool.vdf").write_text(
            '"compatibilitytools" { "compat_tools" { "DroidDeck-Proton-%s" { "install_path" "." "display_name" "DroidDeck-Proton %s" '
            '"from_oslist" "windows" "to_oslist" "linux" } } }' % (version, version))
        (tool / "toolmanifest.vdf").write_text('"manifest" { "version" "2" "commandline" "/proton %verb%" }')
        writes = "11.0-100" if version in ("11-12.1", "11-19.12") else "GE-Proton11-11"
        (tool / "proton").write_text('#!/bin/sh\nCURRENT_PREFIX_VERSION="%s"\nexit 0\n' % writes)
        (tool / "proton").chmod(0o755)
        subprocess.run([sys.executable, str(BIN / "steam-compatibility"), str(self.steam)], env=self.env(), check=True, capture_output=True)

    def pick(self, version, seq=LATER):
        (self.compat / "request.json").write_text(json.dumps({"seq": seq, "valve": False, "dir": "DroidDeck-Proton " + version}))

    def pick_for_battlenet(self, version):
        value = version and {"valve": False, "dir": "DroidDeck-Proton " + version}
        (self.compat / "games.json").write_text(json.dumps({"version": 1, "games": {BATTLENET: value}}))

    def prefix_made_by(self, version, prefix=BATTLENET):
        folder = self.steam / "steamapps/compatdata" / prefix
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "version").write_text(version + "\n")

    def launch(self, *options, prefix=BATTLENET):
        done = subprocess.run([sys.executable, str(BIN / "droiddeck-proton-run"), "--prefix", prefix, *options, str(self.client)],
                              env=self.env(), capture_output=True, text=True)
        found = re.search(r" with DroidDeck-Proton-(\S+) \((.*)\), fixed prefix ", done.stderr)
        self.assertIsNotNone(found, done.stderr)
        return found.groups()

    def test_a_fresh_install_runs_battlenet_on_the_default_and_a_second_proton_does_not_move_it(self):
        self.install("11-12.1")
        self.assertEqual(self.launch()[0], "11-12.1")
        self.install("11-11.10")
        self.assertEqual(self.launch()[0], "11-12.1")

    def test_a_phone_that_started_on_11_11_10_stays_there_with_the_launchers_proton_next_to_it(self):
        self.install("11-11.10")
        self.assertEqual(self.launch()[0], "11-11.10")
        self.install("11-12.1")
        self.assertEqual(self.launch()[0], "11-11.10")
        self.assertEqual(self.launch("--tool", "DroidDeck-Proton-11-12.1", prefix="2596113180")[0], "11-12.1")

    def test_the_general_pick_counts_at_the_next_start(self):
        self.install("11-11.10")
        self.install("11-12.1")
        self.pick("11-12.1")
        self.assertEqual(self.launch(), ("11-12.1", "your general pick in the app"))
        self.install("11-11.11")  # steam-compatibility records it
        self.assertEqual(self.launch()[0], "11-12.1")

    def test_battlenets_own_pick_wins_over_the_general_one_until_it_is_taken_back(self):
        self.install("11-11.10")
        self.install("11-12.1")
        self.pick("11-12.1")
        self.pick_for_battlenet("11-11.10")
        self.assertEqual(self.launch(), ("11-11.10", "your pick for it in the app"))
        self.install("11-11.11")  # steam-compatibility writes it into config.vdf
        self.assertEqual(self.launch()[0], "11-11.10")
        self.pick_for_battlenet(None)
        self.assertEqual(self.launch()[0], "11-12.1")
        (self.compat / "games.json").unlink()
        self.assertEqual(self.launch()[0], "11-12.1")

    def test_a_pick_that_is_not_installed_leaves_the_default_and_the_log_says_so(self):
        self.install("11-11.10")
        self.pick_for_battlenet("11-9.1")
        tool, why = self.launch()
        self.assertEqual(tool, "11-11.10")
        self.assertIn("DroidDeck-Proton 11-9.1, is not installed here and was not used", why)

    def note(self):
        try:
            return json.loads((self.compat / "replaced.json").read_text())["games"][BATTLENET]["proton"]
        except FileNotFoundError:
            return None

    def test_a_pick_moves_an_existing_battlenet_on_to_11_12_1(self):
        self.install("11-11.10")
        self.install("11-12.1")
        self.prefix_made_by("GE-Proton11-11")
        self.assertEqual(self.launch()[0], "11-11.10")
        self.pick_for_battlenet("11-12.1")
        self.assertEqual(self.launch(), ("11-12.1", "your pick for it in the app"))
        self.assertIsNone(self.note())

    def test_a_converted_prefix_goes_back_only_on_battlenets_own_pick_and_the_player_is_warned(self):
        self.install("11-11.10")
        self.install("11-12.1")
        self.prefix_made_by("11.0-100")
        self.pick("11-11.10")
        for unasked in ("the general pick", "the default"):
            with self.subTest(unasked):
                tool, why = self.launch()
                self.assertEqual(tool, "11-12.1")
                self.assertIn("DroidDeck-Proton-11-11.10, ", why)
                (self.compat / "request.json").unlink(missing_ok=True)
        note = self.note()
        self.assertEqual((note["title"], note["pick"], note["to"], note["reason"]),
                         ("Battle.net", "DroidDeck-Proton-11-11.10", "DroidDeck-Proton-11-12.1", "prefix"))
        self.pick_for_battlenet("11-11.10")
        tool, why = self.launch()
        self.assertEqual(tool, "11-11.10")
        self.assertTrue(why.startswith("your pick for it in the app; "), why)
        self.assertEqual((self.note()["to"], self.note()["reason"]), ("DroidDeck-Proton-11-11.10", "prefix_back"))
        self.install("11-11.11")  # steam-compatibility writes the pick into config.vdf
        self.assertEqual(self.launch()[0], "11-11.10")
        self.pick_for_battlenet("11-12.1")
        self.assertEqual(self.launch(), ("11-12.1", "your pick for it in the app"))

    def test_a_converted_prefix_runs_on_the_only_proton_there_is_or_the_one_the_launch_names(self):
        self.install("11-11.10")
        self.prefix_made_by("11.0-100")
        self.assertEqual(self.launch()[0], "11-11.10")
        self.install("11-12.1")
        self.assertEqual(self.launch("--tool", "DroidDeck-Proton-11-11.10")[0], "11-11.10")

    def test_battlenet_moves_to_11_19_12_once_it_is_installed_unless_the_player_picked_another(self):
        self.install("11-11.10")
        self.prefix_made_by("GE-Proton11-11")
        self.assertEqual(self.launch()[0], "11-11.10")
        self.install("11-19.12")
        self.assertEqual(self.launch(), ("11-19.12", "Nexus's Proton for it"))
        self.assertIsNone(self.note())
        self.assertEqual(self.launch(prefix="2596113180")[0], "11-11.10")  # another program keeps the default
        self.pick("11-11.10")
        self.assertEqual(self.launch(), ("11-11.10", "your general pick in the app"))
        self.pick_for_battlenet("11-19.12")
        self.assertEqual(self.launch(), ("11-19.12", "your pick for it in the app"))
        self.pick_for_battlenet("11-11.10")
        self.assertEqual(self.launch(), ("11-11.10", "your pick for it in the app"))

    def test_battlenet_stays_on_a_pick_of_11_12_1(self):
        self.install("11-12.1")
        self.pick_for_battlenet("11-12.1")
        self.prefix_made_by("11.0-100")
        self.install("11-19.12")  # steam-compatibility writes the pick into config.vdf
        self.assertEqual(self.launch(), ("11-12.1", "your pick for it in the app"))

    def test_unreadable_pick_files_do_not_stop_the_launch(self):
        self.install("11-11.10")
        for text in ("", "[]", "{", '{"version": 1, "games": {"%s": "x"}}' % BATTLENET, '{"seq": "x"}'):
            with self.subTest(text):
                (self.compat / "games.json").write_text(text)
                (self.compat / "request.json").write_text(text)
                self.assertEqual(self.launch()[0], "11-11.10")


if __name__ == "__main__":
    unittest.main()
