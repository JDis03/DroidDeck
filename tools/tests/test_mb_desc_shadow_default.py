"""droiddeck-game-env: MaliBridge's vkd3d switch mb_desc_shadow (ER-PIN-DESIGN-V2-20261129: CPU shadow of CBV/SRV/UAV descriptor
writes, flushed at ExecuteCommandLists; Elden Ring on a G925 tablet +15 % in fights) is added to VKD3D_CONFIG for Elden Ring on any
RAM, only when the vkd3d-proton the Proton carries has it (its d3d12core.dll holds the 'mb_desc_shadow ON: ' line). The player's
words stay; DD_MB_DESC_SHADOW=0 (or DD_MB_HEAP_CLAMP=0) never adds it, DD_MB_DESC_SHADOW=1 adds it for any game; never next to
mb_heap_clamp (vkd3d would refuse it there). Same table as the app's HeapClampPin.GAMES."""
from pathlib import Path
import runpy
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
DEFAULT = MODULE["mb_desc_shadow_default"]
CLAMP = MODULE["mb_heap_clamp_default"]

MARKER = b"mb_desc_shadow ON: CBV_SRV_UAV sets %u (set:VkDescriptorType %s), legacy descriptor sets ..."
CLAMP_MARKER = b"mb_heap_clamp: on (VKD3D_CONFIG=mb_heap_clamp): every heap index clamped; ..."
ER, RE8, STRAY = "1245620", "1196590", "1332010"


class MbDescShadowDefaultTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.tool = self.root / "DroidDeck-Proton-11-11.10"
        self.dlls = self.tool / "files/lib/wine/vkd3d-proton/aarch64-windows"
        self.dlls.mkdir(parents=True)
        (self.tool / "proton").write_text("#!/usr/bin/env python3\n")
        self.command = [str(self.tool / "proton"), "waitforexitandrun", str(self.root / "game/eldenring.exe")]

    def tearDown(self):
        self.tmp.cleanup()

    def meminfo(self, gb):
        path = self.root / "meminfo"
        path.write_text("MemTotal:       %d kB\nMemFree:         1000 kB\n" % int(gb * 1024 * 1024))
        return str(path)

    def vkd3d(self, markers=(MARKER, CLAMP_MARKER), pad=3 << 20):
        (self.dlls / "d3d12core.dll").write_bytes(b"\x00MZ" + b"\x90" * pad + b"\x00".join(markers) + b"\x00" * 4096)

    def env(self, game=ER, **extra):
        e = {"DD_VKBRIDGE": "1", "HOME": "/root", "STEAM_COMPAT_DATA_PATH": "/root/.local/share/Steam/steamapps/compatdata/" + game}
        e.update(extra)
        return e

    def test_elden_ring_on_16_and_8_gb_gets_it(self):
        self.vkd3d()
        for gb in (16.0, 7.5):
            env = self.env()
            line = DEFAULT(self.command, env, self.meminfo(gb))
            self.assertEqual(env["VKD3D_CONFIG"], "mb_desc_shadow")
            self.assertIn("mb_desc_shadow on", line)
            self.assertIn("Elden Ring", line)
            self.assertIn("DD_MB_DESC_SHADOW=0", line)

    def test_other_games_never_get_it(self):
        self.vkd3d()
        for game in (RE8, STRAY):
            env = self.env(game)
            DEFAULT(self.command, env, self.meminfo(11.0))
            self.assertNotIn("mb_desc_shadow", env.get("VKD3D_CONFIG", ""))

    def test_switches(self):
        self.vkd3d()
        for sw in ({"DD_MB_DESC_SHADOW": "0"}, {"DD_MB_HEAP_CLAMP": "0"}):
            env = self.env(**sw)
            line = DEFAULT(self.command, env, self.meminfo(11.0))
            self.assertNotIn("VKD3D_CONFIG", env)
            self.assertIn("not added", line)
        env = self.env(STRAY, DD_MB_DESC_SHADOW="1")
        DEFAULT(self.command, env, self.meminfo(16.0))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_desc_shadow")

    def test_players_words_stay_and_stock_vkd3d_gets_nothing(self):
        self.vkd3d()
        env = self.env(VKD3D_CONFIG="nodxr;")
        DEFAULT(self.command, env, self.meminfo(16.0))
        self.assertEqual(env["VKD3D_CONFIG"], "nodxr,mb_desc_shadow")
        env = self.env(VKD3D_CONFIG="mb_desc_shadow")
        self.assertIn("already", DEFAULT(self.command, env, self.meminfo(16.0)))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_desc_shadow")
        self.vkd3d(markers=(b"vkd3d-proton - build: 30b0eb9",))
        env = self.env()
        self.assertIn("does not have it", DEFAULT(self.command, env, self.meminfo(16.0)))
        self.assertNotIn("VKD3D_CONFIG", env)
        self.vkd3d(markers=(CLAMP_MARKER,))  # today's RE8 pin build: clamp only
        env = self.env()
        DEFAULT(self.command, env, self.meminfo(16.0))
        self.assertNotIn("VKD3D_CONFIG", env)

    def test_never_next_to_heap_clamp(self):
        self.vkd3d()
        env = self.env(RE8, DD_MB_DESC_SHADOW="1")
        CLAMP(self.command, env, self.meminfo(11.0))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_heap_clamp")
        line = DEFAULT(self.command, env, self.meminfo(11.0))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_heap_clamp")
        self.assertIn("mb_heap_clamp", line)

    def test_not_the_bridge_or_not_a_launch(self):
        self.vkd3d()
        env = self.env()
        env.pop("DD_VKBRIDGE")
        self.assertIsNone(DEFAULT(self.command, env, self.meminfo(16.0)))
        self.assertIsNone(DEFAULT([self.command[0], "run", self.command[2]], self.env(), self.meminfo(16.0)))


if __name__ == "__main__":
    unittest.main()
