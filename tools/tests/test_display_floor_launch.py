import os
import runpy
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
COMPAT = runpy.run_path(str(BIN / "steam-compatibility"))
GUEST_FLOOR = "/etc/droiddeck/display-mode-floor"
STORE_HEAD = "# display-mode-floor 1: <app id> <refused mode> <seen|assumed> <screen it was refused on> <epoch ms>"

# Stands in for droiddeck-game-env + Proton: notes when it started and the screen size the (fake) X server reports at that
# moment, the size Wine's explorer.exe takes its mode list from.
FAKE_GAME_ENV = """#!/bin/sh
printf '%s %s\\n' "$(date +%s%3N)" "$(cat "$SCREEN_FILE")" > "$STARTED_FILE"
exit 0
"""

FAKE_XDPYINFO = """#!/bin/sh
echo call >> "$XCALLS_FILE"
set -- $(cat "$SCREEN_FILE")
printf 'name of display:    :1\\nscreen #0:\\n  dimensions:    %sx%s pixels (185x116 millimeters)\\n' "$1" "$2"
"""


# Stands in for xprop on the guest's Xwayland servers: GAMESCOPE_XWAYLAND_SERVER_ID on a display's root from $XIDS_FILE ("<display
# number> <server id>" lines; none = 'not found.', as for a plain X server), and every -set goes to $XSET_FILE as
# "<display number> <atom> <value>", where the fake gamescope below picks it up.
FAKE_XPROP = """#!/bin/sh
echo "xprop $*" >> "$XCALLS_FILE"
disp=$DISPLAY; name=; value=; prop=
while [ $# -gt 0 ]; do
  case $1 in
    -display) disp=$2; shift 2 ;;
    -root) shift ;;
    -f) shift 3 ;;
    -set) name=$2; value=$3; shift 3 ;;
    *) prop=$1; shift ;;
  esac
done
n=${disp#:}
[ -e "$DD_X11_SOCKET_DIR/X$n" ] || { echo "xprop:  unable to open display '$disp'" >&2; exit 1; }
if [ -n "$name" ]; then printf '%s %s %s\\n' "$n" "$name" "$value" >> "$XSET_FILE"; exit 0; fi
id=$(awk -v n="$n" '$1 == n { print $2 }' "$XIDS_FILE" 2>/dev/null)
if [ -n "$id" ]; then echo "$prop(CARDINAL) = $id"; else echo "$prop:  not found."; fi
"""


class DisplayFloorLaunchTest(unittest.TestCase):
    """A game refused its fullscreen mode on a small X screen before (a player log: TF2 640x480 at 800x360; S10+ Portal 640x480 at
    700x438) has a learned floor; the app lifts the output when it sees the game's Steam process, but on the S10+ Wine's explorer.exe
    took its mode list ~0.6 s before that resize, so the game was refused again. The guest launch path must hold Proton until the
    screen holds the floor (the app's lift), and must not wait or change anything for a game without one."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.home = Path(self.tmp.name)
        self.steam = self.home / "Steam"
        self.depot = self.steam / "steamapps/common" / COMPAT["SOURCES"][0]
        (self.depot / "files/bin-arm64").mkdir(parents=True)
        (self.depot / "version").write_text("1790245028 experimental-11.0-20260924-arm64\n")
        (self.depot / "proton").write_text("#!/bin/sh\nexit 9\n")
        (self.depot / "proton").chmod(0o755)
        fake = self.home / "fakebin"
        fake.mkdir()
        (fake / "xdpyinfo").write_text(FAKE_XDPYINFO)
        (fake / "xdpyinfo").chmod(0o755)
        (fake / "xprop").write_text(FAKE_XPROP)
        (fake / "xprop").chmod(0o755)
        self.sockets = self.home / "X11-unix"
        self.sockets.mkdir()
        for n in (0, 1):
            (self.sockets / ("X%d" % n)).write_text("")
        self.xids = self.home / "xids"
        self.xset = self.home / "xset"
        self.fakebin = fake
        self.game_env = self.home / "droiddeck-game-env"
        self.game_env.write_text(FAKE_GAME_ENV)
        self.game_env.chmod(0o755)
        self.floor = self.home / "guest-etc/display-mode-floor"
        self.floor.parent.mkdir()
        self.screen = self.home / "screen"
        self.screen.write_text("700 438\n")
        self.started = self.home / "started"
        self.xcalls = self.home / "xcalls"
        tools = self.steam / "compatibilitytools.d"
        COMPAT["build_tool"](str(tools / COMPAT["TOOL"]), str(self.depot))
        self.launcher = tools / COMPAT["TOOL"] / COMPAT["LAUNCHER"]
        self.launcher.write_text(self.fixed(self.launcher.read_text()))
        self.wrapper = self.depot / COMPAT["EXTRA_WRAPPER"]
        self.wrapper.write_text(self.fixed(COMPAT["extra_wrapper_sh"]("proton")))
        self.wrapper.chmod(0o755)

    def tearDown(self):
        self.tmp.cleanup()

    def fixed(self, text):
        return text.replace("/usr/local/bin/droiddeck-game-env", str(self.game_env)).replace(GUEST_FLOOR, str(self.floor))

    def env(self, app="400"):
        return {"PATH": str(self.fakebin) + os.pathsep + os.environ.get("PATH", os.defpath), "HOME": str(self.home),
                "STEAM_COMPAT_DATA_PATH": str(self.home / "compatdata" / app), "STEAM_COMPAT_CLIENT_INSTALL_PATH": str(self.steam),
                "SteamAppId": app, "DISPLAY": ":1", "SCREEN_FILE": str(self.screen), "STARTED_FILE": str(self.started),
                "XCALLS_FILE": str(self.xcalls), "XIDS_FILE": str(self.xids), "XSET_FILE": str(self.xset),
                "DD_X11_SOCKET_DIR": str(self.sockets)}

    def learned(self, *lines):
        self.floor.write_text("\n".join((STORE_HEAD,) + lines) + "\n")

    def app_lifts_after(self, seconds, size="768 480"):
        def lift():
            time.sleep(seconds)
            self.screen.write_text(size + "\n")
        t = threading.Thread(target=lift, daemon=True)
        t.start()
        return t

    def gamescope(self, delay=0.2, game_server=1):
        """gamescope as on the S10+: two Xwayland servers (Steam's :0 = server 0, the game's :1 = server 1). It reads
        GAMESCOPE_XWAYLAND_MODE_CONTROL [server, W, H, superres] from server 0's root only (Steam writes it there) and sets that
        server's mode; an output resize would reach server 0 only (steamcompmgr.cpp:10901-10906), so the game's :1 changes only
        through this. Returns a stop function."""
        self.xids.write_text("0 0\n1 %d\n" % game_server)
        stop = threading.Event()

        def run():
            seen = 0
            while not stop.is_set():
                lines = self.xset.read_text().splitlines() if self.xset.exists() else []
                for line in lines[seen:]:
                    disp, atom, value = line.split(" ", 2)
                    parts = value.split(",")
                    if disp == "0" and atom == "GAMESCOPE_XWAYLAND_MODE_CONTROL" and len(parts) == 4 and parts[0] == "1":
                        time.sleep(delay)
                        self.screen.write_text("%s %s\n" % (parts[1], parts[2]))
                seen = len(lines)
                time.sleep(0.02)
        threading.Thread(target=run, daemon=True).start()
        return stop.set

    def mode_control_writes(self):
        return self.xset.read_text().splitlines() if self.xset.exists() else []

    def launch(self, script, verb="waitforexitandrun", app="400"):
        begin = time.time()
        result = subprocess.run([str(script), verb, "hl2.exe", "-fullscreen"], env=self.env(app), text=True,
                                capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        stamp, width, height = self.started.read_text().split()
        return result, (int(width), int(height)), int(stamp) / 1000.0 - begin

    def floor_lines(self, result):
        return [line for line in result.stderr.splitlines() if "display floor" in line]

    def test_proton_starts_only_once_the_screen_holds_the_learned_mode(self):
        self.learned("400 640x480 seen 700x438 1763000000000")
        for script in (self.launcher, self.wrapper):
            with self.subTest(script=script.name):
                self.screen.write_text("700 438\n")
                lifter = self.app_lifts_after(0.8)
                result, screen, after = self.launch(script)
                lifter.join()
                self.assertEqual(screen, (768, 480), "Proton (Wine's explorer.exe) must start on the lifted screen: %s" % result.stderr)
                self.assertGreaterEqual(after, 0.75)
                self.assertLess(after, 2.5, "it starts as soon as the screen holds the mode")
                lines = self.floor_lines(result)
                self.assertEqual(len(lines), 1, result.stderr)
                self.assertIn("app 400", lines[0])
                self.assertIn("640x480", lines[0])
                self.assertIn("768x480", lines[0])

    def test_a_game_without_a_floor_starts_at_once_and_nothing_is_asked(self):
        self.learned("440 640x480 seen 800x360 1763000000000")
        for script in (self.launcher, self.wrapper):
            for floor_file in (True, False):
                with self.subTest(script=script.name, floor_file=floor_file):
                    if not floor_file and self.floor.exists():
                        self.floor.unlink()
                    self.screen.write_text("700 438\n")
                    result, screen, after = self.launch(script)
                    self.assertEqual(screen, (700, 438), "no floor: the screen as chosen")
                    self.assertLess(after, 0.5, "no floor: no wait")
                    self.assertEqual(self.floor_lines(result), [], result.stderr)
                    self.assertFalse(self.xcalls.exists(), "no floor: the X server is not even asked")

    def test_a_screen_that_already_holds_the_mode_is_not_waited_for(self):
        self.learned("400 640x480 seen 700x438 1763000000000")
        self.screen.write_text("1600 720\n")
        result, screen, after = self.launch(self.launcher)
        self.assertEqual(screen, (1600, 720))
        self.assertLess(after, 0.5)

    def test_only_the_games_own_start_waits(self):
        self.learned("400 640x480 seen 700x438 1763000000000")
        result, screen, after = self.launch(self.launcher, verb="run")
        self.assertEqual(screen, (700, 438))
        self.assertLess(after, 0.5, "Steam's own 'run' helpers (install scripts) are not held")
        self.assertEqual(self.floor_lines(result), [])

    def test_no_lift_in_time_starts_proton_as_before_and_says_so(self):
        self.learned("400 640x480 seen 700x438 1763000000000")
        result, screen, after = self.launch(self.launcher)
        self.assertEqual(screen, (700, 438))
        self.assertGreaterEqual(after, 2.9, "it waits about 3 s")
        self.assertLess(after, 6.0, "and no longer")
        lines = self.floor_lines(result)
        self.assertEqual(len(lines), 1, result.stderr)
        self.assertIn("not in place", lines[0])
        self.assertIn("app 400", lines[0])

    def test_the_games_own_xwayland_server_is_resized_through_gamescope(self):
        # S10+ 11-18 (take 2): the app's output lift reached only Steam's server #0 ('#0: 768x480'), the game's server #1 kept
        # 700x438 and hl2 got -2 again. Without any app lift the launcher itself asks gamescope, on server 0's root, to give the
        # game's own server (its root's GAMESCOPE_XWAYLAND_SERVER_ID) the floor in the screen's shape, then starts Proton on it.
        self.learned("400 640x480 seen 700x438 1763000000000")
        for script in (self.launcher, self.wrapper):
            with self.subTest(script=script.name):
                self.screen.write_text("700 438\n")
                if self.xset.exists():
                    self.xset.unlink()
                stop = self.gamescope()
                try:
                    result, screen, after = self.launch(script)
                finally:
                    stop()
                self.assertEqual(self.mode_control_writes(), ["0 GAMESCOPE_XWAYLAND_MODE_CONTROL 1,768,480,1"], result.stderr)
                self.assertEqual(screen, (768, 480), "Proton must start on the game server's new size: %s" % result.stderr)
                self.assertLess(after, 1.5, "no wait for an app lift that cannot reach this server")
                lines = self.floor_lines(result)
                self.assertEqual(len(lines), 1, result.stderr)
                self.assertIn("app 400", lines[0])
                self.assertIn("Xwayland server 1", lines[0])
                self.assertIn("768x480", lines[0])

    def test_the_new_size_keeps_the_screens_shape_like_the_apps_lift(self):
        # a player log: 800x360 (follow/3) and TF2 640x480 -> 1068x480 (DisplayModeFloor.lift).
        self.learned("440 640x480 seen 800x360 1763000000000")
        self.screen.write_text("800 360\n")
        stop = self.gamescope()
        try:
            result, screen, after = self.launch(self.launcher, app="440")
        finally:
            stop()
        self.assertEqual(self.mode_control_writes(), ["0 GAMESCOPE_XWAYLAND_MODE_CONTROL 1,1068,480,1"], result.stderr)
        self.assertEqual(screen, (1068, 480))

    def test_a_gamescope_that_does_not_resize_starts_proton_as_before_and_says_so(self):
        self.learned("400 640x480 seen 700x438 1763000000000")
        self.xids.write_text("0 0\n1 1\n")
        result, screen, after = self.launch(self.launcher)
        self.assertEqual(len(self.mode_control_writes()), 1, result.stderr)
        self.assertEqual(screen, (700, 438))
        self.assertGreaterEqual(after, 2.9)
        self.assertLess(after, 6.0)
        lines = self.floor_lines(result)
        self.assertEqual(len(lines), 1, result.stderr)
        self.assertIn("not in place", lines[0])

    def test_no_gamescope_server_ids_writes_nothing(self):
        # a plain X server (no GAMESCOPE_XWAYLAND_SERVER_ID): nothing is written, the wait for the screen stays as before.
        self.learned("400 640x480 seen 700x438 1763000000000")
        lifter = self.app_lifts_after(0.8)
        result, screen, after = self.launch(self.launcher)
        lifter.join()
        self.assertEqual(self.mode_control_writes(), [])
        self.assertEqual(screen, (768, 480), result.stderr)

    def test_the_game_on_server_0_is_not_written(self):
        # the game shares Steam's server (one Xwayland): its screen follows the output, so nothing is written.
        self.learned("400 640x480 seen 700x438 1763000000000")
        self.xids.write_text("0 0\n1 0\n")
        lifter = self.app_lifts_after(0.8)
        result, screen, after = self.launch(self.launcher)
        lifter.join()
        self.assertEqual(self.mode_control_writes(), [])
        self.assertEqual(screen, (768, 480), result.stderr)

    def test_both_launchers_hold_proton_before_it_starts(self):
        for sh in (COMPAT["LAUNCHER_SH"], COMPAT["extra_wrapper_sh"]("proton")):
            self.assertIn(GUEST_FLOOR, sh)
            self.assertLess(sh.index('dd_display_floor\n'), sh.index('dd_store_launch "$@"\n'))


if __name__ == "__main__":
    unittest.main()
