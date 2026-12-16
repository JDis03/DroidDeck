"""S10-T55-SKY side effect (STATE 11-12 10:31, add-run.log:400): an added exe that draws only with GDI (no Vulkan device, so the
bridge writes no frames for it) and closed by itself within START_FAIL_SECONDS was counted as a start without a frame ('closed after
21 s ... without showing a frame (1 in a row)'). After START_FAIL_LIMIT (2) such starts the guard moves the title to another Proton
and arms the exit diagnostics, and ledger 342's native-first loader DLLs (droiddeck-game-env own_loader_dlls -> no_frame_before)
switch on for a Steam game whose last start "showed no frame". A launcher, settings or other 2D window that the player closed is
not a failed start: the launch's own +loaddll lines show the game's process opened Wine's display driver (winex11.drv) and no
game process loaded a 3D API (Direct3D, DXGI, Vulkan, OpenGL, DirectDraw). Only with status 0, no reason Wine/Proton named and no
kill line; anything else stays a failed start. Ledger 347's no-client step does not read frames at all (frame-independent)."""
import contextlib
import os
from pathlib import Path
import runpy
import sys
import types
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_steam_compat_fallback import Base, finished, run_text  # noqa: E402
from test_steam_compat_respect import BIN, C, MAD_MAX, TOOL  # noqa: E402

# add-run.log (an earlier build) shape: Wine's own programs, then the game's exe (pid 0158) and its display driver
GDI_LINES = [
    r'389243.899:0028:002c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\wineboot.exe" at 0000006FFFF70000: builtin',
    r'389243.899:0028:002c:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin',
    r'389245.400:0100:0104:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\explorer.exe" at 0000006FFF000000: builtin',
    r'389245.400:0100:0104:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin',
    r'389245.411:0100:0104:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\winex11.drv" at 0000006FFABC0000: builtin',
    r'389246.204:0158:015c:trace:loaddll:build_module Loaded L"Z:\\root\\Storage\\Download\\s10t55\\add\\t55add.exe" at 0000006FFA730000: native',
    r'389246.205:0158:015c:trace:loaddll:build_ntdll_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 0000006FFFDA0000: builtin',
    r'389246.300:0158:015c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\user32.dll" at 0000006FFF100000: builtin',
    r'389246.502:0158:015c:trace:loaddll:build_module Loaded L"c:\\windows\\system32\\winex11.drv" at 0000006FFABC0000: builtin',
    r'389260.138:0030:0188:warn:threadname:NtSetInformationThread Thread renamed to L"wine_threadpool_worker"',
]
D3D11 = r'389246.600:0158:015c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\d3d11.dll" at 0000006FFF200000: native'
VULKAN = r'389246.600:0158:015c:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\vulkan-1.dll" at 0000006FFF200000: builtin'
BOX = r'389246.700:0158:015c:trace:msgbox:MSGBOX_OnInit L"Could not find the game data"'
NO_WINDOW = [line for line in GDI_LINES if "winex11" not in line]


class WindowOnlyTest(unittest.TestCase):
    def test_the_add_run_shape_is_a_window_without_3d(self):
        self.assertEqual(C["window_start"](0, GDI_LINES), "t55add.exe")

    def test_a_game_process_that_loaded_a_3d_api_is_not(self):
        self.assertIsNone(C["window_start"](0, GDI_LINES + [D3D11]))
        self.assertIsNone(C["window_start"](0, GDI_LINES + [VULKAN]))
        # another game process of the launch that went 3D counts too (a launcher that started the game)
        other = [r'389247.000:0170:0174:trace:loaddll:build_module Loaded L"Z:\\g\\game.exe" at 0000000140000000: native',
                 r'389247.100:0170:0174:trace:loaddll:build_module Loaded L"C:\\windows\\system32\\d3d9.dll" at 0000006FFF200000: native']
        self.assertIsNone(C["window_start"](0, GDI_LINES + other))

    def test_no_window_no_loaddll_lines_a_reason_a_kill_or_another_status_keep_todays_count(self):
        self.assertIsNone(C["window_start"](0, NO_WINDOW))
        self.assertIsNone(C["window_start"](0, ["info: nothing traced", "err:x:y"]))
        self.assertIsNone(C["window_start"](0, GDI_LINES + [BOX]))  # the game's error box is a reason: a failed start
        self.assertIsNone(C["window_start"](0, GDI_LINES + ["kill 1001 t55add.exe"], pids={1001}))
        self.assertIsNone(C["window_start"](1, GDI_LINES))
        self.assertIsNone(C["window_start"](None, GDI_LINES))
        self.assertIsNone(C["window_start"](-11, GDI_LINES))

    def test_wines_own_windows_alone_are_not_the_games(self):
        own = GDI_LINES[:5]  # explorer.exe's desktop window only
        self.assertIsNone(C["window_start"](0, own))

    def test_the_outcome_is_not_a_failed_start_and_keeps_the_count(self):
        state = {"start_runs": {MAD_MAX: {TOOL: {"fails": 1, "last": 1}}}}
        run = {"app": MAD_MAX, "tool": TOOL, "start": 0, "end": 21, "pids": set(), "code": 0}
        self.assertEqual(C["start_run_outcome"](state, run, "nothing", window="t55add.exe"), "window")
        self.assertEqual(state["start_runs"][MAD_MAX][TOOL]["fails"], 1)
        self.assertEqual(C["start_run_outcome"](state, run, "nothing"), "fail")
        self.assertEqual(state["start_runs"][MAD_MAX][TOOL]["fails"], 2)
        # past the start window it was never a failed start; a run with frames is still "ok"
        self.assertEqual(C["start_run_outcome"](state, dict(run, end=300), "nothing", window="t55add.exe"), "ignored")
        self.assertEqual(C["start_run_outcome"](state, run, "presented", window="t55add.exe"), "ok")

    def test_judge_launch_takes_it_too(self):
        state = {}
        kind, decision, _ = C["judge_launch"](state, "/nonexistent", "3000000001", TOOL, 0, 21, "nothing", window="t55add.exe")
        self.assertEqual((kind, decision), ("window", None))
        self.assertNotIn("3000000001", state.get("start_runs", {}))


class GuardWindowTest(Base):
    """Through droiddeck-steam-compat's judge_run (a Steam launch of a 2D launcher exe)."""

    def setUp(self):
        super().setUp()
        self.session = Path(self.tmp.name) / "session"
        self.session.mkdir()
        patcher = mock.patch.dict(os.environ, {"DD_DEBUG_DIR": str(self.session)})
        patcher.start()
        self.addCleanup(patcher.stop)

    def judge(self, lines, code=0, length=21):
        (self.session / "session.log").write_text("\n".join(lines) + "\n")
        run = finished(run_text(start=0, length=length, code=code, exe="t55add.exe"))[0]
        run["log_from"] = 0
        with contextlib.redirect_stdout(self.said), contextlib.redirect_stderr(self.said):
            self.helper.judge_run(run)
        return self.said.getvalue()

    def test_two_window_starts_are_not_counted_and_nothing_moves(self):
        self.seed()
        self.judge(GDI_LINES)
        said = self.judge(GDI_LINES)
        self.assertNotIn(MAD_MAX, self.read_state().get("start_runs", {}))
        self.assertNotIn("fallbacks", self.read_state())
        self.assertNotIn("in a row", said)
        self.assertIn("not counted as a failed start", said)
        self.assertIn("t55add.exe", said)
        self.assertNotIn(C["EXIT_DIAG_SAID"], said)

    def test_a_3d_game_that_closed_without_a_frame_is_still_counted(self):
        self.seed()
        said = self.judge(GDI_LINES + [D3D11])
        self.assertEqual(self.read_state()["start_runs"][MAD_MAX][TOOL]["fails"], 1)
        self.assertIn("(1 in a row)", said)

    def test_a_window_start_that_crashed_is_still_counted(self):
        self.seed()
        self.judge(GDI_LINES, code=3)
        self.assertEqual(self.read_state()["start_runs"][MAD_MAX][TOOL]["fails"], 1)


class ProtonRunWindowTest(Base):
    """Through droiddeck-proton-run's judge (an added game started without the client)."""

    def test_a_window_start_without_the_client_is_not_counted(self):
        self.seed()
        pr = runpy.run_path(str(BIN / "droiddeck-proton-run"))
        c = dict(C)
        c.update(launch_evidence=lambda *a, **k: "nothing", launch_log_lines=lambda *a, **k: list(GDI_LINES),
                 steam_link_in_log=lambda lines: False, steam_api_fail_in_log=lambda lines: None)
        pr["judge"].__globals__["_compat"] = c
        out = []
        with mock.patch.dict(pr["judge"].__globals__, say=out.append):
            for _ in range(2):
                pr["judge"](types.SimpleNamespace(appid=MAD_MAX), TOOL, str(self.steam), 0.0, 1000.0, 1021.0, code=0,
                            env={}, exe="/root/add/t55add.exe")
        self.assertNotIn(MAD_MAX, self.read_state().get("start_runs", {}))
        self.assertTrue(any("not counted as a failed start" in line for line in out), out)
        self.assertFalse(any("in a row" in line for line in out), out)


if __name__ == "__main__":
    unittest.main()
