import os
import runpy
import subprocess
import tempfile
import unittest
from pathlib import Path

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
COMPAT = runpy.run_path(str(BIN / "steam-compatibility"))
RUNTIME = "steamapps/common/SteamLinuxRuntime_4-arm64/%s/files/lib/aarch64-linux-gnu"

# Stands in for Valve's proton: records the loader path it was started with, then exits 7.
FAKE_PROTON = """#!/bin/bash
printf '%s\\n' "${LD_LIBRARY_PATH:-}" > "$(dirname "$0")/ld_path"
exit 7
"""


class ProtonMediaLibsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.home = Path(self.tmp.name)
        self.steam = self.home / "Steam"
        self.depot = self.steam / "steamapps/common" / COMPAT["SOURCES"][0]
        (self.depot / "files/bin-arm64").mkdir(parents=True)
        (self.depot / "version").write_text("1790245028 experimental-11.0-20260924-arm64\n")
        proton = self.depot / "proton"
        proton.write_text(FAKE_PROTON)
        proton.chmod(0o755)
        tools = self.steam / "compatibilitytools.d"
        COMPAT["build_tool"](str(tools / COMPAT["TOOL"]), str(self.depot))
        self.launcher = tools / COMPAT["TOOL"] / COMPAT["LAUNCHER"]
        self.launcher.write_text(self.launcher.read_text().replace("/usr/local/bin/droiddeck-game-env", str(BIN / "droiddeck-game-env")))

    def tearDown(self):
        self.tmp.cleanup()

    def runtime(self, platform, files):
        lib = self.steam / (RUNTIME % platform)
        lib.mkdir(parents=True)
        for name in files:
            (lib / name).write_text(name)
        return lib

    def launch(self, **extra):
        env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(self.home), "STEAM_COMPAT_DATA_PATH": "/compatdata/1",
               "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(self.steam), "LD_LIBRARY_PATH": "/guest/lib"}
        env.update(extra)
        result = subprocess.run([str(self.launcher), "waitforexitandrun", "game.exe"], env=env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 7, result.stderr)
        return (self.depot / "ld_path").read_text().strip(), result.stderr

    def folder(self):
        return self.home / ".local/share/droiddeck-compat/media-libs"

    def test_decoder_libraries_are_linked_and_the_folder_goes_last(self):
        lib = self.runtime("steamrt4_platform_0.1", ["libvpx.so.9.1.0", "libtheoradec.so.1.1.5", "libtheoraenc.so.1.1.2", "libogg.so.0.8.5"])
        path, err = self.launch()
        self.assertEqual(path, "/guest/lib:%s" % self.folder())
        self.assertEqual(os.readlink(self.folder() / "libvpx.so.9"), str(lib / "libvpx.so.9.1.0"))
        self.assertEqual(os.readlink(self.folder() / "libogg.so.0"), str(lib / "libogg.so.0.8.5"))
        self.assertIn("video decoder libraries from Steam Linux Runtime 4", err)

    def test_the_newest_platform_wins(self):
        self.runtime("steamrt4_platform_0.9", ["libvpx.so.9.0.0"])
        new = self.runtime("steamrt4_platform_0.10", ["libvpx.so.9.2.0"])
        self.launch()
        self.assertEqual(os.readlink(self.folder() / "libvpx.so.9"), str(new / "libvpx.so.9.2.0"))

    def test_no_runtime_changes_nothing(self):
        path, err = self.launch()
        self.assertEqual(path, "/guest/lib")
        self.assertFalse(self.folder().exists())

    def test_off_changes_nothing(self):
        self.runtime("steamrt4_platform_0.1", ["libvpx.so.9.1.0"])
        for name in ("DD_PROTON_MEDIA_LIBS", "BL_PROTON_MEDIA_LIBS"):
            path, _ = self.launch(**{name: "off"})
            self.assertEqual(path, "/guest/lib", name)
        self.assertFalse(self.folder().exists())


if __name__ == "__main__":
    unittest.main()
