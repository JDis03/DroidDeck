"""LOG-DESIGN G2 with LOG-REVIEW P2 (log T017, RE3: three starts closed after 10 s, no frame; the one diagnostic launch went into
session 02's folder and the player sent 03). Every start the guard counts as a failure writes an at-exit snapshot at once: how it
ended (exit code or signal, FEX), the bridge's timeline, the lines of the session log that can say why, the processes left; the
judge line names the exit code. Proton's full log stays one launch per failure streak (.used)."""
import contextlib
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C, MAD_MAX  # noqa: E402
from test_steam_compat_fallback import Base, run_text  # noqa: E402
from test_steam_compat_shortcuts import ProtonRunTest, SHORTCUT  # noqa: E402
from test_steam_compat_respect import TOOL  # noqa: E402

SESSION_LOG = """== STEP 01:18:10.000 starting the Steam client
xkbcomp: warning: something about keysyms
[Gamescope WSI] Creating Gamescope surface: xid: 0x200003
0110:err:module:import_dll Library d3dcompiler_47.dll (which is needed by L"re3.exe") not found
info:  DXVK: v2.7.1
info:  D3D11CoreCreateDevice: Maximum supported feature level: D3D_FEATURE_LEVEL_11_1
ld.so: object 'libfoo.so' from LD_PRELOAD cannot be preloaded: ignored.
RE Engine: FEX main TSO
"""
SERVER_LOG = """01:18:16.460 vkbridge-server I client process 23856 connected
01:18:21.792 vkbridge-server I instance 11 created (app "re3.exe", engine "DXVK", Vulkan 1.3)
01:18:21.900 vkbridge-server I vkCreateDevice: robustImageAccess on (robustness2 emulated)
01:18:21.914 vkbridge-server I device 12 created on Mali-G615 MC6 (pid 23856, 14 extensions, memory sharing dmaheap)
01:18:22.919 vkbridge-server I device 12 destroyed
01:18:23.076 vkbridge-server I client process 23856 gone
"""


class ExitTextTest(unittest.TestCase):
    def test_codes_signals_and_unknown(self):
        self.assertEqual(C["exit_text"](1), "exit code 1 (the game ended itself: ExitProcess/exit)")
        self.assertEqual(C["exit_text"](0), "exit code 0 (status 0: a game that ends itself and a game that is killed both end with 0 here)")
        self.assertIn("signal 11 (SIGSEGV)", C["exit_text"](-11))
        self.assertIn("signal 11 (SIGSEGV)", C["exit_text"](139))
        self.assertIn("can be the emulator's", C["exit_text"](139, fex=True))
        self.assertIn("not known", C["exit_text"](None))


class SnapshotTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.session = Path(self.tmp.name) / "2026-11-08-02-re3"
        self.session.mkdir()
        (self.session / "session.log").write_text(SESSION_LOG)
        (self.session / "vkbridge-server.log").write_text(SERVER_LOG)
        self.frames = Path(self.tmp.name) / "frames"
        self.frames.mkdir()
        (self.frames / "vkbridge-frames-23856.txt").write_text(
            "pid=23856 comm=re3.exe presents=0 t_first=1.000 t_last=2.000 swapchains=0 external=0\n")
        self.proc = Path(self.tmp.name) / "proc"
        for pid, comm in ((10, "wineserver"), (11, "explorer.exe"), (12, "bash")):
            (self.proc / str(pid)).mkdir(parents=True)
            (self.proc / str(pid) / "comm").write_text(comm + "\n")
        patcher = mock.patch.dict(os.environ, {"VKBRIDGE_FRAMES_DIR": str(self.frames), "DD_DEBUG_DIR": str(self.session)})
        patcher.start()
        self.addCleanup(patcher.stop)
        os.environ.pop("DD_LOG", None)

    def snap(self, **kw):
        args = dict(code=1, pids={23856}, exe="/games/RE3/re3.exe", env={"DXVK_LOG_LEVEL": "info", "HOME": "/root"},
                    proc=str(self.proc))
        args.update(kw)
        return C["write_at_exit"]("2426315322", "RE3", "droiddeck-proton-arm64", 1, 10, **args)

    def test_the_snapshot_holds_the_end_the_bridge_timeline_the_reasons_and_what_is_left(self):
        path = self.snap()
        self.assertEqual(path, str(self.session / "exit-diag" / "2426315322-1-at-exit.txt"))
        text = Path(path).read_text()
        self.assertIn("How it ended: exit code 1 (the game ended itself: ExitProcess/exit)", text)
        self.assertIn("Alive: 10 s", text)
        self.assertIn("re3.exe 23856: re3.exe 0 0 0", text)
        self.assertIn("device 12 created on Mali-G615", text)
        self.assertIn("device 12 destroyed", text)
        self.assertNotIn("robustImageAccess", text)
        self.assertIn("err:module:import_dll Library d3dcompiler_47.dll", text)
        self.assertIn("D3D_FEATURE_LEVEL_11_1", text)
        self.assertIn("RE Engine: FEX main TSO", text)
        self.assertNotIn("xkbcomp", text)
        self.assertNotIn("Gamescope WSI", text)
        self.assertIn("Windows processes still alive: explorer.exe, wineserver", text)
        self.assertIn("Log settings in force: DXVK_LOG_LEVEL=info", text)
        self.assertNotIn("HOME=", text)

    def test_a_second_failure_with_the_same_count_does_not_overwrite_and_a_signal_under_fex_says_so(self):
        first = self.snap()
        second = self.snap(code=-11)
        self.assertNotEqual(first, second)
        self.assertIn("signal 11 (SIGSEGV)", Path(second).read_text())
        self.assertIn("can be the emulator's", Path(second).read_text())

    def test_only_the_launchs_own_part_of_the_session_log_is_read_when_its_start_is_known(self):
        (self.session / "session.log").write_text(SESSION_LOG + "0200:err:x:later launch line\n")
        text = Path(self.snap(log_from=len(SESSION_LOG.encode()))).read_text()
        self.assertIn("later launch line", text)
        self.assertNotIn("d3dcompiler_47", text)

    def test_a_desktop_session_reads_desktop_log_where_its_launch_writes(self):
        # A player log (11-20, Black Ops III in desktop mode, 5 starts closed after 1 s): droiddeck-desktop and droiddeck-gpu send the
        # launch's output to <session>/desktop.log and export DD_DESKTOP=1, while DD_LOG still names session.log (the app sets it
        # for every session); every at-exit file read session.log and said 'the last 0 of 0' with the reasons in desktop.log.
        (self.session / "session.log").write_text("== STEP 19:30:00.000 desktop up\n")
        (self.session / "desktop.log").write_text(SESSION_LOG)
        with mock.patch.dict(os.environ, {"DD_DESKTOP": "1", "DD_LOG": str(self.session / "session.log")}):
            self.assertEqual(C["session_log_path"](), str(self.session / "desktop.log"))
            text = Path(self.snap()).read_text()
        self.assertIn("err:module:import_dll Library d3dcompiler_47.dll", text)
        self.assertIn("Its launch's lines in desktop.log", text)
        self.assertNotIn("the last 0 of 0", text)
        # a Steam session (no DD_DESKTOP) keeps DD_LOG, even with a desktop.log left in the folder
        with mock.patch.dict(os.environ, {"DD_LOG": str(self.session / "session.log")}):
            os.environ.pop("DD_DESKTOP", None)
            self.assertEqual(C["session_log_path"](), str(self.session / "session.log"))

    def test_without_a_session_folder_nothing_is_written(self):
        self.assertIsNone(self.snap(session_dir="relative/path"))
        with mock.patch.dict(os.environ, {"DD_DEBUG_DIR": ""}):
            self.assertIsNone(C["write_at_exit"]("1", "x", "t", 1, 1))


class GuardSnapshotTest(Base):
    def test_a_steam_start_that_failed_writes_its_snapshot_every_time_and_proton_log_stays_once(self):
        session = Path(self.tmp.name) / "session"
        session.mkdir()
        (session / "session.log").write_text("0110:err:module:boom\n")
        with mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(session)}):
            self.seed(auto=False)
            self.end(start=0, length=6, code=1)
            self.end(pid=1100, start=20, length=6, code=1)
        diag = sorted(p.name for p in (session / "exit-diag").iterdir())
        self.assertEqual(diag, ["%s-1-at-exit.txt" % MAD_MAX, "%s-2-at-exit.txt" % MAD_MAX])
        text = self.said.getvalue()
        self.assertIn("without showing a frame (1 in a row); exit code 1", text)
        self.assertIn("what it left at its exit is in", text)
        self.assertEqual(text.count("its next start writes Proton's log"), 1)


class ProtonRunSnapshotTest(ProtonRunTest):
    def test_a_launch_without_the_client_names_its_exit_code_and_writes_the_snapshot(self):
        session = Path(self.tmp.name) / "session"
        session.mkdir()
        (session / "session.log").write_text("before\n")
        self.write_state(default=TOOL, tools=self.catalog, own_proton=True, own_builds=[], auto={SHORTCUT: TOOL})
        self.write_config({"0": TOOL, SHORTCUT: TOOL})
        self.prefix(SHORTCUT, "11.0-100")
        code, out = self.start_game(extra={"DD_DEBUG_DIR": str(session)})
        self.assertEqual(code, 3)
        self.assertIn("without showing a frame (1 in a row); exit code 3", out)
        snaps = list((session / "exit-diag").glob("%s-1-at-exit*.txt" % SHORTCUT))
        self.assertEqual(len(snaps), 1)
        self.assertIn("How it ended: exit code 3", snaps[0].read_text())


# TEST22 S10+ (a player log, session 2026-11-08-09-steam): Portal's exe was missing; the launch's own lines, scrubbed and cut.
UA58_SESSION_LOG = r"""droiddeck-proton: components: checked 4 file(s) in Proton Experimental (ARM64) for app 400
wine: failed to start L"C:\\windows\\sysarm32\\rundll32.exe": c0000135
0090:err:nsi:poll_events bind failed, errno 13.
00b8:err:hid:sdl_bus_init could not init SDL: Could not initialize UDEV
00a4:err:ntoskrnl:ZwLoadDriver failed to create driver L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\winebth": c0000142
0024:err:steam:run_process Failed to create process L"\"S:\\steamapps\\common\\Portal\\exit3.exe\" -game portal -steam": 2
00b4:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x7121c6a848 stack 0x7ff8dd70
"""
UA58_REASON = "Windows could not find the game's exe (error 2, file not found: exit3.exe)"
UA58_SERVER_LOG = """02:30:45.380 vkbridge-server I client process 29297 connected
02:30:46.583 vkbridge-server I client process 29560 gone
02:31:12.570 vkbridge-server I client process 30215 connected
02:31:12.657 vkbridge-server I device 35 created on Mali-G720-Immortalis MC12 (pid 30215, 28 extensions, memory sharing dmaheap)
02:31:13.167 vkbridge-server I client process 30215 gone
"""


class ReasonTest(unittest.TestCase):
    """G1: the Wine/Proton lines that say why a start broke, read in plain words; the err: lines every launch writes are not."""

    def test_the_missing_exe_of_ml_ua58_is_named_and_the_launch_noise_is_not(self):
        reasons = C["exit_reasons"](UA58_SESSION_LOG.splitlines())
        self.assertEqual([r[0] for r in reasons], [UA58_REASON])
        self.assertIn("err:steam:run_process Failed to create process", reasons[0][1])
        self.assertTrue(reasons[0][2])  # the exe never started

    def test_common_reasons_in_plain_words(self):
        r = lambda line: (C["reason_of"](line) or ("",))[0]
        self.assertIn("A DirectX runtime DLL the game needs is missing: d3dcompiler_47.dll (needed by re3.exe)",
                      r('0110:err:module:import_dll Library d3dcompiler_47.dll (which is needed by L"re3.exe") not found'))
        self.assertIn("Visual C++ runtime DLL",
                      r('0110:err:module:import_dll Library MSVCP140.dll (which is needed by L"C:\\\\Games\\\\x.exe") not found'))
        self.assertIn("bad EXE format", r('0024:err:steam:run_process Failed to create process L"Z:\\\\g\\\\galaxy_timeshift.exe": 193'))
        self.assertIn("access denied", r('0024:err:steam:run_process Failed to create process L"C:\\\\g\\\\x.exe": 5'))
        self.assertIn("folder", r('0024:err:steam:run_process Failed to create process L"C:\\\\g\\\\x.exe": 3'))
        self.assertIn("module not found", r('0024:err:steam:run_process Failed to create process L"C:\\\\g\\\\x.exe": 126'))
        self.assertIn("file not found: game.exe", r('wine: cannot find L"C:\\\\Games\\\\game.exe"'))
        self.assertIn("DLL not found", r('wine: failed to start L"C:\\\\Games\\\\game.exe": c0000135'))
        self.assertIn("DLL not found", r('0110:err:module:loader_init Importing dlls for L"C:\\\\Games\\\\game.exe" failed, status c0000135'))
        self.assertIn("crashed", r("wine: Unhandled page fault on read access to 0000000000000000 at address 0000000140001000"))
        self.assertEqual(C["reason_of"]('wine: failed to start L"C:\\\\windows\\\\sysarm32\\\\rundll32.exe": c0000135'), None)
        self.assertEqual(C["reason_of"]("00c8:err:wineusb:usb_init Failed to initialize libusb: Other error"), None)

    def test_a_launch_whose_exe_never_started_is_not_said_to_have_ended_itself(self):
        reasons = C["exit_reasons"](UA58_SESSION_LOG.splitlines())
        self.assertEqual(C["exit_summary"](0, reasons), "exit code 0 (the game's exe never started; its launcher ended)")
        self.assertEqual(C["exit_summary"](0, []), C["exit_text"](0))
        self.assertEqual(C["exit_summary"](-11, reasons), C["exit_text"](-11))


# S10+ test26 row 241 device check (Portal, a missing exe; logs-f241-t26 session.log:574, 575, 643): Proton's copies of the fake GPU
# driver stubs (amdxcffx64.dll, the DriverStore igd_faux igdext64.dll) fail on every ARM Proton launch (also in a player log, a player log,
# a player log, a player log) and were named first as the reason; the real one is the run_process line.
F241_SESSION_LOG = r"""Proton: Error while copying to "/root/.local/share/Steam/steamapps/compatdata/400/pfx/drive_c/windows/system32/amdxcffx64.dll": No such file or directory
Proton: Error while copying to "/root/.local/share/Steam/steamapps/compatdata/400/pfx/drive_c/windows/system32/DriverStore/FileRepository/igd_faux.inf_1/igdext64.dll": No such file or directory
0024:err:steam:run_process Failed to create process L"\"S:\\steamapps\\common\\Portal\\nothere241.exe\" -game portal -steam": 2
"""


class FakeDriverStubTest(unittest.TestCase):
    def test_the_gpu_driver_stub_copies_are_not_reasons_and_the_missing_exe_comes_first(self):
        reasons = C["exit_reasons"](F241_SESSION_LOG.splitlines())
        self.assertTrue(reasons)
        self.assertIn("err:steam:run_process Failed to create process", reasons[0][1])
        self.assertIn("nothere241.exe", reasons[0][0])
        self.assertTrue(all("Error while copying" not in r[1] for r in reasons))
        self.assertEqual(C["exit_summary"](0, reasons), "exit code 0 (the game's exe never started; its launcher ended)")

    def test_other_copy_errors_are_still_reasons(self):
        line = 'Proton: Error while copying to "/root/.local/share/Steam/steamapps/compatdata/400/pfx/drive_c/windows/system32/d3d11.dll": No space left on device'
        self.assertIn("Proton could not prepare the game", C["reason_of"](line)[0])


# H101 (a player log session.log:803-821, Brotato, 12 starts in a row): Proton's own Python crashed in its prefix setup
# (migrate_user_paths, os.rename -> [Errno 39] Directory not empty); the at-exit file said "named no reason".
TX2_SESSION_LOG = r"""ProtonFixes[8064] INFO: Running checks
ProtonFixes[8064] INFO: All checks successful
ProtonFixes[8064] INFO: Using early stage global defaults for "Brotato" (1942280)
ProtonFixes[8064] INFO: No early stage global protonfix found for "Brotato" (1942280)
Traceback (most recent call last):
  File "/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton 11-11.10/proton", line 2932, in <module>
    g_session.init_session(sys.argv[1] != "runinprefix")
    ~~~~~~~~~~~~~~~~~~~~~~^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
  File "/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton 11-11.10/proton", line 2773, in init_session
    g_compatdata.setup_prefix()
    ~~~~~~~~~~~~~~~~~~~~~~~~~^^
  File "/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton 11-11.10/proton", line 1236, in setup_prefix
    self.migrate_user_paths()
    ~~~~~~~~~~~~~~~~~~~~~~~^^
  File "/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton 11-11.10/proton", line 1203, in migrate_user_paths
    os.rename(old, old + " BACKUP")
    ~~~~~~~~~^^^^^^^^^^^^^^^^^^^^^^
OSError: [Errno 39] Directory not empty: '/root/.local/share/Steam/steamapps/compatdata/1942280/pfx/drive_c/users/steamuser/Application Data' -> '/root/.local/share/Steam/steamapps/compatdata/1942280/pfx/drive_c/users/steamuser/Application Data BACKUP'
Game Recording - game stopped [gameid=1942280]
"""
TX2_REASON = ("Proton could not prepare the game: OSError: [Errno 39] Directory not empty: "
              "'pfx/drive_c/users/steamuser/Application Data' -> 'pfx/drive_c/users/steamuser/Application Data BACKUP'")
# a player log (Hero Siege) exit-diag/269210-9-at-exit.txt:89-91 (session.log:1419-1421): also "named no reason".
YJQF_SESSION_LOG = r"""260808.932:013c:014c:warn:threadname:NtSetInformationThread Thread renamed to L"wine_rpcrt4_server"
wine: overriding CPU configuration, 8 logical CPUs, host CPUs 7,4,5,6,0,1,2,3.
260813.371:003c:0094:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x70c2eae0fc stack 0x7ff4dd60
260813.371:003c:005c:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x70c2eae0fc stack 0x7ff7dd60
260813.382:0098:00b0:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x7a1601e0fc stack 0x7ff8dd60
260813.383:0030:017c:warn:threadname:NtSetInformationThread Thread renamed to L"wine_threadpool_worker"
"""
# a player log 2026-11-08-53-steam session.log (Stray, a clean exit; Steam stops Proton while the game runs).
STOP_SESSION_LOG = r"""0094:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x72fce9a848 stack 0x7ff4dd70
Traceback (most recent call last):
  File "/root/.local/share/droiddeck-esync/dist/valve-experimental-11.0-20261027b-arm64-1793301631-406ecaaf88ce-r2~015ab1a0/proton", line 2205, in <module>
    rc = g_session.run()
  File "/root/.local/share/droiddeck-esync/dist/valve-experimental-11.0-20261027b-arm64-1793301631-406ecaaf88ce-r2~015ab1a0/proton", line 2160, in run
    rc = self.run_proc(adverb + argv + sys.argv[2:] + self.cmdlineappend)
  File "/root/.local/share/droiddeck-esync/dist/valve-experimental-11.0-20261027b-arm64-1793301631-406ecaaf88ce-r2~015ab1a0/proton", line 2128, in run_proc
    return subprocess.call(args, env=local_env, stderr=self.log_file, stdout=self.log_file)
           ~~~~~~~~~~~~~~~^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
  File "/usr/lib/python3.14/subprocess.py", line 398, in call
    return p.wait(timeout=timeout)
           ~~~~~~^^^^^^^^^^^^^^^^^
  File "/usr/lib/python3.14/subprocess.py", line 1279, in wait
    return self._wait(timeout=timeout)
           ~~~~~~~~~~^^^^^^^^^^^^^^^^^
  File "/usr/lib/python3.14/subprocess.py", line 2084, in _wait
    (pid, sts) = self._try_wait(0)
                 ~~~~~~~~~~~~~~^^^
  File "/usr/lib/python3.14/subprocess.py", line 2042, in _try_wait
    (pid, sts) = os.waitpid(self.pid, wait_flags)
                 ~~~~~~~~~~^^^^^^^^^^^^^^^^^^^^^^
KeyboardInterrupt
"""
# a player log 2026-10-26-04-steam session.log: Proton crashed restoring its own files before the game.
PY4J_SESSION_LOG = r"""Traceback (most recent call last):
  File "/root/.local/share/Steam/steamapps/common/Proton Experimental (ARM64)/proton", line 2191, in <module>
    g_proton.do_steampipe_fixups()
    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~^^
  File "/root/.local/share/Steam/steamapps/common/Proton Experimental (ARM64)/proton", line 612, in do_steampipe_fixups
    result_code = steampipe_fixups.do_restore(self.base_dir, fixups_json)
  File "/root/.local/share/Steam/steamapps/common/Proton Experimental (ARM64)/steampipe_fixups.py", line 90, in do_restore
    stat_result = os.lstat(this_file)
FileNotFoundError: [Errno 2] No such file or directory: '/root/.local/share/Steam/steamapps/common/Proton Experimental (ARM64)/files/lib/wine/dxvk/aarch64-windows/d3d8.dll'
[Gamescope WSI] Creating Gamescope surface: xid: 0xc0002f
"""
YJQF_REASON = "Wine crashed while handling an exception (nested exception on the signal stack)"
# MSGBOX-WHY: a player log (POCO X7 Pro, test build) Hero Siege 269210, the 9th start in a row that closed ~12 s in. session.log:1010
# (launch header, cut to the fields read), 1036-1372 (one line per process: loaddll of its exe), 1395-1406 (comctl32/uxtheme: a
# dialog), 1419-1421 (nested exception on pids 003c/0098 = winedevice.exe). The box (shots/exit-214635.jpg: "Failed to initialize
# Wine helper buffer", OK) was not in the log: its trace:msgbox line is written here the way wine-11.0 msgbox.c:120 prints it
# (TRACE_(msgbox)("%s\n", debugstr_w(lpszText)) with +timestamp,+pid,+tid) from the bootstrapper's own thread 0158:015c.
YJQF_BOX_SESSION_LOG = r"""droiddeck-game-env: launch log defaults: DXVK_LOG_LEVEL=info DXVK_LOG_PATH=none VKD3D_DEBUG=err VKD3D_SHADER_DEBUG=none WINEDEBUG=+timestamp,+pid,+tid,+threadname,+loaddll,+mscoree,fixme-all,+msgbox (to session.log; DD_GAME_LOG_DEFAULTS=0 turns them off)
droiddeck-game-env: launch header: app 269210 | Proton DroidDeck-Proton 11-11.11 (1793568069 DroidDeck-Proton-11-11.11) | exe start_protected_game.exe | launch options: none | app settings for this game: none | shared: DROIDDECK_ANTICHEAT_OFFLINE=1
260804.658:0028:002c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\wineboot.exe" at 0000006FFFF70000: builtin
260804.658:0028:002c:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
260804.853:0030:0034:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\services.exe" at 0000006FFEDD0000: builtin
260804.853:0030:0034:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
260805.107:003c:0040:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\winedevice.exe" at 0000006FFECD0000: builtin
260805.107:003c:0040:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
260805.175:003c:0040:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\ntoskrnl.exe" at 0000006FFEBA0000: builtin
260806.020:0098:009c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\winedevice.exe" at 0000006FFECD0000: builtin
260806.020:0098:009c:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
260806.066:0098:009c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\ntoskrnl.exe" at 0000006FFEBA0000: builtin
260807.158:0020:0024:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\steam.exe" at 0000006FFFFE0000: builtin
260807.158:0020:0024:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
260807.594:0100:0104:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\explorer.exe" at 0000006FFAC60000: builtin
260807.594:0100:0104:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
wine: overriding CPU configuration, 8 logical CPUs, host CPUs 7,4,5,6,0,1,2,3.
260809.194:0158:015c:trace:loaddll:build_module Loaded L"S:\\steamapps\\common\\HeroSiege\\bin\\start_protected_game.exe" at 0000006FFA3B0000: native
260809.194:0158:015c:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
260809.203:0158:015c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\libarm64ecfex.dll" at 0000006FFB950000: builtin
260809.238:0158:015c:warn:threadname:NtSetInformationThread Thread ID 0164 renamed to L"FEX:DiskCache"
260809.574:0158:015c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\comctl32.dll" at 0000006FFB2B0000: builtin
260809.585:0158:015c:trace:loaddll:build_module Loaded L"c:\\windows\\system32\\winex11.drv" at 0000006FFABC0000: builtin
260809.664:0158:015c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\uxtheme.dll" at 0000006FFAAD0000: builtin
260809.678:0158:015c:trace:loaddll:free_modref Unloaded module L"C:\\windows\\system32\\comctl32.dll" : builtin
260809.690:0158:015c:trace:msgbox:MSGBOX_OnInit L"Failed to initialize Wine helper buffer"
droiddeck-cpu-placement: game 269210 in front: 124 steamwebhelper threads at nice 11
260813.371:003c:0094:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x70c2eae0fc stack 0x7ff4dd60
260813.371:003c:005c:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x70c2eae0fc stack 0x7ff7dd60
260813.382:0098:00b0:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x7a1601e0fc stack 0x7ff8dd60
260813.383:0030:017c:warn:threadname:NtSetInformationThread Thread renamed to L"wine_threadpool_worker"
droiddeck-cpu-placement: released: Steam's UI or nothing has focus, Steam's processes on every core and at their own priority again
"""
YJQF_BOX_REASON = ("The game's anti-cheat (Easy Anti-Cheat, start_protected_game.exe) could not start; it showed an error box: "
                   "\"Failed to initialize Wine helper buffer\"")


class ProtonCrashReasonTest(unittest.TestCase):
    def test_protons_python_traceback_is_the_reason_with_the_path_shortened(self):
        reasons = C["exit_reasons"](TX2_SESSION_LOG.splitlines())
        self.assertEqual([r[0] for r in reasons], [TX2_REASON])
        self.assertIn("proton line 1203, in migrate_user_paths", reasons[0][1])
        self.assertTrue(reasons[0][2])  # Proton died before it started the exe
        self.assertEqual(C["exit_summary"](0, reasons), "exit code 0 (the game's exe never started; its launcher ended)")

    def test_protons_crash_ranks_above_benign_and_earlier_lines(self):
        lines = F241_SESSION_LOG.splitlines()[:2] + [
            "0110:err:module:import_dll Library d3dcompiler_47.dll (which is needed by L\"re3.exe\") not found"] + \
            TX2_SESSION_LOG.splitlines()
        reasons = C["exit_reasons"](lines)
        self.assertEqual(reasons[0][0], TX2_REASON)
        self.assertIn("d3dcompiler_47.dll", reasons[1][0])
        self.assertTrue(all("Error while copying" not in r[1] for r in reasons))

    def test_a_traceback_of_another_python_program_is_not_protons(self):
        lines = ["Traceback (most recent call last):", '  File "/usr/lib/steam/foo.py", line 3, in <module>',
                 "    x()", "ValueError: nope"]
        self.assertEqual(C["exit_reasons"](lines), [])

    def test_a_proton_traceback_cut_before_its_exception_line_names_nothing(self):
        lines = [line for line in TX2_SESSION_LOG.splitlines() if not line.startswith("OSError")]
        self.assertEqual(C["exit_reasons"](lines), [])

    def test_steam_stopping_a_running_game_is_not_a_proton_crash(self):
        # a player log 2026-11-08-53-steam (Stray, a clean exit): Proton's traceback ends in run_proc with KeyboardInterrupt.
        reasons = C["exit_reasons"](STOP_SESSION_LOG.splitlines())
        self.assertFalse([r for r in reasons if r[0].startswith("Proton could not prepare")], reasons)
        self.assertEqual(C["exit_reasons"](STOP_SESSION_LOG.splitlines()[1:]), [])

    def test_a_crash_in_another_setup_step_is_named_with_protons_folder_shortened(self):
        reasons = C["exit_reasons"](PY4J_SESSION_LOG.splitlines())
        self.assertEqual([r[0] for r in reasons], [
            "Proton could not prepare the game: FileNotFoundError: [Errno 2] No such file or directory: "
            "'.../files/lib/wine/dxvk/aarch64-windows/d3d8.dll'"])
        self.assertIn("in do_steampipe_fixups", reasons[0][1])

    def test_the_nested_exception_is_only_named_when_nothing_else_is(self):
        reasons = C["exit_reasons"](YJQF_SESSION_LOG.splitlines() + F241_SESSION_LOG.splitlines())
        self.assertEqual([r[0] for r in reasons], ["Windows could not find the game's exe (error 2, file not found: nothere241.exe)"])

    def test_the_wine_nested_exception_without_a_process_it_belongs_to_is_not_a_reason(self):
        # MSGBOX-WHY: a player log's three lines are pids 003c/0098 = winedevice.exe (session.log:564/1142), Wine's driver hosts at
        # shutdown; a line whose process is not known to be the game's says nothing about the game.
        self.assertEqual(C["exit_reasons"](YJQF_SESSION_LOG.splitlines()), [])


class ProtonCrashSnapshotTest(SnapshotTest):
    def test_the_at_exit_file_names_protons_crash_and_keeps_its_traceback(self):
        (self.session / "session.log").write_text(TX2_SESSION_LOG)
        text = Path(self.snap(code=0)).read_text()
        self.assertIn("Why: " + TX2_REASON, text)
        self.assertNotIn("named no reason", text)
        self.assertIn("Traceback (most recent call last):", text)
        self.assertIn('line 1203, in migrate_user_paths', text)
        self.assertIn("OSError: [Errno 39] Directory not empty", text)

    def test_the_at_exit_file_names_the_box_and_the_anti_cheat_and_not_the_nested_exception(self):
        # MSGBOX-WHY: the a player log launch through the at-exit writer
        (self.session / "session.log").write_text(YJQF_BOX_SESSION_LOG)
        text = Path(self.snap(code=0, exe="S:/steamapps/common/HeroSiege/bin/start_protected_game.exe")).read_text()
        why = [line for line in text.splitlines() if line.startswith("Why: ")]
        self.assertEqual(len(why), 1, why)
        self.assertTrue(why[0].startswith("Why: " + YJQF_BOX_REASON + "; Wine/Proton's line: "), why[0])
        self.assertNotIn("nested exception", why[0])
        self.assertNotIn("named no reason", text)
        self.assertIn("trace:msgbox:MSGBOX_OnInit", text)  # the box's line stays in the launch's lines


class ClockTest(unittest.TestCase):
    """G2 + G3: the start's clock in the snapshot is the device's, and the bridge lines are those from the start on."""

    def setUp(self):
        old = os.environ.get("TZ")
        os.environ["TZ"] = "Etc/GMT-3"  # the S10+'s +03
        import time
        time.tzset()

        def restore():
            if old is None:
                os.environ.pop("TZ", None)
            else:
                os.environ["TZ"] = old
            time.tzset()
        self.addCleanup(restore)

    def test_a_steam_log_time_becomes_the_same_local_clock(self):
        logged = C["log_time"]("2026-11-08 02:31:09")
        self.assertEqual(C["time_text"](C["log_epoch"](logged), clock_only=True), "02:31:09")

    def test_the_bridge_lines_before_the_start_are_left_out_and_none_after_says_so(self):
        lines = UA58_SERVER_LOG.splitlines()
        kept = C["bridge_since"](lines, "02:31:09")
        self.assertEqual([line[:12] for line in kept], ["02:31:12.570", "02:31:12.657", "02:31:13.167"])
        self.assertEqual(C["bridge_since"](lines, "02:40:00"), [])
        self.assertEqual(C["bridge_since"](["23:59:59.000 a", "00:00:02.000 b"], "23:59:58"), ["23:59:59.000 a", "00:00:02.000 b"])
        self.assertEqual(C["bridge_since"](["no time here"], "02:31:09"), ["no time here"])


class UA58SnapshotTest(unittest.TestCase):
    """G1 + G3 in the file: the reason under "How it ended", and no line of the bridge from before the start."""
    setUp = SnapshotTest.setUp
    snap = SnapshotTest.snap

    def test_the_snapshot_names_why_and_keeps_the_bridge_to_the_start(self):
        import time
        (self.session / "session.log").write_text(UA58_SESSION_LOG)
        (self.session / "vkbridge-server.log").write_text(UA58_SERVER_LOG)
        start = time.mktime(time.strptime("2026-11-08 02:31:09", "%Y-%m-%d %H:%M:%S"))
        text = Path(self.snap(code=0, start_wall=start)).read_text()
        self.assertIn("How it ended: exit code 0 (the game's exe never started; its launcher ended)", text)
        self.assertIn("Why: " + UA58_REASON + "; Wine/Proton's line: 0024:err:steam:run_process", text)
        self.assertIn("started 02:31:09", text)
        self.assertIn("client process 30215 connected", text)
        self.assertNotIn("client process 29297", text)

    def test_with_nothing_from_the_bridge_after_the_start_it_says_none_since(self):
        import time
        (self.session / "session.log").write_text("0090:err:nsi:poll_events bind failed, errno 13.\n")
        (self.session / "vkbridge-server.log").write_text(UA58_SERVER_LOG)
        start = time.mktime(time.strptime("2026-11-08 02:40:00", "%Y-%m-%d %H:%M:%S"))
        text = Path(self.snap(start_wall=start)).read_text()
        self.assertIn("(none since its start)", text)
        self.assertNotIn("client process 29297", text)
        self.assertIn("Why: Wine and Proton named no reason", text)


# EXITSTART 2b: the real lines of a Dragon's Dogma Dark Arisen start (a player log, games/<stamp>-<rand>-2477302656/steam-<id>.log
# :760-767): the game ended itself with code 5 and Wine and Proton gave no reason but the page fault. The terminate line is the
# shape Wine's trace:process prints (a player's RE3 log, exit_code 1).
DDDA_LINES = [
    r'117677.483:0158:015c:trace:loaddll:free_modref Unloaded module L"C:\\windows\\system32\\winepulse.drv" : builtin',
    r'117677.498:0158:015c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\winealsa.drv" at 78910000: builtin',
    r'117677.544:0158:01d4:warn:threadname:NtSetInformationThread Thread renamed to L"audio_client_main"',
    r'wine: Unhandled page fault on read access to 0000000C at address 00EDE153 (thread 015c), starting debugger...',
    r'wine: Unhandled page fault on read access to 00000010 at address 00EDE999 (thread 015c), starting debugger...',
    r'117677.700:0158:015c:trace:process:NtTerminateProcess handle (nil), exit_code 5',
]


class EndLinesTest(SnapshotTest):
    def test_the_note_quotes_the_last_loaddll_the_exit_line_and_the_first_page_fault(self):
        text = Path(self.snap(code=5, lines=DDDA_LINES)).read_text()
        self.assertIn("Its last library load: " + DDDA_LINES[1], text)
        self.assertIn("Its exit: " + DDDA_LINES[5], text)
        self.assertIn("Its first fault: " + DDDA_LINES[3], text)
        self.assertNotIn(DDDA_LINES[4], text.split("Its first fault: ")[1].split("\n")[0])

    def test_a_log_without_them_adds_no_such_lines(self):
        text = Path(self.snap(lines=["0110:err:module:import_dll Library x.dll not found"])).read_text()
        self.assertNotIn("Its last library load", text)
        self.assertNotIn("Its exit:", text)
        self.assertNotIn("Its first fault", text)


class GameDriveContextTest(SnapshotTest):
    """EXITSTART 3 (five player sessions: the game-drive line was named as the Why; e95e49880 made it no reason): with nothing else
    to say the Why line says so, and the drive line stays in the note's list of lines that can say why, as context only."""

    def test_with_nothing_else_the_why_says_no_reason_and_the_drive_line_is_context(self):
        lines = ["Proton: Error: unable to use parent for game drive, path ",
                 "70889.332:003c:0090:err:nsi:poll_events bind failed, errno 13."]
        text = Path(self.snap(code=0, lines=lines)).read_text()
        self.assertNotIn("Why: Proton could not prepare", text)
        self.assertIn("Why: Wine and Proton named no reason", text)
        self.assertIn("  Proton: Error: unable to use parent for game drive, path", text)

    def test_a_real_reason_is_the_why_and_the_drive_line_stays_below_it(self):
        lines = ["Proton: Error: unable to use parent for game drive, path ", DDDA_LINES[3]]
        text = Path(self.snap(code=5, lines=lines)).read_text()
        why = [l for l in text.splitlines() if l.startswith("Why: ")]
        self.assertTrue(why and all("game drive" not in l for l in why), why)
        self.assertIn("Unhandled page fault", why[0])


class GuardReasonTest(Base):
    """G1 + G2 through the guard: the line names Wine's reason, the snapshot's clock is the guard line's, and the reasons come
    from this launch's part of the session log only (a reason an earlier launch left is not quoted again)."""

    def setUp(self):
        super().setUp()
        old = os.environ.get("TZ")
        os.environ["TZ"] = "Etc/GMT-3"
        import time
        time.tzset()

        def restore():
            if old is None:
                os.environ.pop("TZ", None)
            else:
                os.environ["TZ"] = old
            time.tzset()
        self.addCleanup(restore)
        self.session = Path(self.tmp.name) / "session"
        self.session.mkdir()

    def test_the_guard_line_names_the_reason_and_the_snapshot_has_its_clock(self):
        (self.session / "session.log").write_text(UA58_SESSION_LOG)
        with mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(self.session)}):
            self.seed(auto=False)
            self.end(start=0, length=4, code=0)
        said = self.said.getvalue()
        self.assertIn("the start at 22:00:00 closed after 4 s", said)
        self.assertIn("exit code 0 (the game's exe never started; its launcher ended); Wine/Proton said why: " + UA58_REASON, said)
        snap = next((self.session / "exit-diag").glob("*-at-exit.txt")).read_text()
        self.assertIn("started 22:00:00", snap)
        self.assertIn("Why: " + UA58_REASON, snap)

    def test_a_reason_from_before_the_launch_is_not_quoted(self):
        before = UA58_SESSION_LOG
        (self.session / "session.log").write_text(before + "0110:err:x:its own launch\n")
        tracker = C["GameRunTracker"]()
        run = tracker.feed(run_text(start=0, length=4, code=0), log_from=len(before.encode()))[0]
        self.assertEqual(run["log_from"], len(before.encode()))
        with mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(self.session)}):
            self.seed(auto=False)
            with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
                self.helper.judge_run(run)
        said = self.said.getvalue()
        self.assertNotIn("said why", said)
        self.assertIn("exit code 0 (status 0: a game that ends itself and a game that is killed both end with 0 here)", said)


# a player log (Forza Horizon 6 from Steam): game-env refused the Xbox launch before Proton ran; the session log's only
# reason line was game-env's, which the failed-start reader did not know, so "Why:" said Wine and Proton named nothing.
NERL_SESSION_LOG = """\
== steam: the requested game is already starting; not launching again
droiddeck-xbox: DroidDeck answered the Xbox launch request after 90 s: not ready
droiddeck-game-env: Xbox launch could not start (The Xbox backend made no progress for 90 s while preparing the game (cpu 0.4 s, read 12 MB, 90 s in all))
Game Recording - game stopped [gameid=12647255386131267584]
"""


class XboxPrepareReasonTest(unittest.TestCase):
    def test_game_envs_xbox_refusal_is_the_reason_and_the_exe_never_started(self):
        reasons = C["exit_reasons"](NERL_SESSION_LOG.splitlines())
        self.assertEqual(len(reasons), 1)
        self.assertEqual(reasons[0][0], "DroidDeck could not prepare the Xbox launch: The Xbox backend made no progress for 90 s "
                                        "while preparing the game (cpu 0.4 s, read 12 MB, 90 s in all)")
        self.assertTrue(reasons[0][2])
        self.assertIn("droiddeck-game-env: Xbox launch could not start", reasons[0][1])

    def test_other_game_env_lines_are_not_reasons(self):
        self.assertIsNone(C["reason_of"]("droiddeck-game-env: Xbox support unavailable (x); stock launch"))
        self.assertIsNone(C["reason_of"]("droiddeck-game-env: launch header: app 1"))


def _box_log(exe="start_protected_game.exe", header=True, box=True):
    """YJQF_BOX_SESSION_LOG with another launched exe, or without its launch header or its box."""
    lines = []
    for line in YJQF_BOX_SESSION_LOG.splitlines():
        if "launch header" in line and not header:
            continue
        if "trace:msgbox" in line and not box:
            continue
        lines.append(line.replace("start_protected_game.exe", exe))
    return lines


class MessageBoxReasonTest(unittest.TestCase):
    """MSGBOX-WHY (log T011, Hero Siege): the game's error box is the first reason a failed start names; Wine's own processes'
    boxes are not; the text comes back as the game wrote it."""

    def test_the_ml_yjqf_launch_names_the_box_and_easy_anti_cheat_first_and_no_nested_exception(self):
        reasons = C["exit_reasons"](YJQF_BOX_SESSION_LOG.splitlines())
        self.assertEqual([r[0] for r in reasons], [YJQF_BOX_REASON])
        self.assertIn('trace:msgbox:MSGBOX_OnInit L"Failed to initialize Wine helper buffer"', reasons[0][1])
        self.assertFalse(reasons[0][2])  # the bootstrapper ran: not "the exe never started"
        self.assertEqual(C["exit_summary"](0, reasons), C["exit_text"](0))

    def test_a_box_of_a_game_without_anti_cheat(self):
        reasons = C["exit_reasons"](_box_log(exe="hero_siege.exe"))
        self.assertEqual([r[0] for r in reasons], ['The game showed an error box: "Failed to initialize Wine helper buffer"'])

    def test_a_box_comes_before_the_other_reasons(self):
        lines = _box_log(exe="game.exe") + [
            "0110:err:module:import_dll Library d3dcompiler_47.dll (which is needed by L\"game.exe\") not found"]
        reasons = C["exit_reasons"](lines)
        self.assertEqual(reasons[0][0], 'The game showed an error box: "Failed to initialize Wine helper buffer"')
        self.assertIn("d3dcompiler_47.dll", reasons[1][0])

    def test_a_box_of_wines_own_process_is_not_the_games(self):
        lines = [line.replace("0158:015c:trace:msgbox", "0100:0104:trace:msgbox") for line in _box_log(exe="game.exe")]
        self.assertEqual(C["exit_reasons"](lines), [])

    def test_a_box_line_without_the_process_id_is_taken(self):
        # a release build's WINEDEBUG (fixme-all,+msgbox) has no +pid/+timestamp: "<tid>:trace:msgbox:..."
        lines = ['015c:trace:msgbox:MSGBOX_OnInit L"Could not start the engine"']
        self.assertEqual([r[0] for r in C["exit_reasons"](lines)], ['The game showed an error box: "Could not start the engine"'])

    def test_the_box_text_is_unescaped_and_two_boxes_are_two_reasons(self):
        lines = ['0158:015c:trace:msgbox:MSGBOX_OnInit L"Line one\\nLine \\"two\\" caf\\00e9 C:\\\\Games"',
                 '0158:015c:trace:msgbox:MSGBOX_OnInit L"Line one\\nLine \\"two\\" caf\\00e9 C:\\\\Games"',
                 '0158:015c:trace:msgbox:MSGBOX_OnInit L"Second"']
        self.assertEqual([r[0] for r in C["exit_reasons"](lines)], [
            'The game showed an error box: "Line one Line "two" caf\u00e9 C:\\Games"',
            'The game showed an error box: "Second"'])

    def test_a_cut_box_text_says_it_was_cut(self):
        lines = ['0158:015c:trace:msgbox:MSGBOX_OnInit L"' + "x" * 280 + '"...']
        self.assertTrue(C["exit_reasons"](lines)[0][0].endswith('..."'))

    def test_trace_msgbox_lines_stay_in_the_at_exit_lines(self):
        self.assertTrue(C["AT_EXIT_KEEP"].search('0158:015c:trace:msgbox:MSGBOX_OnInit L"x"'))


# W3START: a G925 tablet log, The Witcher 3 292030, start 3 (03:13:49), session.log:774 (header, cut), 1144, 1203, 1233,
# 1251, 1969. The box "Path not fpund." is shown by setup_redlauncher.exe (pid 016c), which REDprelauncher.exe (the exe Steam
# started) runs; witcher3.exe (pid 0194) started after it. The same box came on the start that ran 27 min (session.log:2546).
W3_SESSION_LOG = r"""droiddeck-game-env: launch header: app 292030 | Proton DroidDeck-Proton 11-11.10 (1793491067 DroidDeck-Proton-11-11.10) | exe REDprelauncher.exe | launch options: none | app settings for this game: none | shared: DOTNET_EnableWriteXorExecute=0
1202438.521:015c:0160:trace:loaddll:build_module Loaded L"S:\\steamapps\\common\\The Witcher 3\\REDprelauncher.exe" at 7BE30000: native
1202438.909:016c:0170:trace:loaddll:build_module Loaded L"S:\\steamapps\\common\\The Witcher 3\\setup_redlauncher.exe" at 00400000: native
1202439.135:016c:0170:trace:msgbox:MSGBOX_OnInit L"Path not fpund."
1202441.667:0194:0198:trace:loaddll:build_module Loaded L"S:\\steamapps\\common\\The Witcher 3\\bin\\x64\\witcher3.exe" at 0000006FF4730000: native
1202447.645:003c:0060:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x7d962fa848 stack 0x7ff7dd70
"""
W3_BOX_REASON = ("An error box shown by setup_redlauncher.exe, not the game (the launch's exe is REDprelauncher.exe): "
                 '"Path not fpund."; the start went on after it (witcher3.exe started), so this box did not end it')


class BoxOwnerReasonTest(unittest.TestCase):
    """W3START (two logs): a box is named with the process that showed it when that is not the exe Steam started, and a
    box the start went on past is not given as the game's cause."""

    def test_the_w3_box_names_setup_redlauncher_and_says_the_start_went_on(self):
        reasons = C["exit_reasons"](W3_SESSION_LOG.splitlines())
        self.assertEqual([r[0] for r in reasons], [W3_BOX_REASON])
        self.assertIn('MSGBOX_OnInit L"Path not fpund."', reasons[0][1])

    def test_a_box_the_start_went_on_past_is_no_crash_sign(self):
        reasons = C["exit_reasons"](W3_SESSION_LOG.splitlines())
        self.assertFalse(any(plain.startswith(C["EARLY_EXIT_CRASH"]) for plain, _, _ in reasons))

    def test_a_box_the_start_went_on_past_comes_after_a_real_reason(self):
        lines = W3_SESSION_LOG.splitlines() + [
            "1202442.000:0194:0198:err:module:import_dll Library d3dcompiler_47.dll (which is needed by L\"witcher3.exe\") not found"]
        reasons = C["exit_reasons"](lines)
        self.assertIn("d3dcompiler_47.dll", reasons[0][0])
        self.assertEqual(reasons[-1][0], W3_BOX_REASON)

    def test_a_childs_box_with_nothing_after_it_names_the_child_and_stays_a_crash_sign(self):
        lines = [l for l in W3_SESSION_LOG.splitlines() if "witcher3.exe" not in l]
        reasons = C["exit_reasons"](lines)
        self.assertEqual([r[0] for r in reasons], [
            "The game showed an error box (shown by setup_redlauncher.exe, not the launch's exe REDprelauncher.exe): "
            '"Path not fpund."'])
        self.assertTrue(reasons[0][0].startswith(C["EARLY_EXIT_CRASH"]))

    def test_the_launch_exes_own_box_is_said_as_before(self):
        lines = [l.replace("016c:0170:trace:msgbox", "015c:0160:trace:msgbox") for l in W3_SESSION_LOG.splitlines()
                 if "witcher3.exe" not in l]
        self.assertEqual([r[0] for r in C["exit_reasons"](lines)], ['The game showed an error box: "Path not fpund."'])

    def test_without_a_header_the_first_exe_loaded_is_the_launchs_exe(self):
        lines = [l for l in W3_SESSION_LOG.splitlines() if "launch header" not in l]
        self.assertEqual([r[0] for r in C["exit_reasons"](lines)], [W3_BOX_REASON])

    def test_the_at_exit_why_line_names_the_process(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = C["write_at_exit"]("292030", "The Witcher 3", "DroidDeck-Proton 11-11.10", 3, 14, code=0, session_dir=tmp,
                                      proc=tmp, lines=W3_SESSION_LOG.splitlines())
            why = [l for l in Path(path).read_text().splitlines() if l.startswith("Why: ")]
        self.assertTrue(why[0].startswith("Why: " + W3_BOX_REASON + "; Wine/Proton's line: "), why)


class AntiCheatReasonTest(unittest.TestCase):
    """MSGBOX-WHY: a start of a known anti-cheat bootstrapper that closed without a frame says the anti-cheat could not start.
    Names: Proton's own Wine (kernelbase.dll, Proton Experimental) knows the EAC launcher by "\\start_protected_game.exe"."""

    def test_easy_anti_cheat_without_a_box(self):
        reasons = C["exit_reasons"](_box_log(box=False))
        self.assertEqual([r[0] for r in reasons], ["The game's anti-cheat (Easy Anti-Cheat, start_protected_game.exe) could not start"])
        self.assertFalse(reasons[0][2])

    def test_the_bootstrapper_is_known_from_its_loaded_exe_without_the_header(self):
        reasons = C["exit_reasons"](_box_log(header=False))
        self.assertEqual([r[0] for r in reasons], [YJQF_BOX_REASON])

    def test_other_bootstrapper_names(self):
        for exe, name in (("start_protected_game_x64.exe", "Easy Anti-Cheat"), ("EasyAntiCheat_EOS_Setup.exe", "Easy Anti-Cheat"),
                          ("DayZ_BE.exe", "BattlEye"), ("BEService_x64.exe", "BattlEye")):
            with self.subTest(exe=exe):
                reasons = C["exit_reasons"](_box_log(exe=exe, box=False))
                self.assertEqual([r[0] for r in reasons], ["The game's anti-cheat (%s, %s) could not start" % (name, exe)])

    def test_a_plain_game_names_nothing(self):
        self.assertEqual(C["exit_reasons"](_box_log(exe="hero_siege.exe", box=False)), [])

    def test_a_bootstrapper_that_never_started_is_named_by_windows_only(self):
        lines = ['droiddeck-game-env: launch header: app 1 | Proton x | exe start_protected_game.exe | launch options: none',
                 '0024:err:steam:run_process Failed to create process L"\\"S:\\\\g\\\\start_protected_game.exe\\"": 2']
        reasons = C["exit_reasons"](lines)
        self.assertEqual([r[0] for r in reasons],
                         ["Windows could not find the game's exe (error 2, file not found: start_protected_game.exe)"])


class NestedExceptionOwnerTest(unittest.TestCase):
    """MSGBOX-WHY (row 260's fallback): Wine's nested exception names a reason only on the game's own process."""

    def test_on_wines_driver_hosts_it_is_not_a_reason(self):
        self.assertEqual(C["exit_reasons"](_box_log(exe="hero_siege.exe", box=False)), [])

    def test_on_the_games_process_it_is_named_when_nothing_else_is(self):
        lines = _box_log(exe="hero_siege.exe", box=False) + [
            "260813.390:0158:0160:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x1 stack 0x2"]
        reasons = C["exit_reasons"](lines)
        self.assertEqual([r[0] for r in reasons], [YJQF_REASON])
        self.assertIn(":0158:0160:", reasons[0][1])

    def test_a_reused_process_id_belongs_to_its_new_exe(self):
        # the pid of a winedevice.exe of an earlier wineserver run, reused by the game in this one
        lines = _box_log(exe="hero_siege.exe", box=False) + [
            '260820.000:003c:0040:trace:loaddll:build_module Loaded L"S:\\\\g\\\\game.exe" at 0000006FFA3B0000: native',
            '260820.000:003c:0040:trace:loaddll:build_ntdll_module Loaded L"C:\\\\windows\\\\system32\\\\ntdll.dll" at 1: builtin',
            "260821.000:003c:0094:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x1 stack 0x2"]
        self.assertEqual([r[0] for r in C["exit_reasons"](lines)], [YJQF_REASON])


if __name__ == "__main__":
    unittest.main()


# Ledger 342 (a player log, Xiaomi 15T, test49, session 2026-11-11-02-steam): the Steam-mode shortcut Tomb Raider (2903003367)
# closed 3x after 13-18 s without a frame, exit code 0, and the at-exit 'Why' blamed Proton's 'unable to use parent for game drive,
# path ' (session.log:516/1033/1158). That line is not a failure: Proton prints it when STEAM_COMPAT_LIBRARY_PATHS has an empty entry
# (a shortcut outside every Steam library: '"" in install_path' is true) and only leaves the S: drive out; the game started right
# after it (TombRaider.exe loaded, session.log:881) and F10 saw the same line in sessions that showed frames (Soma, GTAIV, P5R).
# What differs from his sessions that ran (04/05-tomb-raider, WINEDLLOVERRIDES=winmm,version=n,b): the game's folder has its own
# WINMM.dll and Wine loaded its built-in one in its place (session.log:913 '... WINMM.dll ... builtin'; 05: 'native'); the game then
# ended itself at once (03-tomb-raider, direct launch, same 'builtin' line, closed after 10 s, 4 in a row).
KCL_LINES = [
    "ProtonFixes[23473] INFO: No early stage global protonfix found for UNKNOWN (2903003367)",
    "Proton: Upgrading prefix from None to GE-Proton11-11 (/root/.local/share/Steam/steamapps/compatdata/2903003367/)",
    "Proton: Error: unable to use parent for game drive, path ",
    "70889.332:003c:0090:err:nsi:poll_events bind failed, errno 13.",
    "70890.241:0098:00d0:err:wineusb:usb_init Failed to initialize libusb: Other error",
    "70894.313:0020:0024:err:steamclient:steamclient_init_registry Failed to connect to Steam",
    '70895.012:0158:015c:trace:loaddll:build_module Loaded L"Z:\\\\root\\\\Storage\\\\Download\\\\ADM\\\\Tomb Raider Definitive Edition\\\\TombRaider.exe" at 0000006FF6E20000: native',
    '70895.012:0158:015c:trace:loaddll:build_ntdll_module Loaded L"C:\\\\windows\\\\system32\\\\ntdll.dll" at 0000006FFFDA0000: builtin',
    '70895.265:0158:015c:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\user32.dll" at 0000006FFE450000: builtin',
    '70895.423:0158:015c:trace:loaddll:build_module Loaded L"Z:\\\\root\\\\Storage\\\\Download\\\\ADM\\\\Tomb Raider Definitive Edition\\\\XCurl.dll" at 0000006FF6D30000: native',
    '70895.519:0158:015c:trace:loaddll:build_module Loaded L"Z:\\\\root\\\\Storage\\\\Download\\\\ADM\\\\Tomb Raider Definitive Edition\\\\WINMM.dll" at 0000006FF6AC0000: builtin',
    '70895.520:0158:015c:trace:loaddll:build_module Loaded L"Z:\\\\root\\\\Storage\\\\Download\\\\ADM\\\\Tomb Raider Definitive Edition\\\\binkw64.dll" at 0000000180000000: native',
    '70895.834:0158:015c:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\imm32.dll" at 0000006FFE130000: builtin',
    "Game Recording - game stopped [gameid=12468304521476440064]",
    "Removing process 24527 for gameID 12468304521476440064",
]


class GameDriveAndAppLocalDllTest(unittest.TestCase):
    def test_the_game_drive_line_is_never_a_reason(self):
        self.assertIsNone(C["reason_of"]("Proton: Error: unable to use parent for game drive, path "))
        self.assertIsNone(C["reason_of"]("Proton: Error: unable to use parent for game drive, path /mnt/droiddeck/steamapps"))
        reasons = C["exit_reasons"](KCL_LINES)
        self.assertTrue(all("game drive" not in r[0] and "game drive" not in r[1] for r in reasons), reasons)

    def test_the_games_own_winmm_loaded_as_wines_builtin_is_named_with_the_override(self):
        reasons = C["exit_reasons"](KCL_LINES)
        self.assertTrue(reasons, "no reason named")
        plain, line, never = reasons[0]
        self.assertIn("WINMM.dll", plain)
        self.assertIn("WINEDLLOVERRIDES=winmm=n,b", plain)
        self.assertIn("Tomb Raider Definitive Edition\\\\WINMM.dll", line)
        self.assertFalse(never)  # the exe did start

    def test_a_native_load_or_wines_own_copy_is_not_a_reason(self):
        native = [l.replace("WINMM.dll\" at 0000006FF6AC0000: builtin", "WINMM.dll\" at 0000006FF6B50000: native") for l in KCL_LINES]
        self.assertEqual([], [r for r in C["exit_reasons"](native) if "WINMM" in r[0]])
        own = ['70895.519:0158:015c:trace:loaddll:build_module Loaded L"C:\\\\windows\\\\system32\\\\winmm.dll" at 0000006FF67B0000: builtin']
        self.assertEqual([], C["exit_reasons"](own))
        # a game folder's d3d/dxgi/vulkan copy loaded as built-in is the normal DXVK/vkd3d path, never a reason
        dx = ['1.0:0158:015c:trace:loaddll:build_module Loaded L"Z:\\\\g\\\\dxgi.dll" at 0000006FF67B0000: builtin']
        self.assertEqual([], C["exit_reasons"](dx))
