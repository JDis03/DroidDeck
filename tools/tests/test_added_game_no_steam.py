"""Ledger 347 (log T015, a player, POCO X6 Pro; same family log T012): a game ADDED from a folder (a non-Steam shortcut, not in the
player's Steam library) started without the Steam client (droiddeck-proton-run --app) never ran, while the same folder runs in
other Windows-on-Android apps on the same phone. Proton's Steam bridge stood in front of the game's own files:

1. Proton Experimental ARM64 (01-re3 session.log:397-402): Proton's run() always starts its C:\\windows\\system32\\steam.exe helper,
   the helper loads lsteamclient.dll, lsteamclient finds no native steamclient (no client) and asserts -> exit 3 before re3.exe.
2. GE-Proton11-12 (03-steam exit-diag steam-1042...log:4665-4747): re3.exe's own steamclient64.dll loads with lsteamclient.dll beside
   it (Proton's ntdll redirects ANY steamclient(64).dll to its bridge), then the game's steam_api64.dll loads the steamclient named by
   HKCU\\Software\\Valve\\Steam\\ActiveProcess\\SteamClientDll64 - C:\\Program Files (x86)\\Steam\\steamclient64.dll, which every Proton
   prefix gets from Proton's wine.inf - the bridge again: '[S_API FAIL] SteamAPI_Init() failed; create pipe failed', exit 1.

Host proof on Proton Experimental with no client: WINEDLLOVERRIDES lsteamclient=d makes the helper say
'Failed to load lsteamclient module, skipping initialization' and start the program, and keeps lsteamclient away from a game
folder's own steamclient64.dll; PROTON_DISABLE_LSTEAMCLIENT=1 alone does not stop the helper's assert.

So for an added game started without the client droiddeck-game-env keeps the bridge out (lsteamclient=d,
PROTON_DISABLE_LSTEAMCLIENT=1) and, when the game ships its own Steam files, takes the ActiveProcess key out of that game's own
prefix (what a Windows PC without Steam has; another launcher's wine.inf has no such key). A prefix Proton would create or upgrade in this
launch is prepared first with Proton's own setup (getcompatpath), so wine.inf cannot put the key back under the game.

Ledger 342 (log T016, a player's added Tomb Raider, 11-12): a game folder's own copy of a loader DLL (winmm, version, dinput8,
winhttp, dsound) is loaded native-first, as Windows' DLL search order does, for added games and for a Steam game whose last start
closed without a frame; Steam games that work are not touched, and the player's own override for that DLL wins.

All Proton here is a stand-in script that records the environment and the prefix the game would see."""
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
GAME_ENV = BIN / "droiddeck-game-env"
SHORTCUT = "2426315322"  # a player's RE3 shortcut id (session.log:3)
STEAM_RE3 = "952060"

# a player's own lines (a player log), the two failure shapes this fixes.
PLAYER_EXPERIMENTAL = [
    '312275.392:0020:0024:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\steam.exe" at 0000000140000000: builtin',
    '312277.541:0020:0024:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\lsteamclient.dll" at 0000006FFAB30000: '
    'builtin',
    "312277.548:0020:0024:err:steamclient:steamclient_init unable to load native steamclient library",
    '312277.548:0020:0024:err:msvcrt:_wassert (L"!status",L"..\\\\src-lsteamclient\\\\steamclient_main.c",375)',
]
PLAYER_GE = [
    '312892.665:01c4:01c8:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\lsteamclient.dll" at 0000006FEF330000: '
    'builtin',
    '312892.667:01c4:01c8:trace:loaddll:build_module Loaded L"Z:\\\\root\\\\Storage\\\\Download\\\\RE3\\\\steamclient64.dll" at '
    '0000006FEF5E0000: native',
    '312892.668:01c4:01c8:trace:loaddll:build_module Loaded L"Z:\\\\root\\\\Storage\\\\Download\\\\RE3\\\\steam_api64.dll" at '
    '0000006FF0080000: native',
    '312892.774:01c4:01c8:trace:loaddll:build_module Loaded L"C:\\\\Program Files (x86)\\\\Steam\\\\steamclient64.dll" at '
    '0000006FED930000: native',
    '312892.927:01c4:01c8:warn:debugstr:OutputDebugStringA "[S_API FAIL] SteamAPI_Init() failed; create pipe failed."',
]

# Proton's default prefix user.reg around the key (default_pfx/user.reg:651-662).
USER_REG = """WINE REGISTRY Version 2
;; All keys relative to \\\\User\\\\S-1-5-21-0-0-0-1000

#arch=win64

[Software\\\\Valve\\\\Steam] 1793987668
#time=1dd6e17de6b5f60
"SteamExe"="C:\\\\Program Files (x86)\\\\Steam\\\\Steam.exe"
"SteamPath"="C:\\\\Program Files (x86)\\\\Steam"

[Software\\\\Valve\\\\Steam\\\\ActiveProcess] 1793987668
#time=1dd6e17de6b6b36
"PID"=dword:0000fffe
"SteamClientDll"="C:\\\\Program Files (x86)\\\\Steam\\\\steamclient.dll"
"SteamClientDll64"="C:\\\\Program Files (x86)\\\\Steam\\\\steamclient64.dll"
"SteamPath"="C:\\\\Program Files (x86)\\\\Steam"

[Software\\\\Wine\\\\DllOverrides] 1793987668
#time=1dd6e17de6b6c00
"steam.exe"="builtin"
"""

# A stand-in Proton: prefix setup as Proton does it (create from default_pfx with the key, version file, .update-timestamp) for
# every verb but runinprefix; getcompatpath prints a path; waitforexitandrun dumps what the game would see.
FAKE_PROTON = r'''#!%(python)s
import json, os, shutil, sys
here = os.path.dirname(os.path.abspath(__file__))
CURRENT_PREFIX_VERSION = "11.0-100"
compat = os.environ["STEAM_COMPAT_DATA_PATH"]
pfx = os.path.join(compat, "pfx")
log = os.path.join(here, "calls")
with open(log, "a") as out:
    out.write(sys.argv[1] + "\n")
if sys.argv[1] != "runinprefix":
    version = os.path.join(compat, "version")
    old = open(version).read().strip() if os.path.exists(version) else None
    if not os.path.exists(os.path.join(pfx, "creation_sync_guard")) or old != CURRENT_PREFIX_VERSION:
        os.makedirs(pfx, exist_ok=True)
        shutil.copy(os.path.join(here, "files/share/default_pfx/user.reg"), os.path.join(pfx, "user.reg"))
        open(os.path.join(pfx, "creation_sync_guard"), "w").close()
        open(version, "w").write(CURRENT_PREFIX_VERSION + "\n")
        open(os.path.join(pfx, ".update-timestamp"), "w").write(str(int(os.stat(os.path.join(here, "files/share/wine/wine.inf")).st_mtime)))
if sys.argv[1] == "getcompatpath":
    print("Z:\\")
    sys.exit(0)
reg = open(os.path.join(pfx, "user.reg")).read() if os.path.exists(os.path.join(pfx, "user.reg")) else ""
print(json.dumps({"WINEDLLOVERRIDES": os.environ.get("WINEDLLOVERRIDES"),
                  "PROTON_DISABLE_LSTEAMCLIENT": os.environ.get("PROTON_DISABLE_LSTEAMCLIENT"),
                  "active_process": "Valve\\\\Steam\\\\ActiveProcess]" in reg, "steam_key": "Valve\\\\Steam]" in reg,
                  "overrides_key": "Wine\\\\DllOverrides]" in reg, "argv": sys.argv[1:]}))
'''


class Fixture(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.home = self.root / "home"
        (self.home / ".config/droiddeck").mkdir(parents=True)
        self.proton_dir = self.root / "GE-Proton11-12"
        (self.proton_dir / "files/share/default_pfx").mkdir(parents=True)
        (self.proton_dir / "files/share/wine").mkdir(parents=True)
        (self.proton_dir / "files/bin").mkdir(parents=True)
        (self.proton_dir / "files/share/default_pfx/user.reg").write_text(USER_REG)
        (self.proton_dir / "files/share/wine/wine.inf").write_text("[SteamClient64]\n")
        wineserver = self.proton_dir / "files/bin/wineserver"
        wineserver.write_text("#!/bin/sh\necho \"wineserver $*\" >> '%s'\n" % (self.proton_dir / "calls"))
        wineserver.chmod(0o755)
        self.proton = self.proton_dir / "proton"
        self.proton.write_text(FAKE_PROTON % {"python": sys.executable})
        self.proton.chmod(0o755)
        self.game = self.root / "Download/RE3"
        self.game.mkdir(parents=True)
        (self.game / "re3.exe").write_text("MZ")

    def tearDown(self):
        self.tmp.cleanup()

    def ship(self, *names):
        for name in names:
            (self.game / name).write_text("MZ")

    def ready_prefix(self, app):
        """A prefix Proton already set up (as after a player's earlier starts): the key is in it."""
        compat = self.home / "compatdata" / app
        (compat / "pfx").mkdir(parents=True)
        (compat / "pfx/user.reg").write_text(USER_REG)
        (compat / "pfx/creation_sync_guard").write_text("")
        (compat / "version").write_text("11.0-100\n")
        stamp = int(os.stat(self.proton_dir / "files/share/wine/wine.inf").st_mtime)
        (compat / "pfx/.update-timestamp").write_text(str(stamp))
        return compat

    def config(self, games=None, shared=None):
        (self.home / ".config/droiddeck/game-environment.json").write_text(
            json.dumps({"version": 1, "shared": shared or {}, "games": games or {}}))

    def state(self, value):
        folder = self.home / ".local/share/droiddeck-compat"
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "state.json").write_text(json.dumps(value))

    def launch(self, app, without_client=True, extra=None, exe="re3.exe"):
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("DD_", "BL_", "WINE", "PROTON_", "STEAM_COMPAT", "DROIDDECK_"))}
        env.update(HOME=str(self.home), STEAM_COMPAT_DATA_PATH=str(self.home / "compatdata" / app),
                   DD_GAME_LOG_DEFAULTS="0", DD_EXIT_DIAG="0", DD_FEX_PRESETS="0")
        if without_client:
            env["DD_NO_STEAM_CLIENT"] = "1"
        env.update(extra or {})
        result = subprocess.run([sys.executable, str(GAME_ENV), str(self.proton), "waitforexitandrun", str(self.game / exe)],
                                env=env, capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr)
        seen = json.loads(result.stdout.strip().splitlines()[-1])
        seen["stderr"] = result.stderr
        return seen

    def calls(self):
        path = self.proton_dir / "calls"
        return path.read_text().splitlines() if path.exists() else []

    @staticmethod
    def overrides(seen):
        names = {}
        for entry in (seen["WINEDLLOVERRIDES"] or "").split(";"):
            if "=" in entry:
                dlls, mode = entry.split("=", 1)
                for dll in dlls.split(","):
                    names.setdefault(dll.strip().lower(), mode)
        return names


class AddedGameWithoutClientTest(Fixture):
    def test_a_players_re3_keeps_protons_steam_bridge_out_and_its_prefix_has_no_steam_client_key(self):
        """Both of a player's signatures: no lsteamclient for the helper or the game's own steamclient64.dll, no ActiveProcess key."""
        self.ship("steam_api64.dll", "steamclient64.dll", "amd_ags_x64.dll")
        self.ready_prefix(SHORTCUT)
        seen = self.launch(SHORTCUT)
        self.assertEqual(self.overrides(seen).get("lsteamclient"), "d")
        self.assertEqual(seen["PROTON_DISABLE_LSTEAMCLIENT"], "1")
        self.assertFalse(seen["active_process"])
        self.assertTrue(seen["steam_key"])  # only the client key goes; the rest of the prefix stays as Proton made it
        self.assertTrue(seen["overrides_key"])
        self.assertIn("without the Steam client", seen["stderr"])
        self.assertEqual(self.calls(), ["waitforexitandrun"])  # a ready prefix: no extra Proton run

    def test_the_first_start_prepares_the_prefix_first_so_the_game_never_sees_the_key(self):
        """a player's 01 was the game's first start ('no prefix yet'): Proton makes the prefix with the key in that very launch."""
        self.ship("steam_api64.dll", "steamclient64.dll")
        seen = self.launch(SHORTCUT)
        self.assertFalse(seen["active_process"])
        self.assertEqual(self.overrides(seen).get("lsteamclient"), "d")
        self.assertEqual(self.calls(), ["getcompatpath", "wineserver -w", "waitforexitandrun"])

    def test_a_proton_upgrade_is_prepared_first_too(self):
        self.ship("steam_api64.dll")
        compat = self.ready_prefix(SHORTCUT)
        (compat / "version").write_text("10.0-200\n")
        seen = self.launch(SHORTCUT)
        self.assertFalse(seen["active_process"])
        self.assertEqual(self.calls()[0], "getcompatpath")

    def test_a_game_without_steam_files_keeps_its_prefix_and_gets_no_extra_proton_run(self):
        seen = self.launch(SHORTCUT)
        self.assertEqual(self.overrides(seen).get("lsteamclient"), "d")  # the helper's assert is not about the game's files
        self.assertTrue(seen["active_process"])
        self.assertEqual(self.calls(), ["waitforexitandrun"])

    def test_the_players_own_overrides_in_the_games_settings_stay(self):
        self.ship("steam_api64.dll", "steamclient64.dll")
        self.ready_prefix(SHORTCUT)
        self.config(games={SHORTCUT: {"WINEDLLOVERRIDES": "xinput1_3=n,b"}})
        seen = self.launch(SHORTCUT)
        names = self.overrides(seen)
        self.assertEqual(names.get("xinput1_3"), "n,b")
        self.assertEqual(names.get("lsteamclient"), "d")

    def test_a_player_who_names_lsteamclient_keeps_his_choice(self):
        self.ship("steam_api64.dll")
        self.ready_prefix(SHORTCUT)
        self.config(games={SHORTCUT: {"WINEDLLOVERRIDES": "lsteamclient=b"}})
        seen = self.launch(SHORTCUT)
        self.assertEqual(self.overrides(seen).get("lsteamclient"), "b")


class UnchangedTest(Fixture):
    """Games that work today keep today's launch."""

    def test_a_steam_library_game_started_without_the_client_is_as_before(self):
        self.ship("steam_api64.dll", "steamclient64.dll")
        self.ready_prefix(STEAM_RE3)
        seen = self.launch(STEAM_RE3)
        self.assertNotIn("lsteamclient", self.overrides(seen))
        self.assertIsNone(seen["PROTON_DISABLE_LSTEAMCLIENT"])
        self.assertTrue(seen["active_process"])
        self.assertEqual(self.calls(), ["waitforexitandrun"])

    def test_an_added_game_started_by_the_steam_client_is_as_before(self):
        self.ship("steam_api64.dll", "steamclient64.dll")
        self.ready_prefix(SHORTCUT)
        seen = self.launch(SHORTCUT, without_client=False)
        self.assertNotIn("lsteamclient", self.overrides(seen))
        self.assertIsNone(seen["PROTON_DISABLE_LSTEAMCLIENT"])
        self.assertTrue(seen["active_process"])


class OwnLoaderDllTest(Fixture):
    """Ledger 342: a player's added Tomb Raider (log T016 session.log:913 '...Tomb Raider Definitive Edition\\WINMM.dll ... builtin',
    then the game ended itself ~1.5 s in; with WINEDLLOVERRIDES winmm,version=n,b it ran, :467)."""

    def test_an_added_games_own_winmm_is_loaded_first_with_or_without_the_client(self):
        self.ship("WINMM.dll")
        for without in (True, False):
            seen = self.launch(SHORTCUT, without_client=without, exe="re3.exe")
            self.assertEqual(self.overrides(seen).get("winmm"), "n,b", without)
            self.assertIn("winmm", seen["stderr"].lower())

    def test_only_the_loader_names_and_only_copies_in_the_exes_folder(self):
        self.ship("d3d11.dll", "dxgi.dll", "steam_api64.dll")
        (self.game / "sub").mkdir()
        (self.game / "sub/version.dll").write_text("MZ")
        names = self.overrides(self.launch(SHORTCUT, without_client=False))
        for dll in ("d3d11", "dxgi", "steam_api64", "version"):
            self.assertNotIn(dll, names)

    def test_a_steam_game_that_works_keeps_wines_own_copy(self):
        self.ship("winmm.dll", "dinput8.dll")
        names = self.overrides(self.launch(STEAM_RE3, without_client=False))
        self.assertNotIn("winmm", names)
        self.assertNotIn("dinput8", names)

    def test_a_steam_game_whose_last_start_showed_no_frame_gets_its_own_copy_next(self):
        self.ship("winmm.dll", "dinput8.dll")
        self.state({"start_runs": {STEAM_RE3: {"GE-Proton11-12": {"fails": 1, "last": 1}}}})
        names = self.overrides(self.launch(STEAM_RE3, without_client=False))
        self.assertEqual(names.get("winmm"), "n,b")
        self.assertEqual(names.get("dinput8"), "n,b")

    def test_the_players_own_choice_for_that_dll_wins(self):
        self.ship("WINMM.dll", "version.dll")
        self.config(games={SHORTCUT: {"WINEDLLOVERRIDES": "winmm=b"}})
        names = self.overrides(self.launch(SHORTCUT, without_client=False))
        self.assertEqual(names.get("winmm"), "b")
        self.assertEqual(names.get("version"), "n,b")

    def test_the_name_list_is_the_one_the_at_exit_reason_uses(self):
        compat = runpy.run_path(str(BIN / "steam-compatibility"))
        game_env = runpy.run_path(str(GAME_ENV))
        self.assertEqual(tuple(game_env["APP_LOCAL_PROXY_DLLS"]), tuple(compat["APP_LOCAL_PROXY_DLLS"]))


class ProtonRunMarksTheLaunchTest(unittest.TestCase):
    """droiddeck-proton-run --app is the only launch without the client; it tells droiddeck-game-env so."""

    def test_the_app_launch_carries_the_marker_and_a_plain_run_does_not(self):
        run = runpy.run_path(str(BIN / "droiddeck-proton-run"))
        self.assertEqual(run["client_free"]({}, "2426315322").get("DD_NO_STEAM_CLIENT"), "1")
        self.assertNotIn("DD_NO_STEAM_CLIENT", run["client_free"]({}, None))
        self.assertNotIn("DD_NO_STEAM_CLIENT", run["client_free"]({"DD_NO_STEAM_CLIENT": "1"}, None))


if __name__ == "__main__":
    unittest.main()
