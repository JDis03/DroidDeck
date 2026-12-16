"""A game launch with game logs on keeps a copy of the game's own small settings files in its log folder.

A player log (Anbernic RG557 Mali-G615, Resident Evil 2 DX12): square blocks of other images over the whole
picture; the same build, driver and emulation on our Mali-G720 drew it clean at the game's defaults and at high textures.
The player's graphics settings decide what to try next and no upload carries them: RE2 keeps them in re2_config.ini
beside re2.exe (PCTextureQuality, PCRenderingMethod, PCAntiAliasing, ...); many games keep theirs in the prefix's
Documents/My Games/<game>/. At launch those files hold the settings the player last chose.
"""
import os
import runpy
import tempfile
import unittest
from pathlib import Path
from unittest import mock

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))


class GameSettingsCaptureTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.logs = root / "logs"
        self.game = root / "common/RE2"
        self.game.mkdir(parents=True)
        self.exe = self.game / "re2.exe"
        self.exe.write_bytes(b"MZ")
        self.compat = root / "compatdata/883710"
        self.mygames = self.compat / "pfx/drive_c/users/steamuser/Documents/My Games"
        self.env = {"DD_GAME_LOGS": "1", "DD_DEBUG_DIR": str(self.logs), "STEAM_COMPAT_DATA_PATH": str(self.compat)}
        self.popen = mock.patch("subprocess.Popen")
        self.popen.start()

    def tearDown(self):
        self.popen.stop()
        self.tmp.cleanup()

    def launch(self, env=None):
        result = MODULE["game_logs"](["/proton", "waitforexitandrun", str(self.exe)], env or self.env, "883710", now=0)
        return Path(result.get("PROTON_LOG_DIR", self.logs / "none"))

    def test_the_games_config_beside_its_exe_is_kept(self):
        (self.game / "re2_config.ini").write_text("[RenderConfig]\nPCTextureQuality=6\nPCRenderingMethod=1\n")
        (self.game / "re_chunk_000.pak").write_bytes(b"\0" * 1000)
        folder = self.launch()
        self.assertEqual((folder / "settings/game__re2_config.ini").read_text(),
                         "[RenderConfig]\nPCTextureQuality=6\nPCRenderingMethod=1\n")
        self.assertFalse((folder / "settings/game__re_chunk_000.pak").exists())
        listing = (folder / "settings.txt").read_text()
        self.assertIn("re2_config.ini", listing)

    def test_my_games_settings_in_the_prefix_are_kept(self):
        d = self.mygames / "Skyrim Special Edition"
        d.mkdir(parents=True)
        (d / "SkyrimPrefs.ini").write_text("[Display]\niSize W=1280\n")
        folder = self.launch()
        self.assertEqual((folder / "settings/mygames-Skyrim Special Edition__SkyrimPrefs.ini").read_text(),
                         "[Display]\niSize W=1280\n")

    def test_my_games_settings_one_folder_down_are_kept(self):
        # HPL engine (Amnesia: The Bunker, SOMA): My Games/<game>/Main/<account>_user_settings.cfg; the saves sit one folder
        # further down (Main/<account>/*.sav) and stay out, as does any .cfg that deep. A log (a G925 tablet,
        # Amnesia: The Bunker) showed only the files beside the exe, not the settings he had changed.
        main = self.mygames / "Amnesia The Bunker/Main"
        (main / "player_0011").mkdir(parents=True)
        (main / "player_0011_user_settings.cfg").write_text('<UserSettings VSync="false" />\n')
        (main / "player_0011/AutoSave_slot1.sav").write_bytes(b"save")
        (main / "player_0011/deep.cfg").write_text("x=1\n")
        folder = self.launch()
        self.assertEqual((folder / "settings/mygames-Amnesia The Bunker-Main__player_0011_user_settings.cfg").read_text(),
                         '<UserSettings VSync="false" />\n')
        names = sorted(p.name for p in (folder / "settings").iterdir())
        self.assertEqual(names, ["mygames-Amnesia The Bunker-Main__player_0011_user_settings.cfg"])
        self.assertIn("Main/player_0011_user_settings.cfg: kept", (folder / "settings.txt").read_text())

    def test_unreal_engine_settings_in_the_prefix_are_kept(self):
        d = self.compat / "pfx/drive_c/users/steamuser/AppData/Local/Stray/Saved/Config/Windows"
        d.mkdir(parents=True)
        (d / "GameUserSettings.ini").write_text("[ScalabilityGroups]\nsg.TextureQuality=3\n")
        (d / "Engine.ini").write_text("[Core.System]\n")
        folder = self.launch()
        self.assertEqual((folder / "settings/ue-Stray__GameUserSettings.ini").read_text(), "[ScalabilityGroups]\nsg.TextureQuality=3\n")
        self.assertTrue((folder / "settings/ue-Stray__Engine.ini").is_file())

    def test_big_and_binary_files_are_listed_not_copied(self):
        (self.game / "big.ini").write_text("x" * (70 << 10))
        (self.game / "blob.cfg").write_bytes(b"ab\0cd")
        (self.game / "small.cfg").write_text("a=1\n")
        folder = self.launch()
        self.assertTrue((folder / "settings/game__small.cfg").is_file())
        self.assertFalse((folder / "settings/game__big.ini").exists())
        self.assertFalse((folder / "settings/game__blob.cfg").exists())
        listing = (folder / "settings.txt").read_text()
        self.assertIn("big.ini", listing)
        self.assertIn("too big", listing)
        self.assertIn("blob.cfg", listing)
        self.assertIn("not text", listing)

    def test_at_most_twelve_files_and_256_kb(self):
        for i in range(20):
            (self.game / ("s%02d.ini" % i)).write_text("k=%d\n" % i + "y" * (40 << 10))
        folder = self.launch()
        copied = list((folder / "settings").iterdir())
        self.assertLessEqual(len(copied), 12)
        self.assertLessEqual(sum(p.stat().st_size for p in copied), 256 << 10)
        self.assertIn("limit", (folder / "settings.txt").read_text())

    def test_nothing_without_game_logs(self):
        (self.game / "re2_config.ini").write_text("a=1\n")
        env = dict(self.env)
        env.pop("DD_GAME_LOGS")
        self.launch(env)
        self.assertFalse(list(self.logs.rglob("settings*")))


if __name__ == "__main__":
    unittest.main()
