"""droiddeck-game-env: MaliBridge's DXVK state cache is switched on for a game launch on the
Mali bridge only when MaliBridge ships a seed for that game (/usr/local/share/malibridge/mbsc/<appid>.mbsc) AND this launch's
d3d11.dll is MaliBridge's build. DXVK then merges the seed in memory with the player's own .mbsc (this script never touches the
prefix). The player's own MB_DXVK_STATECACHE always stays; DD_MB_DXVK=0 never adds it; a DXVK the player picked gets nothing."""
from pathlib import Path
import runpy
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
DEFAULT = MODULE["mb_dxvk_statecache_default"]
OW = "2357570"
OURS = b"MB state cache: off (graphics pipeline library supported)\x00MB IR cache: translator id "
SEED_WIN = "Z:\\usr\\local\\share\\malibridge\\mbsc\\2357570.mbsc"


class MbDxvkStateCacheDefaultTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.tool = self.root / "DroidDeck-Proton-11-11.10"
        self.dlls = self.tool / "files/lib/wine/dxvk/aarch64-windows"
        self.dlls.mkdir(parents=True)
        (self.tool / "proton").write_text("#!/usr/bin/env python3\n")
        self.seeds = self.root / "seeds"
        self.seeds.mkdir()
        self.old = MODULE["MB_STATECACHE_SEEDS"]
        DEFAULT.__globals__["MB_STATECACHE_SEEDS"] = str(self.seeds)
        self.prefix = self.root / "compatdata" / OW
        self.mine = self.prefix / "pfx/drive_c/users/steamuser/AppData/Local/dxvk/Overwatch.mbsc"
        self.mine.parent.mkdir(parents=True)

    def tearDown(self):
        DEFAULT.__globals__["MB_STATECACHE_SEEDS"] = self.old
        self.tmp.cleanup()

    def command(self, app=OW):
        return [str(self.tool / "proton"), "waitforexitandrun", str(self.root / "game/Overwatch.exe")]

    def dxvk(self, ours=True):
        body = b"\x00MZ" + b"\x90" * (5 << 20) + (OURS if ours else b"stock dxvk 3.2 nightly") + b"\x00" * 4096
        (self.dlls / "d3d11.dll").write_bytes(body)

    def seed(self, app=OW):
        (self.seeds / (app + ".mbsc")).write_bytes(b"MBSC\x01\x00\x00\x00" + b"\x00" * 8)

    def env(self, app=OW, **extra):
        e = {"DD_VKBRIDGE": "1", "HOME": "/root", "STEAM_COMPAT_DATA_PATH": str(self.root / "compatdata" / app)}
        e.update(extra)
        return e

    def test_overwatch_with_our_dxvk_and_a_seed_gets_the_state_cache(self):
        self.dxvk(); self.seed()
        env = self.env()
        line = DEFAULT(self.command(), env)
        self.assertEqual(env.get("MB_DXVK_STATECACHE"), "1")
        self.assertEqual(env.get("MB_DXVK_STATECACHE_SEED"), "Z:" + str(self.seeds / "2357570.mbsc").replace("/", "\\"))
        self.assertIn("state cache on", line)

    def test_the_shipped_seed_lives_where_the_app_stages_it(self):
        # SessionFiles stages assets/linuxfs/usr/local/share/malibridge/mbsc/<appid>.mbsc to this guest path; Wine sees it as
        self.assertEqual(self.old, "/usr/local/share/malibridge/mbsc")
        self.assertEqual("Z:" + (self.old + "/2357570.mbsc").replace("/", "\\"), SEED_WIN)

    def test_the_players_own_mbsc_is_never_touched(self):
        self.dxvk(); self.seed()
        self.mine.write_bytes(b"MBSC players own recording")
        DEFAULT(self.command(), self.env())
        self.assertEqual(self.mine.read_bytes(), b"MBSC players own recording")

    def test_no_seed_for_the_game_means_nothing(self):
        self.dxvk()
        env = self.env()
        line = DEFAULT(self.command(), env)
        self.assertNotIn("MB_DXVK_STATECACHE", env)
        self.assertNotIn("MB_DXVK_STATECACHE_SEED", env)
        self.assertIn("no seed", line)

    def test_a_game_without_a_seed_next_to_one_with_a_seed_gets_nothing(self):
        self.dxvk(); self.seed()
        env = self.env(app="1245620")
        DEFAULT(self.command(), env)
        self.assertNotIn("MB_DXVK_STATECACHE", env)

    def test_a_dxvk_the_player_picked_gets_nothing(self):
        self.dxvk(ours=False); self.seed()
        env = self.env()
        line = DEFAULT(self.command(), env)
        self.assertNotIn("MB_DXVK_STATECACHE", env)
        self.assertIn("not MaliBridge's build", line)

    def test_the_players_value_stays(self):
        self.dxvk(); self.seed()
        for own in ("0", "1"):
            env = self.env(MB_DXVK_STATECACHE=own)
            line = DEFAULT(self.command(), env)
            self.assertEqual(env["MB_DXVK_STATECACHE"], own)
            self.assertNotIn("MB_DXVK_STATECACHE_SEED", env) if own == "0" else None
            self.assertIn("yours", line)

    def test_the_players_own_seed_path_stays(self):
        self.dxvk(); self.seed()
        env = self.env(MB_DXVK_STATECACHE_SEED="Z:\\root\\mine.mbsc")
        DEFAULT(self.command(), env)
        self.assertEqual(env["MB_DXVK_STATECACHE_SEED"], "Z:\\root\\mine.mbsc")

    def test_dd_mb_dxvk_0_adds_nothing(self):
        self.dxvk(); self.seed()
        env = self.env(DD_MB_DXVK="0")
        DEFAULT(self.command(), env)
        self.assertNotIn("MB_DXVK_STATECACHE", env)

    def test_not_the_bridge_or_not_a_game_launch_says_nothing(self):
        self.dxvk(); self.seed()
        env = self.env(); env.pop("DD_VKBRIDGE")
        self.assertIsNone(DEFAULT(self.command(), env))
        self.assertIsNone(DEFAULT([str(self.tool / "proton"), "run", "x.exe"], self.env()))
        self.assertNotIn("MB_DXVK_STATECACHE", env)


if __name__ == "__main__":
    unittest.main()
