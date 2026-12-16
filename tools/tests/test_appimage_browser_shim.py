"""A player (RuneTranslate AppImage, 'Sign in' does nothing; reproduced on a G720 tablet): only Steam game launches
put our URL shim (/tmp/droiddeck-browser/xdg-open -> droiddeck-open-url) first in PATH, so an imported AppImage got the x86
runtime's xdg-open (steam-runtime-urlopen: no D-Bus, URL handed to nobody) or its own bundled portland xdg-open. Fix: droiddeck-
appimage-run sets up the same shim, puts it first in PATH and exports BROWSER (portland xdg-open uses $BROWSER in generic mode;
an AppRun that puts its own usr/bin first still reaches us), and KDE-mode names (kde-open5, kde-open) reach the shim too.
droiddeck-open-url invoked under another name hands http(s) over and passes anything else to the next program of ITS name."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
RUN = BIN / "droiddeck-appimage-run"
OPEN_URL = BIN / "droiddeck-open-url"


class AppImageBrowserShimTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.shim = self.tmp / "shim"
        self.launch_dir = self.tmp / "launch"
        self.dir = self.tmp / "runetranslate"
        self.out = self.tmp / "env"
        app = self.dir / "app"
        app.mkdir(parents=True)
        run = app / "AppRun"
        run.write_text("#!/bin/sh\necho \"PATH=$PATH\" > %s\necho \"BROWSER=${BROWSER-unset}\" >> %s\n" % (self.out, self.out))
        run.chmod(0o755)

    def launch(self, **extra):
        env = {k: v for k, v in os.environ.items() if k not in ("BROWSER",)}
        env.update(HOME=str(self.tmp / "home"), DBUS_SESSION_BUS_ADDRESS="unix:path=/dev/null", DD_LAUNCH_DIR=str(self.launch_dir),
                   DD_BROWSER_SHIM_DIR=str(self.shim), DD_OPEN_URL=str(OPEN_URL), PATH="/usr/bin:/bin")
        env.update(extra)
        r = subprocess.run(["bash", str(RUN), str(self.dir)], env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(0, r.returncode, r.stderr)
        return dict(l.split("=", 1) for l in self.out.read_text().splitlines())

    def test_an_appimage_gets_the_shim_first_in_path_and_as_browser(self):
        env = self.launch()
        self.assertEqual(str(self.shim), env["PATH"].split(":")[0])
        self.assertEqual(str(self.shim / "xdg-open"), env["BROWSER"])
        for name in ("xdg-open", "kde-open5", "kde-open"):
            self.assertEqual(os.path.realpath(OPEN_URL), os.path.realpath(self.shim / name), name)
        self.assertEqual(str(self.launch_dir), (self.shim / "launch-dir").read_text().strip())

    def test_a_players_own_browser_stays(self):
        env = self.launch(BROWSER="firefox")
        self.assertEqual("firefox", env["BROWSER"])

    def test_no_shim_without_the_url_helper(self):
        env = self.launch(DD_OPEN_URL=str(self.tmp / "missing"))
        self.assertNotIn(str(self.shim), env["PATH"])
        self.assertEqual("unset", env["BROWSER"])

    def test_the_sup1_switch_off_leaves_path_and_browser_alone(self):
        env = self.launch(DD_APPIMAGE_URL_SHIM="0")
        self.assertNotIn(str(self.shim), env["PATH"])
        self.assertEqual("unset", env["BROWSER"])

    def test_the_shim_hands_https_to_android_under_any_name(self):
        self.launch()
        r = subprocess.run([str(self.shim / "kde-open5"), "https://example.com/login"], capture_output=True, text=True, timeout=30,
                           env=dict(os.environ, DD_LAUNCH_DIR=str(self.launch_dir)))
        self.assertEqual(0, r.returncode, r.stderr)
        reqs = list((self.launch_dir / "stores/req").glob("*.json"))
        self.assertEqual(1, len(reqs))
        self.assertIn("https://example.com/login", reqs[0].read_text())

    def test_other_urls_go_to_the_next_program_of_the_same_name(self):
        self.launch()
        real = self.tmp / "realbin"
        real.mkdir()
        for name in ("kde-open5", "xdg-open"):
            p = real / name
            p.write_text("#!/bin/sh\necho %s \"$@\" > %s/ran\n" % (name, self.tmp))
            p.chmod(0o755)
        r = subprocess.run([str(self.shim / "kde-open5"), "/root/file.txt"], capture_output=True, text=True, timeout=30,
                           env=dict(os.environ, PATH="%s:%s" % (self.shim, real), DD_LAUNCH_DIR=str(self.launch_dir)))
        self.assertEqual(0, r.returncode, r.stderr)
        self.assertEqual("kde-open5 /root/file.txt", (self.tmp / "ran").read_text().strip())


if __name__ == "__main__":
    unittest.main()
