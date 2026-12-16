"""The launch's components line names what each component is for this game and whose choice it is.

A player log (Mali-G610 on a Vulkan 1.1 driver, Team Fortress 2 440): one launch ran DXVK 2.6.2 (needs
Vulkan 1.3), a later one DXVK 1.10.3, and session.log only said 'components: checked 22 file(s) ... re-applied 8 of
22'. Neither which DXVK the game got nor whether it was the game's own pick, the pick for all games or the Proton's
own copy could be read, so why a Vulkan 1.3 DXVK ran on a Vulkan 1.1 phone stayed unknown.
"""
import hashlib
import os
import runpy
import subprocess
import tempfile
import unittest
from pathlib import Path

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
COMPAT = runpy.run_path(str(BIN / "steam-compatibility"))
BUILD = "experimental-11.0-20260924-arm64"
D3D9 = "files/lib/wine/dxvk/aarch64-windows/d3d9.dll"
D3D12 = "files/lib/wine/vkd3d-proton/aarch64-windows/d3d12.dll"

FAKE_PROTON = """#!/usr/bin/python3
import sys
sys.exit(7)
"""


class ComponentsLaunchLineTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.home = Path(self.tmp.name)
        self.steam = self.home / "Steam"
        self.depot = self.steam / "steamapps/common" / COMPAT["SOURCES"][0]
        (self.depot / "files/bin-arm64").mkdir(parents=True)
        (self.depot / "version").write_text("1790245028 %s\n" % BUILD)
        proton = self.depot / "proton"
        proton.write_text(FAKE_PROTON)
        proton.chmod(0o755)
        self.components = self.home / ".local/share/droiddeck-components"
        self.components.mkdir(parents=True)
        tools = self.steam / "compatibilitytools.d"
        COMPAT["build_tool"](str(tools / COMPAT["TOOL"]), str(self.depot))
        self.launcher = tools / COMPAT["TOOL"] / COMPAT["LAUNCHER"]
        self.launcher.write_text(self.launcher.read_text().replace("/usr/local/bin/droiddeck-game-env", str(BIN / "droiddeck-game-env")))
        self.rows = []

    def tearDown(self):
        self.tmp.cleanup()

    def row(self, scope, comp, rel, key):
        src = self.components / "store" / key / rel
        src.parent.mkdir(parents=True, exist_ok=True)
        src.write_text("%s %s" % (key, rel))
        sha = hashlib.sha256(src.read_bytes()).hexdigest()
        self.rows.append("%s\t%s\t%s\t%s\t%s\t%s\t%s\n" % (scope, self.depot.name, BUILD, comp, rel, sha, src))

    def launch(self, app="440"):
        (self.components / "desired.tsv").write_text("".join(self.rows))
        env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(self.home), "STEAM_COMPAT_DATA_PATH": "/compatdata/" + app,
               "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(self.steam)}
        result = subprocess.run([str(self.launcher), "waitforexitandrun", "game.exe"], env=env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 7, result.stderr)
        lines = [l for l in result.stderr.splitlines() if "components for app" in l]
        self.assertEqual(len(lines), 1, result.stderr)
        return lines[0]

    def test_the_games_own_pick_is_named_as_its_own(self):
        self.row("440", "dxvk", D3D9, "dxvk-2.6.2-linux")
        line = self.launch()
        self.assertIn("components for app 440 in %s:" % self.depot.name, line)
        self.assertIn("dxvk dxvk-2.6.2-linux (this game's own pick)", line)

    def test_the_pick_for_all_games_and_the_protons_own_copy(self):
        self.row("*", "dxvk", D3D9, "dxvk-1.10.3-linux")
        self.row("*", "vkd3d", D3D12, "original-Proton_Experimental_ARM64-%s-vkd3d" % BUILD)
        line = self.launch()
        self.assertIn("dxvk dxvk-1.10.3-linux (all games)", line)
        self.assertIn("vkd3d the Proton's own copy (all games)", line)

    def test_a_game_pick_wins_over_the_all_games_row_in_the_line(self):
        self.row("*", "dxvk", D3D9, "dxvk-1.10.3-linux")
        self.row("440", "dxvk", D3D9, "dxvk-2.6.2-linux")
        line = self.launch()
        self.assertIn("dxvk dxvk-2.6.2-linux (this game's own pick)", line)
        self.assertNotIn("1.10.3", line)

    def test_another_games_pick_is_not_named(self):
        self.row("*", "dxvk", D3D9, "dxvk-1.10.3-linux")
        self.row("570", "dxvk", D3D9, "dxvk-2.6.2-linux")
        line = self.launch()
        self.assertIn("dxvk dxvk-1.10.3-linux (all games)", line)
        self.assertNotIn("2.6.2", line)

    def test_a_package_lacking_a_dll_is_named_not_the_stock_copy_that_fills_the_gap(self):
        # A player log (Mali-G720, Darksiders II): the game's own pick DXVK 1.10.3 ran (its dxgi.log 'DXVK: v1.10.3')
        # while the line said 'dxvk the Proton's own copy (this game's own pick)'. DXVK 1.10.3 has no d3d8.dll, so
        # the app's table puts the Proton's saved d3d8.dll first (ComponentsManager appendRows: lacking rows before
        # the package's files), and the line named that first row.
        orig = "original-Proton_Experimental_ARM64-%s-dxvk" % BUILD
        self.row("388410", "dxvk", "files/lib/wine/dxvk/aarch64-windows/d3d8.dll", orig)
        self.row("388410", "dxvk", "files/lib/wine/dxvk/i386-windows/d3d8.dll", orig)
        self.row("388410", "dxvk", D3D9, "dxvk-1.10.3-arm64ec")
        line = self.launch("388410")
        self.assertIn("dxvk dxvk-1.10.3-arm64ec (this game's own pick)", line)
        self.assertNotIn("the Proton's own copy", line)

    def test_malibridges_pinned_vkd3d_is_named_not_the_nightly_rows_before_it(self):
        # A G720 tablet, test89 v3.1 (11-25): RE Village ran MaliBridge's vkd3d (heap clamp) for this launch, but the line said
        # 'vkd3d DD-vkd3d-proton-arm64ec-3.1+95-nightly (this game's own pick)': the app lists the nightly's rows for the
        # game first (its i386 files) and MaliBridge's two aarch64 DLLs after (HeapClampPin rows), and the first row locked the name.
        nightly = "DD-vkd3d-proton-arm64ec-3.1+95-nightly"
        self.row("*", "vkd3d", D3D12, nightly)
        self.row("1196590", "vkd3d", "files/lib/wine/vkd3d-proton/i386-windows/d3d12.dll", nightly)
        self.row("1196590", "vkd3d", D3D12, "MaliBridge-vkd3d-30b0eb9-fp16")
        line = self.launch("1196590")
        self.assertIn("vkd3d MaliBridge-vkd3d-30b0eb9-fp16 (MaliBridge's build for this game)", line)
        self.assertNotIn("this game's own pick", line)

    def test_the_dxvk_guards_note_is_said_and_never_a_file(self):
        # The app's DXVK guard (a player log, Xclipse 530: DXVK 3.1.1 refused the GPU, 128 bytes of push constants):
        # its note row is printed by the launch, is not a component file and is not counted.
        self.row("*", "dxvk", D3D9, "dxvk-2.6.2-linux")
        text = "#DXVK: dxvk-2.6.2-linux for this launch instead of dxvk-3.1-linux (this GPU has 128 bytes of push constants; newer DXVK needs 256); the pick is kept for later"
        self.rows.append("*\t%s\t%s\tnote\t%s\t-\t-\n" % (self.depot.name, BUILD, text))
        (self.components / "desired.tsv").write_text("".join(self.rows))
        env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(self.home), "STEAM_COMPAT_DATA_PATH": "/compatdata/440",
               "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(self.steam)}
        result = subprocess.run([str(self.launcher), "waitforexitandrun", "game.exe"], env=env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertIn("droiddeck-proton: app 440 in %s: DXVK: dxvk-2.6.2-linux for this launch instead of dxvk-3.1-linux" % self.depot.name, result.stderr)
        self.assertIn("checked 1 file(s)", result.stderr)
        self.assertFalse(any(p.name.startswith("#DXVK") for p in self.depot.rglob("*")))

    FEX_EC = "files/lib/wine/aarch64-windows/libarm64ecfex.dll"
    FEX_WOW = "files/lib/wine/aarch64-windows/libwow64fex.dll"

    def fex_line(self, app):
        (self.components / "desired.tsv").write_text("".join(self.rows))
        env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(self.home), "STEAM_COMPAT_DATA_PATH": "/compatdata/" + app,
               "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(self.steam)}
        result = subprocess.run([str(self.launcher), "waitforexitandrun", "game.exe"], env=env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 7, result.stderr)
        lines = [l for l in result.stderr.splitlines() if "droiddeck-proton: FEX for app" in l]
        self.assertEqual(len(lines), 1, result.stderr)
        return lines[0]

    def sha16(self, key, rel):
        return hashlib.sha256(("%s %s" % (key, rel)).encode()).hexdigest()[:16]

    def test_every_launch_names_the_fex_build_its_dlls_and_where_the_choice_came_from(self):
        # 11-29: which FEX ran must be readable from any upload. Overwatch 2: MaliBridge's per-game pin
        # (the app's note row says default or the DD_MB_GAME_FEX value); other games: the Proton's own FEX or the player's pick.
        stock = "original-Proton_Experimental_ARM64-%s-fex" % BUILD
        for rel in (self.FEX_EC, self.FEX_WOW):
            self.row("*", "fex", rel, stock)
        pin = "FEX-2611-76-mbow1cf"
        for rel in (self.FEX_EC, self.FEX_WOW):
            self.row("2357570", "fex", rel, pin)
        self.rows.append("2357570\t%s\t%s\tnote\t#FEX: MaliBridge's FEX build %s for Overwatch 2 (x) [choice: default]\t-\t-\n" % (self.depot.name, BUILD, pin))
        line = self.fex_line("2357570")
        self.assertIn("FEX for app 2357570 in %s: %s (MaliBridge's per-game pin, default)" % (self.depot.name, pin), line)
        self.assertIn("libarm64ecfex.dll sha256 " + self.sha16(pin, self.FEX_EC), line)
        self.assertIn("libwow64fex.dll sha256 " + self.sha16(pin, self.FEX_WOW), line)
        other = self.fex_line("440")
        self.assertIn("the Proton's own copy (all games)", other)
        self.assertIn("libarm64ecfex.dll sha256 " + self.sha16(stock, self.FEX_EC), other)
        self.assertNotIn(pin, other)
        self.rows = [r for r in self.rows if "\tnote\t" not in r]
        self.rows.append("2357570\t%s\t%s\tnote\t#FEX: MaliBridge's FEX build %s for Overwatch 2 (x) [choice: DD_MB_GAME_FEX=mbow1]\t-\t-\n" % (self.depot.name, BUILD, pin))
        self.assertIn("(MaliBridge's per-game pin, DD_MB_GAME_FEX=mbow1)", self.fex_line("2357570"))
        self.rows = [r for r in self.rows if "\tnote\t" not in r]
        self.assertIn("(this game's own pick)", self.fex_line("2357570"))

    def test_the_fex_line_is_there_without_a_component_table_or_a_game_id(self):
        env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(self.home), "STEAM_COMPAT_DATA_PATH": "/compatdata/440",
               "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(self.steam)}
        def run(**extra):
            result = subprocess.run([str(self.launcher), "waitforexitandrun", "game.exe"], env=dict(env, **extra), text=True, capture_output=True)
            self.assertEqual(result.returncode, 7, result.stderr)
            return [l for l in result.stderr.splitlines() if "droiddeck-proton: FEX for app" in l]
        self.assertEqual(["droiddeck-proton: FEX for app 440: no component table (desired.tsv missing), the Proton's own FEX"], run())
        (self.components / "desired.tsv").write_text("")
        lines = run(STEAM_COMPAT_DATA_PATH="/compatdata/0")
        self.assertEqual(1, len(lines), lines)
        self.assertIn("no component table (no game id in the compat path), the Proton's own FEX", lines[0])

    def test_powervr_runtime_skip_prints_a_line(self):
        # pick508 D4: with the PowerVR system DXVK selected, saved DXVK rows are not applied; the launch says so, once.
        self.row("*", "dxvk", D3D9, "dxvk-2.6.2-linux")
        self.row("440", "dxvk", D3D12.replace("vkd3d-proton", "dxvk"), "dxvk-2.6.2-linux")
        (self.components / "desired.tsv").write_text("".join(self.rows))
        env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(self.home), "STEAM_COMPAT_DATA_PATH": "/compatdata/440",
               "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(self.steam), "DROIDDECK_POWERVR_RUNTIME": "1"}
        result = subprocess.run([str(self.launcher), "waitforexitandrun", "game.exe"], env=env, text=True, capture_output=True)
        said = [l for l in result.stderr.splitlines() if "PowerVR system DXVK is in use" in l]
        self.assertEqual(len(said), 1, result.stderr)
        self.assertIn("the DXVK you saved for this game is not used", said[0])


if __name__ == "__main__":
    unittest.main()
