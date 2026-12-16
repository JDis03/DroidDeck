"""Steam menus GPU trial on older Malis, the session script's part.

The app passes DD_VKBRIDGE_CEF_TRIAL=1 when an older Mali without a proof row and without a stored result for its driver starts
Steam. The script then notes in $DD_LAUNCH_DIR/menus-trial whether the GPU really drew the menus ('gpu' or 'skipped ...'),
appends 'crash' as soon as Steam's browser GPU process fails in this trial (Steam's own 'Disabled/CrashCount' line after a web
helper start of this session, never an older session's line), and, when the app's picture check found the menus blank
(menus-software-now), restarts Steam once with the menus in software, never under a running game.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

SESSION = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin/droiddeck-session"
LAUNCH = "Startup - webhelper launched\n"
CRASH = "Disabling GPU acceleration: Disabled/CrashCount 3\n"


def function(source, name):
    m = re.search(r'^%s\(\) \{\n.*?^\}\n' % re.escape(name), source, re.M | re.S)
    return m.group() if m else None


class SteamMenusTrialTest(unittest.TestCase):
    def setUp(self):
        self.source = SESSION.read_text()

    def crashed(self, root, start):
        f = function(self.source, "dd_cef_trial_crashed")
        self.assertIsNotNone(f, "droiddeck-session has no dd_cef_trial_crashed()")
        r = subprocess.run(["bash", "-c", f + '\ndd_cef_trial_crashed "$@"', "s", str(root), str(start)],
                           capture_output=True, text=True, timeout=10)
        return r.returncode == 0

    def launches(self, root):
        f = function(self.source, "dd_cef_launches")
        self.assertIsNotNone(f, "droiddeck-session has no dd_cef_launches()")
        return subprocess.run(["bash", "-c", f + '\ndd_cef_launches "$@"', "s", str(root)],
                              capture_output=True, text=True, timeout=10).stdout.strip()

    def test_only_a_crash_after_this_trials_web_helper_start_counts(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            self.assertEqual(self.launches(root), "0")
            self.assertFalse(self.crashed(root, 0))
            log = root / "logs/webhelper.txt"
            log.parent.mkdir()
            # an older GPU session failed; this trial's web helper has not started yet
            log.write_text(LAUNCH + CRASH + LAUNCH)
            start = self.launches(root)
            self.assertEqual(start, "2")
            self.assertFalse(self.crashed(root, start))
            # this trial's start drew without a failure
            log.write_text(log.read_text() + LAUNCH + "ok\n")
            self.assertFalse(self.crashed(root, start))
            # then its GPU process failed
            log.write_text(log.read_text() + CRASH)
            self.assertTrue(self.crashed(root, start))
            # Steam started its log again (fewer starts than at the trial's start): every line is this session's
            log.write_text(LAUNCH + CRASH)
            self.assertTrue(self.crashed(root, start))
            log.write_text(LAUNCH + "ok\n")
            self.assertFalse(self.crashed(root, start))

    def watch(self, launch, root, game_running, rounds=3):
        f = function(self.source, "dd_cef_trial_watch")
        self.assertIsNotNone(f, "droiddeck-session has no dd_cef_trial_watch()")
        helpers = "".join(function(self.source, n) for n in ("dd_cef_launches", "dd_cef_trial_crashed"))
        stubs = (
            'n=0\nnap() { n=$((n + 1)); [ "$n" -le %d ] || exit 0; }\n' % rounds +
            'steam_other_game_running() { return %d; }\n' % (0 if game_running else 1) +
            'steam_client=(steamstub)\nsteamstub() { echo "$*" >> "$DD_LAUNCH_DIR/steam-calls"; }\n'
        )
        return subprocess.run(["bash", "-c", helpers + f + stubs + 'dd_cef_trial_watch "$1"', "s", str(root)],
                              capture_output=True, text=True, timeout=20, env={"DD_LAUNCH_DIR": str(launch), "PATH": "/usr/bin:/bin"})

    def test_a_blank_verdict_restarts_steam_once_but_never_under_a_game(self):
        with tempfile.TemporaryDirectory() as d:
            launch, root = Path(d, "launch"), Path(d, "steam")
            launch.mkdir()
            root.mkdir()
            (launch / "menus-software-now").write_text("")
            out = self.watch(launch, root, game_running=False).stdout
            self.assertEqual((launch / "steam-calls").read_text(), "-shutdown\n")
            self.assertTrue((launch / "menus-restarting").exists())
            self.assertIn("restarting Steam with them in software", out)
        with tempfile.TemporaryDirectory() as d:
            launch, root = Path(d, "launch"), Path(d, "steam")
            launch.mkdir()
            root.mkdir()
            (launch / "menus-software-now").write_text("")
            out = self.watch(launch, root, game_running=True).stdout
            self.assertFalse((launch / "steam-calls").exists())
            self.assertFalse((launch / "menus-restarting").exists())
            self.assertIn("a game is running", out)

    def test_a_crash_is_written_once(self):
        with tempfile.TemporaryDirectory() as d:
            launch, root = Path(d, "launch"), Path(d, "steam")
            launch.mkdir()
            (root / "logs").mkdir(parents=True)
            (launch / "menus-trial").write_text("key k\ngpu\n")
            # the web helper starts and fails after the watcher began (its first look counts the starts)
            f = function(self.source, "dd_cef_trial_watch")
            self.assertIsNotNone(f)
            helpers = "".join(function(self.source, n) for n in ("dd_cef_launches", "dd_cef_trial_crashed"))
            stubs = ('n=0\nnap() { n=$((n + 1)); [ "$n" = 1 ] && printf "%s" "$LOG" >> "$1/logs/webhelper.txt"; '
                     '[ "$n" -le 4 ] || exit 0; }\n'.replace("$1", str(root)) +
                     'steam_other_game_running() { return 1; }\nsteam_client=(true)\n')
            r = subprocess.run(["bash", "-c", helpers + f + stubs + 'dd_cef_trial_watch "$1"', "s", str(root)],
                               capture_output=True, text=True, timeout=20,
                               env={"DD_LAUNCH_DIR": str(launch), "PATH": "/usr/bin:/bin", "LOG": LAUNCH + CRASH})
            self.assertEqual((launch / "menus-trial").read_text(), "key k\ngpu\ncrash\n")
            self.assertIn("the browser's GPU process crashed", r.stdout)

    def test_the_session_wires_the_trial(self):
        s = self.source
        self.assertIn('"${DD_VKBRIDGE_CEF_TRIAL:-0}" = 1', s)
        self.assertIn('echo gpu >>"$DD_LAUNCH_DIR/menus-trial"', s)
        self.assertIn('dd_cef_trial_watch "$steam_root" &', s)
        # the run loop: the blank verdict switches the flags; only our own restart starts the client again
        loop = s[s.index('if [ -e "$STEAMOS_STEAM_SHUTDOWN_SENTINEL" ]; then\n        rm -f'):]
        block = loop[:loop.index('if [ -e "$STEAMOS_STEAM_REBOOT_SENTINEL" ]')]
        self.assertIn('menus-software-now', block)
        self.assertIn('_dd_cef=(-cef-disable-gpu -cef-disable-gpu-compositing)', block)
        self.assertIn('menus-restarting', block)


if __name__ == "__main__":
    unittest.main()
