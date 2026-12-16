"""A player log (a synthetic case; a POCO X8 Pro, Hob from the Epic store as a Steam shortcut, 3114322135): the store
launch (.droiddeck-launch.bat: the store's login, the game, the cloud saves) ran 81 s; inside it the game's own exe never started
('err:module:import_dll Library mfc110u.dll (which is needed by ...HobLauncher.exe) not found', 'Importing dlls ... failed, status
c0000135', in the game's Wine log under games/<stamp>-<id>-3114322135/steam-<64-bit id>.log). The start guard said nothing: past its
60 s the run was not judged at all, so the player got no exit diagnosis, no reason and no Steam-compat line, while a Steam game in the
same state gets all three. Now:
  - a store shortcut's run with no frame whose own lines say the game's exe never started is judged as a failed start whatever its
    length (the store's login and cloud saves make it long), with the same line, at-exit file and exit diagnostics as a Steam game;
  - the reason names the missing DLL and the Visual C++ runtime it belongs to, read from the game's own Wine log as well (the
    detailed game logs send Wine's lines there, not to session.log);
  - the missing DLL is written to <compat>/missing-dlls.json for the app's components step (which installs the matching runtime);
  - a store run past 60 s without such a line is left as before (not counted)."""
import contextlib
import json
from pathlib import Path
import sys
import unittest
from unittest import mock
import os

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_fallback import Base, finished, stamp  # noqa: E402
from test_steam_compat_respect import C, TOOL  # noqa: E402

SHORTCUT = "3114322135"
LOGGED = str((int(SHORTCUT) << 32) | 0x02000000)  # Steam logs a shortcut under its 64-bit game id
STORE = ("[%(when)s] AppID " + LOGGED + " adding PID %(pid)d as a tracked process \"/root/.local/share/Steam/linuxarm64/steam-launch-wrapper "
         "--oom-score-adjust 900 -- /root/.local/share/Steam/steamrtarm64/reaper SteamLaunch AppId=" + SHORTCUT + " -- "
         "'/root/.local/share/Steam/compatibilitytools.d/%(tool)s'/droiddeck-proton-wrap waitforexitandrun  "
         "\"/mnt/droiddeck-sd/Games/Epic/Hob/.droiddeck-launch.bat\"\"\n")
CHILD = "[%(when)s] AppID " + LOGGED + " adding PID %(pid)d as a tracked process\n"
GONE = "[%(when)s] AppID " + LOGGED + " no longer tracking PID %(pid)d, exit code %(code)d\n"
WINE_FAIL = [
    "======================",
    "Proton: 1763300000 DroidDeck-Proton-11-11.11",
    "======================",
    '116086.910:017c:0180:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\MSVCR110.dll" at 7B480000: builtin',
    '116086.978:017c:0180:err:module:import_dll Library mfc110u.dll (which is needed by L"Z:\\\\mnt\\\\droiddeck-sd\\\\Games\\\\Epic\\\\Hob\\\\HobLauncher.exe") not found',
    '116087.096:017c:0180:err:module:loader_init Importing dlls for L"Z:\\\\mnt\\\\droiddeck-sd\\\\Games\\\\Epic\\\\Hob\\\\HobLauncher.exe" failed, status c0000135',
    "pid 7296 != 7292, skipping destruction (fork without exec?)",
]


def store_text(pid=1000, start=0, length=81, code=0, tool=TOOL, children=(1001, 1002)):
    text = STORE % {"when": stamp(start), "pid": pid, "tool": tool}
    for child in children:
        text += CHILD % {"when": stamp(start), "pid": child}
    for child in reversed(children):
        text += GONE % {"when": stamp(start + length), "pid": child, "code": -1}
    return text + GONE % {"when": stamp(start + length), "pid": pid, "code": code}


class StoreShortcutExitTest(Base):
    def setUp(self):
        super().setUp()
        self.session = Path(self.tmp.name) / "2026-11-16-01-steam"
        self.session.mkdir()
        (self.session / "session.log").write_text("droiddeck-game-env: launch header: app %s | Proton DroidDeck-Proton 11-11.11 | exe "
                                                  ".droiddeck-launch.bat | launch options: none |\n" % SHORTCUT)
        patcher = mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(self.session)})
        patcher.start()
        self.addCleanup(patcher.stop)

    def game_log(self, lines, app=SHORTCUT, name=None):
        folder = self.session / "games" / ("20261116-133725-1ptbph7g-%s" % app)
        folder.mkdir(parents=True, exist_ok=True)
        (folder / (name or "steam-%s.log" % LOGGED)).write_text("\n".join(lines) + "\n")
        return folder

    def judge(self, text):
        run = finished(text)[0]
        with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
            self.helper.judge_run(run)
        return run

    def at_exit(self):
        return sorted((self.session / "exit-diag").glob("*-at-exit*.txt")) if (self.session / "exit-diag").is_dir() else []

    def test_the_tracker_sees_the_store_launch_under_the_shortcut_id(self):
        run = finished(store_text())[0]
        self.assertEqual((run["app"], run["exe"]), (SHORTCUT, ".droiddeck-launch.bat"))
        self.assertTrue(C["store_launch"](run))
        self.assertTrue(C["counts_as_run"](run))

    def test_a_store_run_whose_exe_never_started_is_judged_like_a_steam_game(self):
        self.seed()
        self.game_log(WINE_FAIL)
        self.judge(store_text(length=81))
        text = self.said.getvalue()
        self.assertIn("app %s" % SHORTCUT, text)
        self.assertIn("closed after 81 s on %s without showing a frame (1 in a row)" % TOOL, text)
        self.assertIn("A Visual C++ runtime DLL the game needs is missing: mfc110u.dll (needed by HobLauncher.exe; the Visual C++ 2012 "
                      "runtime)", text)
        self.assertIn(C["EXIT_DIAG_SAID"], text)
        self.assertEqual(self.read_state()["start_runs"][SHORTCUT][TOOL]["fails"], 1)
        files = self.at_exit()
        self.assertEqual([f.name for f in files], ["%s-1-at-exit.txt" % SHORTCUT])
        why = [line for line in files[0].read_text().splitlines() if line.startswith("Why: ")]
        self.assertTrue(any("mfc110u.dll" in line and "Visual C++ 2012" in line for line in why), why)

    def test_the_missing_dll_goes_to_the_components_step(self):
        self.seed()
        self.game_log(WINE_FAIL)
        self.judge(store_text(length=81))
        table = json.loads((self.state / "missing-dlls.json").read_text())
        self.assertEqual(table["version"], 1)
        entry = table["games"][SHORTCUT]
        self.assertEqual(entry["dlls"], ["mfc110u.dll"])
        self.assertEqual(entry["needed_by"], "HobLauncher.exe")

    def test_a_long_store_run_with_no_such_line_is_left_as_before(self):
        self.seed()
        self.game_log(["Proton: 1763300000 DroidDeck-Proton-11-11.11", "116086.9:017c:0180:fixme:ver:GetCurrentPackageId nothing"])
        self.judge(store_text(length=81))
        self.assertNotIn(SHORTCUT, self.read_state().get("start_runs", {}))
        self.assertNotIn("in a row", self.said.getvalue())
        self.assertFalse((self.state / "missing-dlls.json").exists())

    def test_a_short_steam_game_reads_its_reason_from_its_own_wine_log(self):
        # the detailed game logs (DD_GAME_LOGS=1) send Wine's lines to games/<stamp>-<id>-<app>/steam-<app>.log, not session.log
        self.seed()
        lines = [line.replace("Epic\\\\Hob\\\\HobLauncher.exe", "MadMax.exe").replace("mfc110u.dll", "MSVCP140.dll") for line in WINE_FAIL]
        self.game_log(lines, app="234140", name="steam-234140.log")
        self.end(length=12)
        text = self.said.getvalue()
        self.assertIn("(1 in a row)", text)
        self.assertIn("MSVCP140.dll", text)
        self.assertIn("the Visual C++ 2015-2022 runtime", text)

    def test_dll_families(self):
        family = C["vc_runtime_family"]
        for dll, label in (("mfc110u.dll", "Visual C++ 2012"), ("MSVCR110.dll", "Visual C++ 2012"), ("msvcp120.dll", "Visual C++ 2013"),
                           ("msvcp140.dll", "Visual C++ 2015-2022"), ("vcruntime140_1.dll", "Visual C++ 2015-2022"),
                           ("mfc140u.dll", "Visual C++ 2015-2022"), ("msvcr100.dll", "Visual C++ 2010"), ("mfc90.dll", "Visual C++ 2008"),
                           ("msvcr80.dll", "Visual C++ 2005"), ("vcomp120.dll", "Visual C++ 2013")):
            self.assertEqual(family(dll), label, dll)
        for dll in ("d3dx9_43.dll", "steam_api.dll", "msvcrt.dll", "ucrtbase.dll"):
            self.assertIsNone(family(dll), dll)


if __name__ == "__main__":
    unittest.main()
