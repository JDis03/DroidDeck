"""droiddeck-game-env: MaliBridge's vkd3d switch mb_heap_clamp (ledger 500, N85: every shader heap index clamped,
big shader-visible heaps made 131073 per set instead of 1,000,000; G720 tablet, RE Village: set pages 936 -> 167 MB, same fps)
is added to VKD3D_CONFIG by default on a phone under 14 GB of RAM (11-24; same 14 GB line as the bridge's
LAZY_LOAD default, ledger 520), and only when the vkd3d-proton the Proton carries has it (MaliBridge's build: its
d3d12core.dll holds the 'mb_heap_clamp: on (' line). A stock vkd3d never sees the word; 14 GB and more: nothing changes,
nothing is read. /proc/meminfo is never read from the host: every test passes its own."""
from pathlib import Path
import runpy
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
DEFAULT = MODULE["mb_heap_clamp_default"]

MARKER = b"mb_heap_clamp: on (VKD3D_CONFIG=mb_heap_clamp): every heap index clamped; ..."


class MbHeapClampDefaultTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.tool = self.root / "Proton - Experimental (ARM64)"
        self.dlls = self.tool / "files/lib/wine/vkd3d-proton/aarch64-windows"
        self.dlls.mkdir(parents=True)
        (self.tool / "proton").write_text("#!/usr/bin/env python3\n")
        self.exe = self.root / "game/re8.exe"
        self.command = [str(self.tool / "proton"), "waitforexitandrun", str(self.exe)]

    def tearDown(self):
        self.tmp.cleanup()

    def meminfo(self, gb):
        path = self.root / "meminfo"
        path.write_text("MemTotal:       %d kB\nMemFree:         1000 kB\n" % int(gb * 1024 * 1024))
        return str(path)

    def vkd3d(self, ours=True, pad=3 << 20):
        body = b"\x00MZ" + b"\x90" * pad + (MARKER if ours else b"vkd3d-proton - build: 0bb64c5") + b"\x00" * 4096
        (self.dlls / "d3d12core.dll").write_bytes(body)

    def bridge(self, **extra):
        env = {"DD_VKBRIDGE": "1", "HOME": "/root", "STEAM_COMPAT_DATA_PATH": "/root/.local/share/Steam/steamapps/compatdata/1196590"}
        env.update(extra)
        return env

    def test_12_gb_phone_with_our_vkd3d_turns_it_on_and_says_so(self):
        self.vkd3d()
        env = self.bridge()
        line = DEFAULT(self.command, env, self.meminfo(11.0))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_heap_clamp")
        self.assertIn("mb_heap_clamp on by default", line)
        self.assertIn("11.0 GB of RAM, under 14 GB", line)
        self.assertIn("DD_MB_HEAP_CLAMP=0", line)

    def test_appends_to_the_players_words_never_replaces(self):
        self.vkd3d()
        for own, want in (("nodxr", "nodxr,mb_heap_clamp"), ("nodxr,single_queue;", "nodxr,single_queue,mb_heap_clamp"),
                          (" no_upload_hvv ", "no_upload_hvv,mb_heap_clamp"), ("", "mb_heap_clamp")):
            env = self.bridge(VKD3D_CONFIG=own)
            DEFAULT(self.command, env, self.meminfo(7.4))
            self.assertEqual(env["VKD3D_CONFIG"], want, own)

    def test_a_word_already_there_is_left_as_it_is(self):
        self.vkd3d()
        for own in ("mb_heap_clamp", "nodxr;mb_heap_clamp", "mb_heap_clamp,nodxr"):
            env = self.bridge(VKD3D_CONFIG=own)
            line = DEFAULT(self.command, env, self.meminfo(11.0))
            self.assertEqual(env["VKD3D_CONFIG"], own)
            self.assertIn("already", line)

    def test_14_gb_and_more_change_nothing_and_read_nothing(self):
        self.vkd3d()
        scans = []
        real = DEFAULT.__globals__["vkd3d_has_heap_clamp"]
        DEFAULT.__globals__["vkd3d_has_heap_clamp"] = lambda *a, **k: scans.append(a) or True
        try:
            for gb in (14.0, 15.5, 22.9):  # the 14 GB line itself, a 16 GB tablet (S10+/Ultra), a 24 GB phone
                for own in ({}, {"VKD3D_CONFIG": "nodxr"}):
                    env = self.bridge(**own)
                    before = dict(env)
                    self.assertIsNone(DEFAULT(self.command, env, self.meminfo(gb)), gb)
                    self.assertEqual(env, before, gb)
        finally:
            DEFAULT.__globals__["vkd3d_has_heap_clamp"] = real
        self.assertEqual(scans, [])

    def test_stock_vkd3d_never_gets_the_word(self):
        self.vkd3d(ours=False)
        env = self.bridge(VKD3D_CONFIG="nodxr")
        line = DEFAULT(self.command, env, self.meminfo(11.0))
        self.assertEqual(env["VKD3D_CONFIG"], "nodxr")
        self.assertIn("not added", line)
        self.assertIn("does not have it", line)

    def test_no_dll_in_the_proton_adds_nothing(self):
        env = self.bridge()
        line = DEFAULT(self.command, env, self.meminfo(11.0))
        self.assertNotIn("VKD3D_CONFIG", env)
        self.assertIn("not added", line)

    def test_switch_0_turns_it_off_without_reading_the_dll(self):
        self.vkd3d()
        scans = []
        real = DEFAULT.__globals__["vkd3d_has_heap_clamp"]
        DEFAULT.__globals__["vkd3d_has_heap_clamp"] = lambda *a, **k: scans.append(a) or True
        try:
            env = self.bridge(DD_MB_HEAP_CLAMP="0", VKD3D_CONFIG="nodxr")
            line = DEFAULT(self.command, env, self.meminfo(7.4))
        finally:
            DEFAULT.__globals__["vkd3d_has_heap_clamp"] = real
        self.assertEqual(env["VKD3D_CONFIG"], "nodxr")
        self.assertIn("DD_MB_HEAP_CLAMP=0", line)
        self.assertIn("not added", line)
        self.assertEqual(scans, [])

    def test_switch_1_turns_it_on_at_any_ram_but_only_with_the_feature(self):
        self.vkd3d()
        env = self.bridge(DD_MB_HEAP_CLAMP="1")
        line = DEFAULT(self.command, env, self.meminfo(15.5))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_heap_clamp")
        self.assertIn("DD_MB_HEAP_CLAMP=1", line)
        self.vkd3d(ours=False)
        env = self.bridge(DD_MB_HEAP_CLAMP="1")
        DEFAULT(self.command, env, self.meminfo(15.5))
        self.assertNotIn("VKD3D_CONFIG", env)

    def test_only_bridge_sessions_and_game_launches(self):
        self.vkd3d()
        for env, command in (({"HOME": "/root"}, self.command),                       # not the Mali bridge
                             ({"DD_VKBRIDGE": "0"}, self.command),
                             (self.bridge(), [self.command[0], "run", str(self.exe)]),  # a helper, not the game
                             (self.bridge(), ["/usr/bin/wine", "waitforexitandrun", str(self.exe)])):  # no Proton
            before = dict(env)
            self.assertIsNone(DEFAULT(command, env, self.meminfo(11.0)))
            self.assertEqual(env, before)
        env = {"BL_VKBRIDGE": "1", "STEAM_COMPAT_DATA_PATH": "/c/compatdata/1196590"}  # the older name of the bridge switch counts too
        DEFAULT(self.command, env, self.meminfo(11.0))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_heap_clamp")

    def test_unknown_ram_adds_nothing(self):
        self.vkd3d()
        env = self.bridge()
        self.assertIsNone(DEFAULT(self.command, env, str(self.root / "no-meminfo")))
        self.assertNotIn("VKD3D_CONFIG", env)

    def test_marker_across_a_read_boundary_is_found(self):
        has = MODULE["vkd3d_has_heap_clamp"]
        path = self.dlls / "d3d12core.dll"
        for cut in range(1, 19):
            path.write_bytes(b"\x90" * (64 - cut) + MARKER)
            self.assertTrue(has(str(path), chunk=64), cut)
        path.write_bytes(b"\x90" * 200)
        self.assertFalse(has(str(path), chunk=64))
        self.assertFalse(has(str(self.root / "missing.dll")))

    def game(self, app):
        return "/root/.local/share/Steam/steamapps/compatdata/%s" % app

    def test_only_listed_games_get_it_re_village_does(self):
        self.assertEqual(MODULE["MB_HEAP_CLAMP_GAMES"], {"1196590": "Resident Evil Village"})
        self.vkd3d()
        env = self.bridge()
        line = DEFAULT(self.command, env, self.meminfo(11.0))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_heap_clamp")
        self.assertIn("mb_heap_clamp on by default for Resident Evil Village: 11.0 GB of RAM, under 14 GB", line)

    def test_stray_and_other_unlisted_games_stay_stock_and_the_line_says_why(self):
        self.vkd3d()
        scans = []
        real = DEFAULT.__globals__["vkd3d_has_heap_clamp"]
        DEFAULT.__globals__["vkd3d_has_heap_clamp"] = lambda *a, **k: scans.append(a) or True
        try:
            for app, exe in (("1332010", "Stray.exe"), ("1178830", "BrightMemoryInfinite-WinGDK-Shipping.exe"), ("883710", "re2.exe")):
                env = self.bridge(STEAM_COMPAT_DATA_PATH=self.game(app), VKD3D_CONFIG="nodxr")
                line = DEFAULT([self.command[0], "waitforexitandrun", str(self.root / "game" / exe)], env, self.meminfo(11.0))
                self.assertEqual(env["VKD3D_CONFIG"], "nodxr")
                self.assertEqual(line, "mb_heap_clamp not added (game %s is not on the list of games with a clean run: Resident Evil Village)" % app)
            env = self.bridge(STEAM_COMPAT_DATA_PATH="")
            self.assertIn("game unknown", DEFAULT(self.command, env, self.meminfo(11.0)))
        finally:
            DEFAULT.__globals__["vkd3d_has_heap_clamp"] = real
        self.assertEqual(scans, [])  # an unlisted game never reads the dll

    def test_opt_out_and_force_for_listed_and_unlisted_games(self):
        self.vkd3d()
        env = self.bridge(DD_MB_HEAP_CLAMP="0")
        self.assertEqual(DEFAULT(self.command, env, self.meminfo(11.0)), "mb_heap_clamp not added (DD_MB_HEAP_CLAMP=0)")
        self.assertNotIn("VKD3D_CONFIG", env)
        env = self.bridge(STEAM_COMPAT_DATA_PATH=self.game("1332010"), DD_MB_HEAP_CLAMP="1")
        line = DEFAULT(self.command, env, self.meminfo(11.0))
        self.assertEqual(env["VKD3D_CONFIG"], "mb_heap_clamp")
        self.assertIn("DD_MB_HEAP_CLAMP=1", line)
        env = self.bridge(STEAM_COMPAT_DATA_PATH=self.game("1332010"))
        self.assertIsNone(DEFAULT(self.command, env, self.meminfo(15.5)))  # 14 GB and more: nothing to say, listed or not
        env = self.bridge()
        self.assertIsNone(DEFAULT(self.command, env, self.meminfo(15.5)))

    def test_main_calls_it(self):
        self.assertIn("mb_heap_clamp_default", MODULE["main"].__code__.co_names)


if __name__ == "__main__":
    unittest.main()
