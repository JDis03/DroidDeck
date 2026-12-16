"""FEX cache split (11-29): FEX's DiskCache key is FormatVersion + host features, not the FEX build, so builds sharing one game's
<shader>/fex-emu/ folder run each other's cached code. For the games given MaliBridge's FEX (Overwatch 2) the launch puts the cache in
a folder of the FEX build in this launch's Proton; other games and DD_FEX_CACHE_SPLIT=0 keep the shared folder."""
import hashlib
import os
from pathlib import Path
import runpy
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
split = MODULE["fex_cache_split"]


class FexCacheSplitTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.tool = Path(self.tmp.name) / "DroidDeck-Proton-11-11.10"
        dll = self.tool / "files/lib/wine/aarch64-windows/libarm64ecfex.dll"
        dll.parent.mkdir(parents=True)
        (self.tool / "proton").write_text("#!/bin/sh\n")
        self.write(b"build A")
        self.shader = os.path.join(self.tmp.name, "shadercache/2357570")
        self.command = [str(self.tool / "proton"), "waitforexitandrun", "Overwatch.exe"]

    def write(self, body):
        (self.tool / "files/lib/wine/aarch64-windows/libarm64ecfex.dll").write_bytes(body)
        return hashlib.sha256(body).hexdigest()[:16]

    def test_overwatch_gets_a_folder_per_fex_build(self):
        env = {"STEAM_COMPAT_SHADER_PATH": self.shader}
        line = split(self.command, "2357570", env)
        a = env["FEX_APP_CACHE_LOCATION"]
        self.assertEqual(os.path.join(self.shader, "fex-emu-" + hashlib.sha256(b"build A").hexdigest()[:16]) + "/", a)
        self.assertIn("Overwatch 2", line)
        tag = self.write(b"build B")
        env = {"STEAM_COMPAT_SHADER_PATH": self.shader}
        split(self.command, "2357570", env)
        self.assertEqual(os.path.join(self.shader, "fex-emu-" + tag) + "/", env["FEX_APP_CACHE_LOCATION"])
        self.assertNotEqual(a, env["FEX_APP_CACHE_LOCATION"])

    def test_other_games_and_the_switch_keep_the_shared_folder(self):
        env = {"STEAM_COMPAT_SHADER_PATH": self.shader}
        self.assertIsNone(split(self.command, "1091500", env))
        self.assertNotIn("FEX_APP_CACHE_LOCATION", env)
        env = {"STEAM_COMPAT_SHADER_PATH": self.shader, "DD_FEX_CACHE_SPLIT": "0"}
        self.assertIn("DD_FEX_CACHE_SPLIT=0", split(self.command, "2357570", env))
        self.assertNotIn("FEX_APP_CACHE_LOCATION", env)

    def test_a_set_location_is_kept_and_no_proton_changes_nothing(self):
        env = {"STEAM_COMPAT_SHADER_PATH": self.shader, "FEX_APP_CACHE_LOCATION": "/x/"}
        split(self.command, "2357570", env)
        self.assertEqual("/x/", env["FEX_APP_CACHE_LOCATION"])
        env = {"STEAM_COMPAT_SHADER_PATH": self.shader}
        self.assertIsNone(split(["/bin/true"], "2357570", env))
        self.assertNotIn("FEX_APP_CACHE_LOCATION", env)


if __name__ == "__main__":
    unittest.main()
