"""droiddeck-game-env: MaliBridge's DXVK switch MB_DXVK_LAZY_UAV (render targets made without STORAGE
until their first UAV, so Mali keeps framebuffer compression on them) is set to 1 for a game launch on the Mali bridge only when the
DXVK the Proton carries for this launch is MaliBridge's build (its d3d11.dll holds the 'MB lazy UAV: on (' line; the app's DxvkPin
puts it there for listed games only). The player's own value always stays; DD_MB_DXVK=0 never adds it. Every bridge game launch
writes one line saying what it saw (Send logs)."""
from pathlib import Path
import runpy
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
DEFAULT = MODULE["mb_dxvk_lazy_uav_default"]

MARKER = b"MB lazy UAV: on (MB_DXVK_LAZY_UAV=1, tiler): UAV render targets made without STORAGE until their first UAV"
OW = "2357570"


class MbDxvkLazyUavDefaultTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.tool = self.root / "DroidDeck-Proton-11-11.10"
        self.dlls = self.tool / "files/lib/wine/dxvk/aarch64-windows"
        self.dlls.mkdir(parents=True)
        (self.tool / "proton").write_text("#!/usr/bin/env python3\n")
        self.command = [str(self.tool / "proton"), "waitforexitandrun", str(self.root / "game/Overwatch.exe")]

    def tearDown(self):
        self.tmp.cleanup()

    def dxvk(self, ours=True, pad=5 << 20):
        body = b"\x00MZ" + b"\x90" * pad + (MARKER if ours else b"stock dxvk 3.1.1") + b"\x00" * 4096
        (self.dlls / "d3d11.dll").write_bytes(body)

    def env(self, **extra):
        e = {"DD_VKBRIDGE": "1", "HOME": "/root", "STEAM_COMPAT_DATA_PATH": "/root/.local/share/Steam/steamapps/compatdata/" + OW}
        e.update(extra)
        return e

    def test_our_dxvk_alone_does_not_turn_lazy_uav_on(self):
        # 12-02: lazy UAV is not proven on any listed game; the marker in our d3d11.dll never switches it on,
        # only a preset's or the player's MB_DXVK_LAZY_UAV does (the shader-cache fix in the same DLL needs no switch)
        self.dxvk()
        env = self.env()
        line = DEFAULT(self.command, env)
        self.assertNotIn("MB_DXVK_LAZY_UAV", env)
        self.assertIn("MaliBridge's DXVK", line)
        self.assertIn("MB_DXVK_LAZY_UAV off", line)

    def test_the_players_value_stays(self):
        self.dxvk()
        for own in ("0", "1"):
            env = self.env(MB_DXVK_LAZY_UAV=own)
            line = DEFAULT(self.command, env)
            self.assertEqual(env["MB_DXVK_LAZY_UAV"], own)
            self.assertIn("yours", line)

    def test_a_stock_dxvk_gets_nothing_but_the_line(self):
        self.dxvk(ours=False)
        env = self.env()
        line = DEFAULT(self.command, env)
        self.assertNotIn("MB_DXVK_LAZY_UAV", env)
        self.assertIn("not MaliBridge's build", line)
        (self.dlls / "d3d11.dll").unlink()
        env = self.env()
        line = DEFAULT(self.command, env)
        self.assertNotIn("MB_DXVK_LAZY_UAV", env)
        self.assertIn("no d3d11.dll", line)

    def test_off_switch_and_not_the_bridge(self):
        self.dxvk()
        env = self.env(DD_MB_DXVK="0")
        line = DEFAULT(self.command, env)
        self.assertNotIn("MB_DXVK_LAZY_UAV", env)
        self.assertIn("DD_MB_DXVK=0", line)
        env = self.env()
        env.pop("DD_VKBRIDGE")
        self.assertIsNone(DEFAULT(self.command, env))
        self.assertNotIn("MB_DXVK_LAZY_UAV", env)
        self.assertIsNone(DEFAULT([str(self.tool / "proton"), "run", "x.exe"], self.env()))


if __name__ == "__main__":
    unittest.main()
