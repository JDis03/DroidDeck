"""H91, part 4: with Android's child-process limit on, droiddeck-desktop leaves the idle KDE
daemons out for the session (Hidden=true autostart overrides first in XDG_CONFIG_DIRS); with it off, nothing changes."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "linuxfs/desktop/droiddeck-desktop"
# Names as in the Kubuntu pack's /etc/xdg/autostart (listed on a Galaxy A17). KDE Connect is not hidden: the panel's
# applet starts kdeconnectd over D-Bus regardless (A17 run 3), so hiding its autostart would change nothing.
NAMES = ["org.kde.discover.notifier.desktop", "kup-daemon.desktop"]
# What must never be hidden: the panel, compositor, file manager, terminal, applets, admin prompts, accessibility.
KEPT = ["kdeconnect", "plasmashell", "kwin", "dolphin", "konsole", "plasma-nm", "plasma-pa", "powerdevil", "polkit", "kaccess",
        "xembedsniproxy", "gmenudbusmenuproxy", "kglobalaccel", "xdg-desktop-portal", "droiddeck-clipboard"]


def function_text():
    source = SCRIPT.read_text()
    match = re.search(r"^droiddeck_child_limit_trim\(\) \{\n.*?^\}\n", source, re.S | re.M)
    assert match, "droiddeck_child_limit_trim not found"
    return match.group(0)


class DesktopChildLimitTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "home").mkdir()

    def run_trim(self, limit=None, xdg=None, kuprc=None):
        env = {"PATH": "/usr/bin:/bin", "HOME": str(self.root / "home"), "DD_TRIM_DIR": str(self.root / "xdg")}
        if limit is not None:
            env["DD_CHILD_LIMIT"] = limit
        if xdg is not None:
            env["XDG_CONFIG_DIRS"] = xdg
        if kuprc is not None:
            (self.root / "home/.config").mkdir(parents=True)
            (self.root / "home/.config/kuprc").write_text(kuprc)
        code = function_text() + "\ndroiddeck_child_limit_trim\necho \"XDG=${XDG_CONFIG_DIRS-<unset>}\"\n"
        out = subprocess.run(["bash", "-c", code], env=env, capture_output=True, text=True, check=True).stdout
        return out.split("XDG=", 1)[1].strip(), out

    def hidden(self):
        d = self.root / "xdg/autostart"
        return sorted(p.name for p in d.iterdir()) if d.is_dir() else []

    def test_limit_off_changes_nothing(self):
        for limit in (None, "", "0"):
            xdg, out = self.run_trim(limit)
            self.assertEqual(xdg, "<unset>")
            self.assertEqual(self.hidden(), [])
            self.assertNotIn("child-process limit", out)
        xdg, _ = self.run_trim(None, xdg="/etc/xdg/xdg-plasma:/etc/xdg")
        self.assertEqual(xdg, "/etc/xdg/xdg-plasma:/etc/xdg")

    def test_limit_on_hides_the_idle_daemons_first_in_the_config_dirs(self):
        xdg, out = self.run_trim("1")
        self.assertEqual(xdg, str(self.root / "xdg") + ":/etc/xdg")
        self.assertEqual(self.hidden(), sorted(NAMES))
        for name in NAMES:
            text = (self.root / "xdg/autostart" / name).read_text()
            self.assertIn("Hidden=true", text)
            self.assertTrue(text.startswith("[Desktop Entry]\n"))
        self.assertIn("child-process limit on", out)

    def test_existing_config_dirs_are_kept_after_ours_once(self):
        xdg, _ = self.run_trim("1", xdg="/etc/xdg/xdg-plasma:/etc/xdg")
        self.assertEqual(xdg, str(self.root / "xdg") + ":/etc/xdg/xdg-plasma:/etc/xdg")
        xdg, _ = self.run_trim("1", xdg=str(self.root / "xdg") + ":/etc/xdg")
        self.assertEqual(xdg, str(self.root / "xdg") + ":/etc/xdg")

    def test_kup_stays_when_the_player_set_up_backups(self):
        self.run_trim("1", kuprc="[Kup settings]\nBackups enabled=true\n")
        self.assertNotIn("kup-daemon.desktop", self.hidden())

    def test_nothing_the_player_sees_is_hidden(self):
        self.run_trim("1")
        for name in self.hidden():
            for kept in KEPT:
                self.assertNotIn(kept, name)

    def test_the_desktop_runs_it_before_plasma(self):
        source = SCRIPT.read_text()
        self.assertLess(source.index("\ndroiddeck_child_limit_trim\n"), source.index("dbus-run-session -- startplasma-wayland"))


if __name__ == "__main__":
    unittest.main()
