"""RE3-REPRO (log T017, Resident Evil 3 started without the Steam client: closed ~10 s in without a frame, 3 in a row; S10+ repro
2026-11-09 run session 2026-11-09-11-resident-evil-3, log T046): the game's Steamworks found no Steam client and asked Steam to
start it ('C:\\Program Files (x86)\\Steam\\steam.exe steam://run/952060//', a new process), then ended itself. In a launch
without the client nothing answers that request: the two steam.exe processes stayed, the screen stayed black and the start was
never judged (365 s); in log T017 the start was counted against Proton (3 in a row) and the Why named nothing.

droiddeck-proton-run (launches without the client only) now sees the request in this prefix's processes once the game's own
processes are gone, says so, ends only those request processes, does not count the start against Proton (no move, no exit
diagnostics armed), writes the at-exit file with that Why and tells the app (compat-notice needs_steam). The same
'Program Files (x86)\\Steam\\steam.exe' load in a NORMAL Steam session is a steam:// link the client answers (BO3, Ultra
11-02): it is never read as a reason there.

Every /proc read in these tests is a fake /proc (DD_PROC_ROOT) that holds only this test's own child processes."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C, EXT, TOOL  # noqa: E402
import test_steam_compat_shortcuts as shortcuts  # noqa: E402

SHORTCUT = shortcuts.SHORTCUT

# S10+ run B (RE3 Steam build, 'Start without Steam'), session.log:414/419/476/492 (Wine pids: 0020 Proton's steam.exe helper,
# 013c re3.exe, 014c the request's steam.exe).
RUN_B_LINES = [
    "droiddeck-proton-run: /root/.local/share/Steam/steamapps/common/RE3/re3.exe with droiddeck-proton-arm64 (Steam's choice for "
    "this title), steam prefix /root/.local/share/Steam/steamapps/compatdata/952060, without the Steam client",
    '533245.362:0020:0024:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\steam.exe" at 0000000140000000: builtin',
    "533246.223:0020:0024:err:steamclient:steamclient_init_registry Failed to connect to Steam",
    '533246.565:013c:0140:trace:loaddll:build_module Loaded L"S:\\\\steamapps\\\\common\\\\RE3\\\\re3.exe" at 0000000140000000: native',
    '533246.854:013c:0140:trace:loaddll:build_module Loaded L"C:\\\\Program Files (x86)\\\\Steam\\\\steamclient64.dll" at '
    '0000006FF7360000: native',
    '533247.172:014c:0150:trace:loaddll:build_module Loaded L"C:\\\\Program Files (x86)\\\\Steam\\\\steam.exe" at 00400000: builtin',
]
# S10+ run A (the same game through the running client): steamclient64 loads, no request process, no 'Failed to connect'.
RUN_A_LINES = [
    '532999.877:013c:0140:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\lsteamclient.dll" at 0000006FF70B0000: builtin',
    '532999.892:013c:0140:trace:loaddll:build_module Loaded L"C:\\\\Program Files (x86)\\\\Steam\\\\steamclient64.dll" at '
    '0000006FF7360000: native',
]
# a player log session.log (the player's own lines; his build logged no Wine lines): nothing in them names the request.
GT9X_LINES = [
    "droiddeck-proton-run: /root/Storage/Download/RE3/re3.exe with droiddeck-proton-arm64 (Steam's choice for this title), "
    "shortcut prefix /root/.local/share/Steam/steamapps/compatdata/2426315322, without the Steam client",
    "droiddeck-game-env: RE Engine: FEX main TSO and half barriers kept on (it hangs without)",
    "Failed to read /etc/machine-id, error Cannot allocate memory.",
]
# a player log (test47, POCO X6 Pro): RE3 as an added game with Start without Steam on; exit-diag/steam-10420944957807263744.log
# :1263-1268 the game folder's steam_api64 + Proton's lsteamclient, :1311-1312 the Steam API's own words, then ExitProcess(1). No
# steam:// request process: the old verdict missed it (session.log:119 '4 in a row', at-exit Why empty).
SAPI_LINES = [
    '290855.937:0158:015c:trace:loaddll:build_module Loaded L"Z:\\\\root\\\\Storage\\\\Download\\\\RE3\\\\steam_api64.dll" at '
    '0000006FF0090000: native',
    '290856.145:0158:015c:warn:debugstr:OutputDebugStringA "[S_API FAIL] SteamAPI_Init() failed; create pipe failed."',
    '290856.145:0158:015c:warn:seh:dispatch_exception "[S_API FAIL] SteamAPI_Init() failed; create pipe failed."',
]
PFX = "/root/.local/share/Steam/steamapps/compatdata/952060/pfx/"


def fake_proc(root, entries):
    """entries: {pid: (argv list, WINEPREFIX or None)} -> a /proc with cmdline/environ/comm files."""
    for pid, (argv, prefix) in entries.items():
        folder = Path(root) / str(pid)
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "cmdline").write_bytes(b"".join(a.encode() + b"\0" for a in argv) + b"\0" * 8)
        env = [b"PATH=/usr/bin"] + ([("WINEPREFIX=%s" % prefix).encode()] if prefix else [])
        (folder / "environ").write_bytes(b"\0".join(env) + b"\0")
        (folder / "comm").write_text(argv[0].replace("\\", "/").rsplit("/", 1)[-1][:15] + "\n")


class ScanTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.proc = os.path.join(self.tmp.name, "proc")

    def scan(self, exe="re3.exe", prefix=PFX):
        return C["steam_link_scan"](self.proc, prefix, exe)

    def test_run_b_after_the_game_ended_is_a_request_nobody_answers(self):
        fake_proc(self.proc, {
            13314: (["c:\\windows\\system32\\steam.exe", "/root/.local/share/Steam/steamapps/common/RE3/re3.exe"], PFX),
            13324: (["C:\\windows\\system32\\winedevice.exe"], PFX),
            13433: (["C:\\Program Files (x86)\\Steam\\steam.exe", "steam://run/952060//"], PFX),
            13438: (["C:\\Program Files (x86)\\Steam\\steam.exe", "steam://run/952060//"], PFX),
        })
        links, game_alive = self.scan()
        self.assertEqual(sorted(links), [(13433, "steam://run/952060//"), (13438, "steam://run/952060//")])
        self.assertFalse(game_alive)

    def test_while_the_game_runs_a_request_is_left_alone(self):
        fake_proc(self.proc, {
            13433: (["C:\\Program Files (x86)\\Steam\\steam.exe", "steam://run/952060//"], PFX),
            13655: (["S:\\steamapps\\common\\RE3\\re3.exe"], PFX),
        })
        links, game_alive = self.scan()
        self.assertEqual(links, [(13433, "steam://run/952060//")])
        self.assertTrue(game_alive)

    def test_another_game_exe_of_the_prefix_counts_as_the_game(self):
        fake_proc(self.proc, {
            13433: (["C:\\Program Files (x86)\\Steam\\steam.exe", "steam://rungameid/952060"], PFX),
            13700: (["S:\\steamapps\\common\\RE3\\re3_launcher.exe"], PFX),
        })
        self.assertTrue(self.scan()[1])

    def test_other_prefixes_and_other_links_are_not_this_launchs(self):
        fake_proc(self.proc, {
            13433: (["C:\\Program Files (x86)\\Steam\\steam.exe", "steam://run/952060//"], "/root/other/pfx/"),
            13434: (["C:\\Program Files (x86)\\Steam\\steam.exe", "steam://store/952060"], PFX),
            13435: (["/usr/bin/python3", "steam://run/1/"], PFX),
        })
        self.assertEqual(self.scan(), ([], False))

    def test_a_missing_proc_is_nothing(self):
        self.assertEqual(self.scan(), ([], False))


class LogTest(unittest.TestCase):
    def test_the_request_process_in_a_no_client_launch_is_seen_in_its_lines(self):
        self.assertTrue(C["steam_link_in_log"](RUN_B_LINES))
        self.assertFalse(C["steam_link_in_log"](RUN_A_LINES))
        self.assertFalse(C["steam_link_in_log"](GT9X_LINES))

    def test_the_line_proton_run_writes_is_the_first_why(self):
        line = ("droiddeck-proton-run: 952060 (Resident Evil 3): %s (steam://run/952060//) and closed; this launch has no Steam "
                "client" % C["STEAM_LINK_SAID"])
        reasons = C["exit_reasons"](RUN_B_LINES + [line])
        self.assertTrue(reasons)
        self.assertIn("needs the Steam client", reasons[0][0])
        self.assertIn("steam://run/952060//", reasons[0][0])
        self.assertFalse(reasons[0][2])  # the exe started

    def test_the_steam_apis_failure_is_seen_in_its_lines(self):
        self.assertEqual(C["steam_api_fail_in_log"](SAPI_LINES), "SteamAPI_Init() failed; create pipe failed")
        self.assertIsNone(C["steam_api_fail_in_log"](RUN_A_LINES + GT9X_LINES))

    def test_proton_runs_steam_api_verdict_is_the_first_why(self):
        line = ("droiddeck-proton-run: 2426315322 (RE3): %s (SteamAPI_Init() failed; create pipe failed) and closed; this launch "
                "has no Steam client" % C["STEAM_API_SAID"])
        reasons = C["exit_reasons"](SAPI_LINES + [line])
        self.assertIn("needs the Steam client", reasons[0][0])
        self.assertIn("SteamAPI_Init() failed; create pipe failed", reasons[0][0])
        self.assertEqual(sum("Steam" in plain for plain, _, _ in reasons), 1)  # named once, not again from the bare line

    def test_a_bare_steam_api_failure_is_named(self):
        # in a Steam session the client runs: the game's Steam API still could not use it (not signed in, not owned)
        reasons = C["exit_reasons"](SAPI_LINES)
        self.assertTrue(reasons)
        self.assertIn("Steam API", reasons[0][0])
        self.assertIn("SteamAPI_Init() failed; create pipe failed", reasons[0][0])

    def test_an_added_games_proton_log_is_read_under_its_64_bit_game_id(self):
        # a player log: Proton named the diagnostic launch's log after SteamGameId, steam-10420944957807263744.log = 2426315322 << 32 |
        # 0x02000000, not steam-2426315322.log; the guard looked only for the latter, so the at-exit Why read none of Wine's lines.
        with tempfile.TemporaryDirectory() as tmp:
            diag = Path(tmp) / "exit-diag"
            diag.mkdir()
            text = "======================\nProton: 1793688555 GE-Proton11-12\n" + "\n".join(SAPI_LINES) + "\n"
            (diag / "steam-10420944957807263744.log").write_text(text)
            lines = C["diag_proton_lines"]("2426315322", tmp)
            self.assertIn(SAPI_LINES[1], lines)
            self.assertEqual(C["steam_api_fail_in_log"](lines), "SteamAPI_Init() failed; create pipe failed")
            (diag / "steam-952060.log").write_text(text)
            self.assertIn(SAPI_LINES[1], C["diag_proton_lines"]("952060", tmp))  # a Steam game: its own id, as before
            self.assertEqual(C["diag_proton_lines"]("952061", tmp), [])

    def test_in_a_steam_session_the_same_load_is_no_reason(self):
        # BO3 (Ultra 11-02, steam-311210.log:4697): a steam:// link inside a Steam session; no proton-run line
        reasons = C["exit_reasons"](RUN_A_LINES + [RUN_B_LINES[-1]])
        self.assertFalse(any("Steam client" in plain for plain, _, _ in reasons))


class NoClientLaunchTest(shortcuts.ProtonRunTest):
    """log T017's launch shape (--app 2426315322 --dir RE3 -- re3.exe) with a stand-in tool that does what Proton did on the S10+:
    the game is gone, a request process 'steam.exe steam://run/952060//' stays, and the tool waits for it."""

    def setUp(self):
        super().setUp()
        self.proc = Path(self.tmp.name) / "proc"
        self.proc.mkdir()
        self.log = Path(self.tmp.name) / "session.log"
        self.log.write_text("== droiddeck-session run\n")
        self.debug = Path(self.tmp.name) / "debug"
        self.debug.mkdir()
        for folder in (self.steam / "compatibilitytools.d" / TOOL,):
            script = folder / "run"
            script.write_text(
                "#!/bin/bash\n"
                "echo \"$(basename \"$(dirname \"$0\")\") $1\" >> %s\n"
                "[ -z \"$LOADDLL\" ] || printf '%%s\\n' '%s' >> \"$DD_LOG\"\n"
                "[ -z \"$SAPI\" ] || { printf '%%s\\n' '%s' >> \"$DD_LOG\"; exit 1; }\n"
                "[ -z \"$LINK\" ] && exit 0\n"
                "sleep 30 &\n"
                "pid=$!\n"
                "mkdir -p \"$DD_PROC_ROOT/$pid\"\n"
                "printf 'C:\\\\Program Files (x86)\\\\Steam\\\\steam.exe\\0steam://run/952060//\\0' > \"$DD_PROC_ROOT/$pid/cmdline\"\n"
                "printf 'WINEPREFIX=%%s/pfx/\\0' \"$STEAM_COMPAT_DATA_PATH\" > \"$DD_PROC_ROOT/$pid/environ\"\n"
                "echo $pid > \"$LINK\"\n"
                "wait $pid\n"
                "exit 0\n" % (self.calls, RUN_B_LINES[-1], SAPI_LINES[1]))
            script.chmod(0o755)
        self.write_state(default=TOOL, tools=self.catalog, own_proton=True, own_builds=[EXT], auto={SHORTCUT: TOOL})
        self.write_config({"0": TOOL, SHORTCUT: TOOL})
        self.prefix(SHORTCUT, "11.0-100")

    def run_launch(self, link=True, loaddll=False, sapi=False):
        marker = Path(self.tmp.name) / "link-pid"
        extra = {"DD_PROC_ROOT": str(self.proc), "DD_LOG": str(self.log), "DD_DEBUG_DIR": str(self.debug),
                 "LINK": str(marker) if link else "", "LOADDLL": "1" if loaddll else "",
                 "SAPI": "1" if sapi else ""}
        started = time.monotonic()
        code, out = self.start_game(extra=extra)
        if marker.exists():
            pid = int(marker.read_text())
            self.addCleanup(lambda: os.path.exists("/proc/%d" % pid) and os.kill(pid, 9))
        return code, out, time.monotonic() - started

    def at_exit(self):
        files = sorted((self.debug / "exit-diag").glob("%s-*-at-exit*.txt" % SHORTCUT)) if (self.debug / "exit-diag").is_dir() else []
        return files[-1].read_text() if files else ""

    def test_the_request_ends_the_launch_in_seconds_and_names_why(self):
        code, out, took = self.run_launch()
        self.assertLess(took, 15)  # the request process sleeps 30 s: only the watcher ends it
        self.assertIn("%s (steam://run/952060//)" % C["STEAM_LINK_SAID"], out)
        self.assertNotIn("from the next launch", out)
        self.assertNotIn(SHORTCUT, self.read_state().get("start_runs", {}))
        self.assertNotIn(SHORTCUT, self.read_state().get("fallbacks", {}))
        self.assertEqual(self.notice()["kind"], "needs_steam")
        self.assertEqual(self.notice()["title"], "Resident Evil 3")
        self.assertIn("Why: The game needs the Steam client", self.at_exit())
        self.assertFalse((self.state / "exit-diag" / SHORTCUT).exists())

    def test_three_such_starts_never_move_the_title_off_proton(self):
        for _ in range(3):
            self.run_launch()
        self.assertEqual(self.started(), ["%s waitforexitandrun" % TOOL] * 3)
        self.assertNotIn("fallbacks", self.read_state())

    def test_a_request_seen_only_in_wines_lines_gives_the_same_verdict(self):
        code, out, took = self.run_launch(link=False, loaddll=True)
        self.assertIn(C["STEAM_LINK_SAID"], out)
        self.assertNotIn(SHORTCUT, self.read_state().get("start_runs", {}))
        self.assertEqual(self.notice()["kind"], "needs_steam")

    def test_a_steam_api_failure_is_a_start_that_needs_steam(self):
        # a player log: no request process, the game's Steam API said it found no client and the game ended itself (exit 1)
        for _ in range(3):
            code, out, took = self.run_launch(link=False, sapi=True)
        self.assertIn("%s (SteamAPI_Init() failed; create pipe failed)" % C["STEAM_API_SAID"], out)
        self.assertNotIn("in a row", out)
        self.assertNotIn(SHORTCUT, self.read_state().get("start_runs", {}))
        self.assertNotIn("fallbacks", self.read_state())
        self.assertEqual(self.notice()["kind"], "needs_steam")
        self.assertIn("Why: The game needs the Steam client", self.at_exit())
        self.assertIn("SteamAPI_Init() failed", self.at_exit())

    def test_a_start_without_the_request_is_counted_as_before(self):
        code, out, took = self.run_launch(link=False)
        self.assertNotIn(C["STEAM_LINK_SAID"], out)
        self.assertIn("without showing a frame (1 in a row)", out)
        self.assertEqual(self.read_state()["start_runs"][SHORTCUT][TOOL]["fails"], 1)


# only this class's own tests: ProtonRunTest's run in its own file with its own stand-in tool
for _name in dir(shortcuts.ProtonRunTest):
    if _name.startswith("test") and _name not in NoClientLaunchTest.__dict__:
        setattr(NoClientLaunchTest, _name, None)


if __name__ == "__main__":
    unittest.main()
