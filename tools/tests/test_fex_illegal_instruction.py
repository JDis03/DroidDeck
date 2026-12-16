"""FEX-SIGILL-LOG (log T027 / log T028, Galaxy A34: Resident Evil 5 closes ~29 s in without a frame). re5dx9.exe (Wine pid 0174)
gets EXCEPTION_ILLEGAL_INSTRUCTION at x86 address 01465A9C, raised by libwow64fex.dll (FEX could not run that instruction), its own handler
takes it and the game ends itself. The at-exit Why names it (address, module, the bytes there in the exe on disk, FEX's own line), the
diagnostic launch turns FEX's error lines on (FEX_SILENTLOG=0; FEX Source/Windows/Common/Logging.cpp) and the diagnostic launch's own
Proton log (exit-diag/steam-<app>.log, where Wine's lines go when PROTON_LOG=1) is read for the Why."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_respect import C, MAD_MAX  # noqa: E402
from test_steam_compat_fallback import Base  # noqa: E402

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"

# Real lines of a player log proton/steam-21690.log (1-4, 129-130, 528-538, 1462-1463, 1473, 1526-1538), unchanged.
F4H7_LOG = r"""======================
Proton: 1793568069 DroidDeck-Proton-11-11.11
SteamGameId: 21690
Command: ['/root/.local/share/Steam/steamapps/common/Resident Evil 5/Launcher.exe']
36779.118:009c:00a0:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\winedevice.exe" at 0000006FFECD0000: builtin
36779.118:009c:00a0:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
36785.518:0174:0178:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin
36785.527:0174:0178:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\wow64.dll" at 0000006FFC110000: builtin
36785.545:0174:0178:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\libwow64fex.dll" at 0000006FFA3A0000: builtin
36785.558:0174:0178:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\win32u.dll" at 0000006FFE1F0000: builtin
36785.558:0174:0178:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\wow64win.dll" at 0000006FFC080000: builtin
I 178 FEX: Loaded FEXUnixLib
36785.631:0174:0178:warn:threadname:NtSetInformationThread Thread ID 017c renamed to L"FEX:DiskCache"
36785.653:0174:0178:trace:loaddll:build_module Loaded L"S:\\steamapps\\common\\Resident Evil 5\\re5dx9.exe" at 00400000: native
36785.653:0174:0178:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 7BF50000: builtin
36785.670:0174:0178:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\kernelbase.dll" at 7BC40000: builtin
36785.671:0174:0178:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\kernel32.dll" at 7BEE0000: builtin
36789.601:0174:0178:warn:seh:dispatch_exception backtrace: --- Exception 0xc000001d.
36789.601:0174:0178:trace:seh:dispatch_exception code=c000001d (EXCEPTION_ILLEGAL_INSTRUCTION) flags=0 addr=0000000001465A9C
36789.601:0174:0178:warn:seh:virtual_unwind backtrace: 0000006FFA3A32F0: L"libwow64fex.dll" + 00000000000032F0.
36789.601:0174:0178:warn:seh:dispatch_exception backtrace: --- Exception 0xc000001d.
36789.602:0174:0178:trace:seh:dispatch_exception code=c000001d (EXCEPTION_ILLEGAL_INSTRUCTION) flags=0 addr=01465A9C
36789.602:0174:0178:trace:seh:dispatch_exception eip=01465a9c esp=01f2fea4 ebp=01f2fec0 eflags=00000246
36789.602:0174:0178:trace:seh:dispatch_exception eax=00000000 ebx=5af772ad ecx=03453554 edx=00000002
36789.602:0174:0178:trace:seh:dispatch_exception esi=0137f000 edi=01acb0f0 cs=0023 ds=002b es=002b fs=0053 gs=002b ss=002b
36789.602:0174:0178:trace:seh:call_seh_handlers calling handler at 01465AAD code=c000001d flags=0
36789.603:0174:0178:trace:seh:__regs_RtlUnwind code=c000001d flags=2
36789.603:0174:0178:trace:seh:__regs_RtlUnwind eip=01382828 esp=01f2f960 ebp=01f2f9ac eflags=00000246
36789.603:0174:0178:trace:seh:__regs_RtlUnwind eax=00000000 ebx=01f2f994 ecx=01465a9c edx=01f2fea4
36789.603:0174:0178:trace:seh:__regs_RtlUnwind esi=00000000 edi=01f2fbbc cs=0023 ds=002b es=002b fs=0053 gs=002b ss=002b
36789.603:0174:0178:trace:seh:__regs_RtlUnwind calling handler at 7BFA1680 code=c000001d flags=2
36789.603:0174:0178:trace:seh:__regs_RtlUnwind handler at 7BFA1680 returned 1
36842.644:009c:00b4:err:virtual:virtual_setup_exception nested exception on signal stack addr 0x7d3aebe0fc stack 0x7ff8dd60
"""
# What FEX-2609 prints for it with FEX_SILENTLOG=0 (Frontend.cpp:1590 and Core.cpp:729 through Logging.cpp:17: level, Windows thread id
# in hex, message; Wine adds no header to __wine_dbg_output). Not in the player's log (SilentLog was on): the shape the source gives.
FEX_LINES = ["E 178 Invalid instruction in entry block: 1465A9C", "E 178 Invalid or Unknown instruction: UND 0x0"]
REASON_START = "The game ran an x86 instruction that this phone's x86 translator (FEX) could not run"
# test bytes only (not RE5's: nobody here has its exe)
TEST_BYTES = bytes.fromhex("0f 0b 90 90 c3 cc cc cc cc cc cc cc cc cc cc cc".replace(" ", ""))


def fake_pe(path, image_base=0x400000, rva=0x1065000, raw_at=0x400, size=0x1000, at=0xA9C, data=TEST_BYTES):
    """A minimal PE32 file: one section at [rva] (file offset [raw_at], [size] bytes) with [data] at section offset [at]."""
    header = bytearray(raw_at)
    header[0:2] = b"MZ"
    struct.pack_into("<I", header, 0x3C, 0x80)
    struct.pack_into("<4sHHIIIHH", header, 0x80, b"PE\0\0", 0x14C, 1, 0, 0, 0, 0xE0, 0x102)
    opt = 0x80 + 24
    struct.pack_into("<H", header, opt, 0x10B)
    struct.pack_into("<I", header, opt + 28, image_base)
    struct.pack_into("<I", header, opt + 56, rva + size)
    struct.pack_into("<8sIIIIIIHHI", header, opt + 0xE0, b".text", size, rva, size, raw_at, 0, 0, 0, 0, 0x60000020)
    body = bytearray(size)
    body[at:at + len(data)] = data
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(header) + bytes(body))


def lines_with_game_folder(root):
    """F4H7_LOG with Proton's Command line pointing at [root]/steamapps/common/Resident Evil 5 (the S: drive's folder)."""
    return [line.replace("/root/.local/share/Steam/", str(root) + "/") for line in F4H7_LOG.splitlines()]


class ReasonTest(unittest.TestCase):
    def test_the_real_f4h7_lines_name_the_illegal_instruction_of_the_games_own_process(self):
        reasons = C["exit_reasons"](F4H7_LOG.splitlines())
        self.assertEqual(len(reasons), 1, reasons)
        plain, line, never = reasons[0]
        self.assertEqual(plain, REASON_START + " (illegal instruction at 01465A9C in re5dx9.exe) and closed")
        self.assertIn(":0174:0178:trace:seh:dispatch_exception code=c000001d", line)
        self.assertFalse(never)
        self.assertNotIn("nested exception", plain)  # pid 009c = winedevice.exe

    def test_feXs_own_line_is_named_when_it_matches_the_address(self):
        reasons = C["exit_reasons"](F4H7_LOG.splitlines() + FEX_LINES)
        self.assertEqual(reasons[0][0], REASON_START + " (illegal instruction at 01465A9C in re5dx9.exe; FEX said: Invalid instruction "
                                                       "in entry block: 1465A9C, UND) and closed")
        other = C["exit_reasons"](F4H7_LOG.splitlines() + ["E 178 Invalid instruction in entry block: 7BC40000"])
        self.assertNotIn("FEX said", other[0][0])

    def test_the_bytes_at_that_address_come_from_the_exe_on_disk(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_pe(Path(tmp) / "steamapps/common/Resident Evil 5/re5dx9.exe")
            reasons = C["exit_reasons"](lines_with_game_folder(tmp) + FEX_LINES)
        self.assertEqual(reasons[0][0], REASON_START + " (illegal instruction at 01465A9C in re5dx9.exe, bytes there in the exe on disk: "
                                                       "0f 0b 90 90 c3 cc cc cc cc cc cc cc; FEX said: Invalid instruction in entry "
                                                       "block: 1465A9C, UND) and closed")

    def test_an_address_outside_the_files_sections_or_a_missing_exe_gives_no_bytes(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_pe(Path(tmp) / "steamapps/common/Resident Evil 5/re5dx9.exe", rva=0x1000)  # section ends far below 01465A9C
            self.assertNotIn("bytes there", C["exit_reasons"](lines_with_game_folder(tmp))[0][0])
            (Path(tmp) / "steamapps/common/Resident Evil 5/re5dx9.exe").write_bytes(b"MZ not a PE")
            self.assertNotIn("bytes there", C["exit_reasons"](lines_with_game_folder(tmp))[0][0])

    def test_in_wines_own_processes_it_is_no_reason(self):
        lines = [l.replace(":0174:", ":009c:") for l in F4H7_LOG.splitlines() if ":0174:" in l and "loaddll" not in l]
        self.assertEqual(C["exit_reasons"](F4H7_LOG.splitlines()[:6] + lines), [])

    def test_a_box_comes_first_and_the_illegal_instruction_after_it(self):
        box = '36789.700:0174:0178:trace:msgbox:MSGBOX_OnInit L"Your CPU is not supported"'
        reasons = C["exit_reasons"](F4H7_LOG.splitlines() + [box])
        self.assertEqual(reasons[0][0], 'The game showed an error box: "Your CPU is not supported"')
        self.assertTrue(reasons[1][0].startswith(REASON_START))

    def test_feXs_lines_are_kept_in_the_snapshots_launch_lines(self):
        self.assertTrue(all(C["AT_EXIT_KEEP"].search(line) for line in FEX_LINES))


class DiagLaunchLogTest(unittest.TestCase):
    """On the diagnostic launch Proton writes Wine's lines to exit-diag/steam-<app>.log, not session.log (log T029 11-07-07: 0 Wine lines
    in session.log): the Why reads that log's last run, when it was written since the start."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.session = Path(self.tmp.name) / "2026-11-09-02-steam"
        (self.session / "exit-diag").mkdir(parents=True)
        (self.session / "session.log").write_text("droiddeck-game-env: app 21690 closed at its last start without showing a frame: "
                                                  "Proton's log ... are on for this launch only\n")
        patcher = mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(self.session), "VKBRIDGE_FRAMES_DIR": str(Path(self.tmp.name) / "f")})
        patcher.start()
        self.addCleanup(patcher.stop)
        os.environ.pop("DD_LOG", None)

    def proton_log(self, text, app="21690"):
        (self.session / "exit-diag" / ("steam-%s.log" % app)).write_text(text)

    def test_the_diag_launchs_proton_log_is_read(self):
        self.proton_log(F4H7_LOG + "\n".join(FEX_LINES) + "\n")
        lines = C["launch_log_lines"](0, str(self.session), app="21690", since=time.time() - 60)
        self.assertTrue(C["exit_reasons"](lines)[0][0].startswith(REASON_START))
        self.assertIn("droiddeck-game-env: app 21690 closed", lines[0])

    def test_only_its_last_run_and_only_when_written_since_the_start(self):
        earlier = "\n".join(l for l in F4H7_LOG.splitlines()[:4]) + "\n"
        self.proton_log(F4H7_LOG + earlier)  # a later run of the same title in this file, which named nothing
        self.assertEqual(C["exit_reasons"](C["launch_log_lines"](0, str(self.session), app="21690", since=time.time() - 60)), [])
        self.proton_log(F4H7_LOG)
        old = time.time() - 3600
        os.utime(self.session / "exit-diag" / "steam-21690.log", (old, old))
        self.assertEqual(C["exit_reasons"](C["launch_log_lines"](0, str(self.session), app="21690", since=time.time() - 60)), [])
        self.assertEqual(C["exit_reasons"](C["launch_log_lines"](0, str(self.session), app="400", since=time.time() - 60)), [])

    def test_the_at_exit_file_names_it(self):
        self.proton_log(F4H7_LOG + "\n".join(FEX_LINES) + "\n")
        path = C["write_at_exit"]("21690", "Resident Evil 5", "proton-cachyos-11.0-20261015-slr-arm64", 10, 29, code=0,
                                  start_wall=time.time() - 30, log_from=0, env={})
        text = Path(path).read_text()
        why = [l for l in text.splitlines() if l.startswith("Why: ")]
        self.assertEqual(len(why), 1, why)
        self.assertTrue(why[0].startswith("Why: " + REASON_START + " (illegal instruction at 01465A9C in re5dx9.exe; FEX said"), why[0])
        self.assertIn("How it ended: exit code 0", text)
        self.assertIn("E 178 Invalid instruction in entry block: 1465A9C", text)


class DiagLaunchEnvTest(unittest.TestCase):
    """droiddeck-game-env: the diagnostic launch (only) turns FEX's error lines on; the player's own FEX_SILENTLOG is kept."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.home = Path(self.tmp.name)
        self.session = self.home / "session"
        self.session.mkdir()
        self.flags = self.home / ".local/share/droiddeck-compat/exit-diag"
        self.probe = self.home / "proton"
        self.probe.write_text("#!" + sys.executable + "\nimport json, os\nprint(json.dumps(dict(os.environ)))\n")
        self.probe.chmod(0o755)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("PROTON_", "DXVK_", "VKD3D_", "WINEDEBUG", "DD_EXIT", "FEX_"))}
        self.env.update(HOME=self.tmp.name, STEAM_COMPAT_DATA_PATH=str(self.home / "compatdata/21690"), DD_DEBUG_DIR=str(self.session))
        # 21690 is a watched title (game-env EXIT_DIAG_WATCH: a diagnostic launch at every start until a run shows a frame,
        # test_exit_diag WatchedTitleTest); this class is about the rule after that, so the title has shown a frame here
        self.flags.mkdir(parents=True, exist_ok=True)
        (self.flags / "21690.ok").write_text("1\n")

    def launch(self, **extra):
        r = subprocess.run([sys.executable, str(BIN / "droiddeck-game-env"), str(self.probe), "waitforexitandrun", "game.exe"],
                           env={**self.env, **extra}, text=True, capture_output=True, check=True)
        return json.loads(r.stdout), r.stderr

    def arm(self):
        self.flags.mkdir(parents=True, exist_ok=True)
        (self.flags / "21690").write_text("1\n")

    def test_only_the_diagnostic_launch_gets_feXs_error_lines(self):
        env, _ = self.launch()
        self.assertNotIn("FEX_SILENTLOG", env)
        self.arm()
        env, err = self.launch()
        self.assertEqual(env["FEX_SILENTLOG"], "0")
        self.assertIn("FEX's errors", err)
        env, _ = self.launch()
        self.assertNotIn("FEX_SILENTLOG", env)

    def test_the_players_own_value_is_kept(self):
        self.arm()
        env, err = self.launch(FEX_SILENTLOG="1")
        self.assertEqual(env["FEX_SILENTLOG"], "1")
        self.assertIn("kept your FEX_SILENTLOG", err)


class RearmAfterUpgradeTest(Base):
    """log T028: Resident Evil 5 had used its one diagnostic launch (9 starts in a row without a frame, '.used' kept until a run shows
    frames, which it never does), so the new FEX line would never reach his log. A diagnostic launch used by an older diagnostics set
    (its mark has no 'v<N>' or a lower one) is armed once more; one used by this set is not."""

    def flag(self, used=False):
        return self.state / "exit-diag" / (MAD_MAX + (".used" if used else ""))

    def test_an_older_diagnostics_sets_used_mark_is_armed_once_more(self):
        self.seed(auto=False)
        (self.state / "exit-diag").mkdir(parents=True, exist_ok=True)
        self.flag(used=True).write_text("1762000000000\n")  # written by the arm of an earlier build
        self.end(start=0, length=6)
        self.assertTrue(self.flag().is_file())
        self.assertIn("v%d" % C["EXIT_DIAG_VERSION"], self.flag().read_text())
        self.flag().rename(self.flag(used=True))  # the diagnostic launch took it and closed again: not armed again
        self.end(pid=1200, start=40, length=6)
        self.assertFalse(self.flag().exists())
        self.assertEqual(self.said.getvalue().count("its next start writes Proton's log"), 1)

    def test_a_current_sets_used_mark_is_armed_again_after_the_repeat_window(self):
        """log T023 (RE5): the v2 diagnostic launch was used on a start whose log never reached us and the title kept closing
        with no frame, so no later start was armed and no c000001d/eip line ever came. A used mark of this set older than
        EXIT_DIAG_REPEAT_HOURS (12) arms one more diagnostic launch; a fresh one does not."""
        self.seed(auto=False)
        (self.state / "exit-diag").mkdir(parents=True, exist_ok=True)
        used = self.flag(used=True)
        used.write_text("1762000000000 v%d\n" % C["EXIT_DIAG_VERSION"])
        self.end(start=0, length=6)
        self.assertFalse(self.flag().exists())  # used a moment ago: still one per streak
        old = time.time() - 13 * 3600
        os.utime(used, (old, old))
        self.end(pid=1200, start=40, length=6)
        self.assertTrue(self.flag().is_file())
        self.assertIn("v%d" % C["EXIT_DIAG_VERSION"], self.flag().read_text())
        self.assertEqual(self.said.getvalue().count("its next start writes Proton's log"), 1)


if __name__ == "__main__":
    unittest.main()
