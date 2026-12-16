"""droiddeck-game-env's 'MaliBridge settings for <game>: ...' line: built from what the
start really has (Proton folder in argv, Steam LaunchOptions in localconfig.vdf, the per-game DXVK rows of desired.tsv,
PROTON_USE_WINED3D in the environment), next to what the MaliBridge tab's Apply set (malibridge-settings.json)."""
import json
import tempfile
import unittest
from pathlib import Path
import runpy

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
line_of = MODULE["malibridge_settings_line"]

VDF = '''"UserLocalConfigStore"
{
	"Software" { "Valve" { "Steam" { "apps" { "1145360" { "LaunchOptions"		"%s" } } } } }
}
'''


class SettingsLineTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.home = Path(self.tmp.name)
        self.tool = self.home / ".local/share/Steam/compatibilitytools.d/DroidDeck-Proton-11-11.10"
        self.tool.mkdir(parents=True)
        (self.tool / "version").write_text("1731300000 proton-11-11.10\n")
        self.command = [str(self.tool / "proton"), "waitforexitandrun", "/games/Hades/Hades.exe"]

    def tearDown(self):
        self.tmp.cleanup()

    def record(self, **fields):
        entry = {"name": "Hades", "from": "Galaxy Tab S10+", "date": "2026-11-10"}
        entry.update(fields)
        path = self.home / ".local/share/droiddeck-compat/malibridge-settings.json"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps({"version": 1, "games": {"1145360": entry}}))

    def launch_options(self, text):
        path = self.home / ".local/share/Steam/userdata/123/config/localconfig.vdf"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(VDF % text.replace('"', '\\"'))

    def dxvk_rows(self, key, scope="1145360", tool="DroidDeck-Proton-11-11.10", build="proton-11-11.10"):
        path = self.home / ".local/share/droiddeck-components/desired.tsv"
        path.parent.mkdir(parents=True, exist_ok=True)
        src = "/root/.local/share/droiddeck-components/store/%s/files/x64/d3d11.dll" % key
        with path.open("a") as f:
            f.write("\t".join([scope, tool, build, "dxvk", "files/lib/wine/dxvk/x86_64-windows/d3d11.dll", "ab", src]) + "\n")

    def line(self, env=None):
        return line_of("1145360", self.command, env or {}, home=self.home)

    def test_every_field_the_start_has(self):
        self.record(proton="DroidDeck-Proton-11-11.10", launch="PROTON_LOG=1 %command%", mode="performance", dxvk="1.10.3")
        self.launch_options("PROTON_LOG=1 %command%")
        self.dxvk_rows("dxvk-1.10.3-linux")
        self.assertEqual(
            "MaliBridge settings for Hades (from a result on Galaxy Tab S10+, 2026-11-10): Proton DroidDeck-Proton-11-11.10, "
            "launch options PROTON_LOG=1 %command%, mode performance (per-game bridge preset), DXVK 1.10.3",
            self.line())

    def test_a_field_the_start_does_not_have_is_said(self):
        self.record(proton="DroidDeck-Proton-11-11.10", launch="PROTON_LOG=1 %command%", dxvk="1.10.3")
        self.launch_options("-dx11")
        self.dxvk_rows("dxvk-2.6.2-linux")
        self.command[0] = str(self.home / "Proton - Experimental/proton")
        line = self.line()
        self.assertIn("Proton Proton - Experimental (not the result's DroidDeck-Proton-11-11.10)", line)
        self.assertIn("launch options -dx11 (not the result's PROTON_LOG=1 %command%)", line)
        self.assertIn("DXVK Proton's own (not the result's 1.10.3)", line)

    def test_dxvk_row_for_another_proton_build_is_not_this_start(self):
        self.record(dxvk="1.10.3")
        self.dxvk_rows("dxvk-1.10.3-linux", build="proton-11-11.9")
        self.assertIn("DXVK Proton's own (not the result's 1.10.3)", self.line())

    def test_a_dxvk_for_all_games_is_named_as_such(self):
        self.record(dxvk="1.10.3")
        self.dxvk_rows("dxvk-1.10.3-linux", scope="*")
        self.assertIn("DXVK 1.10.3 (for all games)", self.line())

    def test_without_steam_launch_options_are_not_used(self):
        self.record(launch="PROTON_LOG=1 %command%")
        self.launch_options("PROTON_LOG=1 %command%")
        self.assertIn("launch options not used (started without Steam)", self.line({"DD_NO_STEAM_CLIENT": "1"}))

    def test_wined3d(self):
        self.record(wined3d=True)
        self.assertIn("WineD3D on", self.line({"PROTON_USE_WINED3D": "1"}))
        self.assertIn("WineD3D off (not the result's WineD3D)", self.line({}))

    def test_no_record_no_line(self):
        self.assertIsNone(self.line())
        self.record()
        self.assertIsNone(line_of("220", self.command, {}, home=self.home))

    def test_a_broken_record_never_stops_the_launch(self):
        path = self.home / ".local/share/droiddeck-compat/malibridge-settings.json"
        path.parent.mkdir(parents=True)
        path.write_text("{broken")
        self.assertIsNone(self.line())
        path.write_text(json.dumps({"version": 1, "games": {"1145360": "x"}}))
        self.assertIsNone(self.line())

    def test_main_prints_the_line(self):
        source = (BIN / "droiddeck-game-env").read_text()
        self.assertIn("malibridge_settings_line(app_id, command, env)", source)


if __name__ == "__main__":
    unittest.main()
