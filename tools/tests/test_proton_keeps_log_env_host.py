"""LOG-DESIGN test 8 (A1/A2), host half; runs only on a PC that has Valve's Proton (skipped otherwise, and in CI):
(1) Proton's own script only setdefaults WINEDEBUG/DXVK_LOG_LEVEL/VKD3D_DEBUG when PROTON_LOG is off, so the values
droiddeck-game-env sets before it reach the game; (2) with DD_HOST_WINE_TEST=1 (CPU only, no GPU: the exe fails at its
imports), Wine prints the import failure the way RE3's start needed it (log T017) with WINEDEBUG=fixme-all and not with -all.
The ARM64 Protons on the phones (pinned DroidDeck-Proton, Valve's Experimental ARM64) are not on the PC: their scripts are
the same lineage but not read here."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

STEAM = Path.home() / ".local/share/Steam/steamapps/common"
PROTONS = sorted(p for p in STEAM.glob("Proton*/proton")) if STEAM.is_dir() else []
EXE = Path(os.environ.get("DD_HOST_WINE_EXE", "/nonexistent/d3d11_fl111_check.exe"))
PREFIX = Path(os.environ.get("DD_HOST_WINE_PREFIX", "/nonexistent/pfx"))


@unittest.skipUnless(PROTONS, "no Valve Proton on this machine")
class ProtonScriptTest(unittest.TestCase):
    def test_the_quiet_values_are_only_defaults(self):
        for script in PROTONS:
            with self.subTest(proton=script.parent.name):
                text = script.read_text(errors="replace")
                for key in ("WINEDEBUG", "DXVK_LOG_LEVEL", "VKD3D_DEBUG"):
                    self.assertIn('self.env.setdefault("%s", ' % key, text)
                    # the one forced "-all" is the branch where PROTON_LOG is on but its log file could not be opened
                    forced = [m.start() for m in re.finditer(r'self\.env\["%s"\] = ' % key, text)]
                    for at in forced:
                        before = text[max(0, at - 3000):at]
                        self.assertIn("setup_logging", before, "%s forced outside the PROTON_LOG branch" % key)


@unittest.skipUnless(os.environ.get("DD_HOST_WINE_TEST") == "1" and PROTONS and EXE.is_file() and PREFIX.is_dir(),
                     "host Wine run: DD_HOST_WINE_TEST=1, a Proton and the test exe/prefix (DD_HOST_WINE_EXE, DD_HOST_WINE_PREFIX) needed")
class WineErrChannelTest(unittest.TestCase):
    def run_wine(self, debug):
        wine = next(p.parent / "files/bin/wine" for p in PROTONS if "Experimental" in str(p))
        env = {k: v for k, v in os.environ.items() if k not in ("WAYLAND_DISPLAY", "DISPLAY")}
        env.update(WINEPREFIX=str(PREFIX), WINEDEBUG=debug, WINEDLLOVERRIDES="d3d11,dxgi=n;mscoree,mshtml=d;winemenubuilder=d")
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / EXE.name
            exe.write_bytes(EXE.read_bytes())
            r = subprocess.run([str(wine), exe.name], cwd=d, env=env, capture_output=True, text=True, timeout=120)
        return r.stdout + r.stderr

    def test_an_import_failure_shows_with_our_value_and_not_with_protons_quiet_one(self):
        self.assertNotIn("err:module:import_dll", self.run_wine("-all"))
        out = self.run_wine("fixme-all")
        self.assertIn("err:module:import_dll Library d3d11.dll", out)
        self.assertNotIn("fixme:", out)


if __name__ == "__main__":
    unittest.main()
