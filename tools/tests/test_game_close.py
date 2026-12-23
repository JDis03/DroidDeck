"""Game close (a G720 tablet, Overwatch 2): changed settings were kept only when the game closed itself (in-game Exit, ~15 s);
droiddeckctl quit and the session Stop killed it within ~3 s and the changes were lost. The Stop and quit now ask
the game to close the normal way first (WM_DELETE_WINDOW to its windows: Wine's WM_CLOSE, as Alt+F4), wait a
bounded time for it to exit, and only then stop as before. A hung game (no answer to Wine's ping) is not waited for.

The agent side runs against a fake X server and a fake /proc; the service side is read from its source.
"""
import importlib.machinery
import importlib.util
import json
import re
import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "tools/linuxfs/overlay/usr/local/bin/droiddeck-agent"
SERVICE = REPO / "app/src/main/java/com/droiddeck/launcher/session/SessionService.kt"
loader = importlib.machinery.SourceFileLoader("droiddeck_agent_close", str(SCRIPT))
spec = importlib.util.spec_from_loader(loader.name, loader)
agent = importlib.util.module_from_spec(spec)
loader.exec_module(agent)

ATOMS = {"WM_PROTOCOLS": 100, "WM_DELETE_WINDOW": 101, "_NET_WM_PING": 102}


class Clock:
    def __init__(self):
        self.t = 0.0

    def __call__(self):
        return self.t

    def sleep(self, seconds):
        self.t += seconds


class FakeGame:
    """One game process with one window. It answers pings when responsive and exits [exit_after] s after a close."""

    def __init__(self, proc, pid, window, comm="Overwatch.exe", app_id="2357570", responsive=True,
                 exit_after=15.0, protocols=("WM_DELETE_WINDOW", "_NET_WM_PING"), state="S", tag=None,
                 hangs_after_close=False):
        self.hangs_after_close = hangs_after_close
        self.proc, self.pid, self.window = proc, pid, window
        self.responsive, self.exit_after = responsive, exit_after
        self.protocols = [ATOMS[p] for p in protocols]
        self.closed_at = None
        self.tag = tag
        root = proc / str(pid)
        root.mkdir(parents=True)
        (root / "comm").write_text(comm + "\n")
        (root / "stat").write_text("%d (%s) %s 1 0 0" % (pid, comm, state))
        env = {"SteamAppId": app_id} if app_id else {}
        (root / "environ").write_bytes(b"\0".join(b"%s=%s" % (k.encode(), v.encode()) for k, v in env.items()) + b"\0")

    def tick(self, now):
        if self.closed_at is not None and now - self.closed_at >= self.exit_after:
            stat = self.proc / str(self.pid) / "stat"
            if stat.exists():
                for f in (self.proc / str(self.pid)).iterdir():
                    f.unlink()
                (self.proc / str(self.pid)).rmdir()


class FakeX:
    root = 1

    def __init__(self, games, clock):
        self.games, self.clock = games, clock
        self.sent = []
        self.events = []
        self.closed = False

    def atom(self, name):
        return ATOMS[name]

    def prop(self, window, name):
        assert name == "WM_PROTOCOLS"
        return next(g.protocols for g in self.games if g.window == window)

    def select(self, window, mask):
        self.selected = (window, mask)

    def client_message(self, destination, mask, window, kind, data):
        self.sent.append((window, kind, data[0]))
        game = next(g for g in self.games if g.window == window)
        if data[0] == ATOMS["_NET_WM_PING"] and game.responsive:
            self.events.append(struct.pack("<BBHII5I", 33 | 0x80, 32, 0, self.root, ATOMS["WM_PROTOCOLS"],
                                           data[0], data[1], data[2], 0, 0))
        if data[0] == ATOMS["WM_DELETE_WINDOW"] and game.responsive:
            game.closed_at = self.clock()
            if game.hangs_after_close:  # stops pumping its messages and never exits
                game.responsive = False
                game.exit_after = float("inf")

    def event_within(self, seconds):
        if self.events:
            return self.events.pop(0)
        self.clock.sleep(seconds)
        return None

    def close(self):
        self.closed = True

    def windows(self):
        for g in self.games:
            g.tick(self.clock())
        return [{"window": g.window, "map": "viewable", "pid": g.pid, "appId": g.tag}
                for g in self.games if (g.proc / str(g.pid)).exists()]


class CloseBase(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.proc = Path(temp.name) / "proc"
        self.proc.mkdir()
        self.clock = Clock()

    def close(self, games, **kw):
        x = FakeX(games, self.clock)

        def sleep(seconds):
            self.clock.sleep(seconds)
            for g in games:
                g.tick(self.clock())

        answer = agent.close_game(shown=[":1"], connect=lambda d: x, list_windows=lambda server: server.windows(),
                                  proc=self.proc, clock=self.clock, sleep=sleep, **kw)
        self.assertTrue(x.closed, "the X connection is closed")
        return answer, x


class CloseGameTest(CloseBase):

    def test_the_game_is_asked_to_close_and_the_wait_ends_when_it_exits(self):
        game = FakeGame(self.proc, 4242, 0x600001, exit_after=15.0)
        answer, x = self.close([game], wait=30)
        self.assertEqual("closed", answer["result"])
        self.assertEqual(1, answer["asked"])
        self.assertEqual([4242], answer["pids"])
        self.assertIn((0x600001, "WM_PROTOCOLS", ATOMS["WM_DELETE_WINDOW"]), x.sent)
        self.assertGreaterEqual(answer["seconds"], 15.0)
        self.assertLess(answer["seconds"], 16.0, "no wait past the game's exit")

    def test_a_game_that_ignores_the_close_is_left_to_the_hard_stop_after_the_wait(self):
        game = FakeGame(self.proc, 4242, 0x600001, exit_after=999)
        answer, _ = self.close([game], wait=30)
        self.assertEqual("timeout", answer["result"])
        self.assertLessEqual(answer["seconds"], 30.5)

    def test_a_hung_game_is_not_asked_and_not_waited_for(self):
        game = FakeGame(self.proc, 4242, 0x600001, responsive=False)
        answer, x = self.close([game], wait=30)
        self.assertEqual("hung", answer["result"])
        self.assertEqual(0, answer["asked"])
        self.assertNotIn(ATOMS["WM_DELETE_WINDOW"], [s[2] for s in x.sent])
        self.assertLessEqual(answer["seconds"], agent.CLOSE_PING_S + 0.5)

    def test_a_stopped_game_process_is_hung(self):
        game = FakeGame(self.proc, 4242, 0x600001, state="T")
        answer, x = self.close([game], wait=30)
        self.assertEqual("hung", answer["result"])
        self.assertEqual([], x.sent)

    def test_steam_and_wine_windows_are_never_closed(self):
        steam = FakeGame(self.proc, 100, 0x200001, comm="steamwebhelper", app_id=None, tag=769)
        desktop = FakeGame(self.proc, 101, 0x300001, comm="explorer.exe", app_id="2357570")
        answer, x = self.close([steam, desktop], wait=30)
        self.assertEqual("no-window", answer["result"])
        self.assertEqual([], x.sent)

    def test_only_the_named_app_is_closed(self):
        other = FakeGame(self.proc, 300, 0x700001, comm="Other.exe", app_id="413150")
        game = FakeGame(self.proc, 301, 0x700002, app_id="2357570", exit_after=1)
        answer, x = self.close([other, game], wait=30, app_id=2357570)
        self.assertEqual("closed", answer["result"])
        self.assertEqual([301], answer["pids"])
        self.assertNotIn(0x700001, [s[0] for s in x.sent])

    def test_a_window_without_the_close_protocol_is_not_waited_for(self):
        game = FakeGame(self.proc, 4242, 0x600001, protocols=("_NET_WM_PING",))
        answer, _ = self.close([game], wait=30)
        self.assertEqual("no-close", answer["result"])

    def test_wait_zero_turns_it_off(self):
        answer = agent.close_game(wait=0, shown=[":1"], connect=lambda d: self.fail("no X connection when off"))
        self.assertEqual("off", answer["result"])

    def test_the_default_wait_comes_from_droiddeck_env(self):
        self.assertEqual(60.0, agent.close_wait_default({}))
        self.assertEqual(45.0, agent.close_wait_default({"DD_GAME_CLOSE_WAIT": "45"}))
        self.assertEqual(120.0, agent.close_wait_default({"DD_GAME_CLOSE_WAIT": "900"}))
        self.assertEqual(60.0, agent.close_wait_default({"DD_GAME_CLOSE_WAIT": "x"}))


class CloseV2Test(CloseBase):
    """v2 (r7b, a G720 tablet): the wait runs only while the game is alive AND pumping; the app drives it in short steps."""

    def test_the_default_wait_is_sixty_seconds(self):
        # OW2 needed 19-25 s on a G720 tablet; slower phones need more.
        self.assertEqual(60.0, agent.CLOSE_WAIT_S)
        self.assertEqual(60.0, agent.close_wait_default({}))

    def test_a_game_that_stops_pumping_while_closing_is_hung_after_ten_seconds(self):
        game = FakeGame(self.proc, 4242, 0x600001, hangs_after_close=True)
        answer, x = self.close([game], wait=60)
        self.assertEqual("hung", answer["result"])
        self.assertEqual(1, answer["asked"])
        self.assertGreaterEqual(answer["seconds"], agent.CLOSE_HANG_S)
        self.assertLessEqual(answer["seconds"], agent.CLOSE_HANG_S + agent.CLOSE_REPING_S + agent.CLOSE_PING_S + 1)
        pings = [s for s in x.sent if s[2] == ATOMS["_NET_WM_PING"]]
        self.assertGreaterEqual(len(pings), 3, "re-pinged while waiting")

    def test_a_game_that_keeps_pumping_gets_the_whole_wait(self):
        game = FakeGame(self.proc, 4242, 0x600001, exit_after=45.0)
        answer, _ = self.close([game], wait=60)
        self.assertEqual("closed", answer["result"])
        self.assertGreaterEqual(answer["seconds"], 45.0)

    def test_detach_asks_and_answers_at_once(self):
        game = FakeGame(self.proc, 4242, 0x600001, exit_after=20.0)
        answer, x = self.close([game], wait=60, detach=True)
        self.assertEqual("asked", answer["result"])
        self.assertEqual([4242], answer["pids"])
        self.assertEqual([0x600001], answer["windows"])
        self.assertLess(answer["seconds"], agent.CLOSE_PING_S + 0.5)
        self.assertIn((0x600001, "WM_PROTOCOLS", ATOMS["WM_DELETE_WINDOW"]), x.sent)

    def status(self, games, pids, windows):
        x = FakeX(games, self.clock)
        for g in games:
            g.tick(self.clock())
        return agent.close_status(pids, windows, shown=[":1"], connect=lambda d: x,
                                  list_windows=lambda server: server.windows(), proc=self.proc, clock=self.clock)

    def test_status_says_running_and_pumping(self):
        game = FakeGame(self.proc, 4242, 0x600001)
        self.assertEqual((True, True), (lambda a: (a["running"], a["pumping"]))(self.status([game], [4242], [0x600001])))

    def test_status_says_not_pumping_for_a_hung_game(self):
        game = FakeGame(self.proc, 4242, 0x600001, responsive=False)
        answer = self.status([game], [4242], [0x600001])
        self.assertEqual((True, False), (answer["running"], answer["pumping"]))
        self.assertLessEqual(answer["seconds"], agent.CLOSE_STATUS_PING_S + 0.5)

    def test_status_after_the_game_exited(self):
        game = FakeGame(self.proc, 4242, 0x600001, exit_after=0)
        game.closed_at = 0.0
        answer = self.status([game], [4242], [0x600001])
        self.assertFalse(answer["running"])

    def test_status_with_no_window_left_does_not_claim_a_hang(self):
        # The game took its window down and is saving: running, pumping unknown.
        FakeGame(self.proc, 4242, 0x600001)
        answer = self.status([], [4242], [0x600001])
        self.assertEqual((True, None), (answer["running"], answer["pumping"]))


def wine_process(proc, pid, program, prefix="/pfx", windows_path=None, comm=None, env=None, state="S"):
    """A Wine process with no X window of its own: comm, stat, environ (WINEPREFIX...) and cmdline (Windows argv[0])."""
    root = proc / str(pid)
    root.mkdir(parents=True)
    comm = comm or program[:15]
    (root / "comm").write_text(comm + "\n")
    (root / "stat").write_text("%d (%s) %s 1 0 0" % (pid, comm, state))
    values = {"WINEPREFIX": prefix, "WINEDEBUG": "+timestamp,+pid"}
    values.update(env or {})
    (root / "environ").write_bytes(b"\0".join(b"%s=%s" % (k.encode(), v.encode()) for k, v in values.items()) + b"\0")
    (root / "cmdline").write_bytes((windows_path or "C:\\Program Files (x86)\\World of Warcraft\\_retail_\\" + program)
                                   .encode() + b"\0")
    return root


class Popen:
    def __init__(self):
        self.calls = []

    def __call__(self, argv, **kw):
        self.calls.append((argv, kw))
        return self

    def wait(self):
        return 0


class DesktopCloseTest(CloseBase):
    """Nexus (a MT6899 phone): Battle.net runs in Wine's virtual desktop (explorer.exe /desktop=droiddeck,1558x720).
    The only X window is explorer.exe's desktop and WoW in it has none of its own: the Stop found no window and
    killed WoW after 0.2 s (events.jsonl: game_close no-window, 160 ms), its addon settings lost. Through the Forever
    Plus launcher (no virtual desktop) WoW had its own window, closed itself in 24 s and kept them. Now WoW in the
    desktop is asked through Wine's taskkill without /F (WM_CLOSE, as Alt+F4); the window path is unchanged."""

    def setUp(self):
        super().setUp()
        self.loader = Path(self.proc.parent) / "proton" / "files" / "bin" / "wine"
        self.loader.parent.mkdir(parents=True)
        self.loader.write_text("#!/bin/sh\n")
        self.loader.chmod(0o755)
        self.popen = Popen()

    def desktop(self, prefix="/pfx"):
        desk = FakeGame(self.proc, 500, 0x2400007, comm="explorer.exe", app_id=None)
        (self.proc / "500" / "environ").write_bytes(b"WINEPREFIX=%s\0" % prefix.encode())
        (self.proc / "500" / "cmdline").write_bytes(
            b"C:\\windows\\system32\\explorer.exe\0/desktop=droiddeck,1558x720\0C:\\Battle.net\\Battle.net.exe\0")
        return desk

    def wow(self, pid=600, **kw):
        env = kw.pop("env", {"WINELOADER": str(self.loader)})
        return wine_process(self.proc, pid, kw.pop("program", "Wow-ARM64.exe"), env=env, **kw)

    def close(self, games, **kw):
        kw.setdefault("popen", self.popen)
        return super().close(games, **kw)

    def test_wow_in_wines_desktop_is_asked_through_taskkill_without_force(self):
        desk = self.desktop()
        self.wow()
        answer, x = self.close([desk], wait=60, detach=True)
        self.assertEqual("asked", answer["result"])
        self.assertEqual([600], answer["pids"])
        self.assertEqual([], answer["windows"])
        self.assertTrue(answer["desktop"])
        self.assertEqual([], x.sent, "explorer.exe's desktop itself is never closed")
        (argv, kw), = self.popen.calls
        self.assertEqual([str(self.loader), "explorer.exe", "/desktop=droiddeck,1558x720", "taskkill.exe", "/IM",
                          "Wow-ARM64.exe"], argv, "inside WoW's desktop: from another one taskkill finds no window")
        self.assertNotIn("/F", [a.upper() for a in argv], "no /F: WM_CLOSE, the game's own close")
        self.assertEqual("/pfx", kw["env"]["WINEPREFIX"], "the game's own prefix and wineserver")
        self.assertEqual("-all", kw["env"]["WINEDEBUG"])
        self.assertTrue(kw["start_new_session"])

    def test_wines_own_child_variables_are_not_passed_on(self):
        desk = self.desktop()
        self.wow(env={"WINELOADER": str(self.loader), "WINESERVERSOCKET": "73", "WINELOADERNOEXEC": "1", "LANG": "C"})
        self.close([desk], wait=60, detach=True)
        env = self.popen.calls[0][1]["env"]
        self.assertNotIn("WINESERVERSOCKET", env, "wine: Bad server socket 73")
        self.assertNotIn("WINELOADERNOEXEC", env)
        self.assertEqual("C", env["LANG"])

    def test_an_explorer_without_a_named_desktop_stops_as_before(self):
        desk = self.desktop()
        (self.proc / "500" / "cmdline").write_bytes(b"explorer.exe\0")
        self.wow()
        answer, _ = self.close([desk], wait=60, detach=True)
        self.assertEqual("no-close", answer["result"])
        self.assertEqual([], self.popen.calls)

    def test_the_wait_ends_when_wow_exits(self):
        desk = self.desktop()
        root = self.wow()
        clock = self.clock

        class Exiting(FakeGame):
            def tick(self, now):
                if now >= 24.0 and root.exists():
                    for f in root.iterdir():
                        f.unlink()
                    root.rmdir()
        desk.__class__ = Exiting
        answer, _ = self.close([desk], wait=60)
        self.assertEqual("closed", answer["result"])
        self.assertGreaterEqual(answer["seconds"], 24.0)
        self.assertLess(answer["seconds"], 25.0)

    def test_wow_that_does_not_exit_is_left_to_the_hard_stop_after_the_wait(self):
        desk = self.desktop()
        self.wow()
        answer, _ = self.close([desk], wait=60)
        self.assertEqual("timeout", answer["result"], "no window to ping: not taken for hung, only the wait ends it")
        self.assertLessEqual(answer["seconds"], 60.5)

    def test_only_wow_is_asked_battle_net_and_its_agent_are_not(self):
        desk = self.desktop()
        self.wow(pid=601, program="Battle.net.exe")
        self.wow(pid=602, program="Agent.exe")
        answer, _ = self.close([desk], wait=60, detach=True)
        self.assertEqual("no-window", answer["result"])
        self.assertEqual([], self.popen.calls)

    def test_wow_in_another_prefix_is_not_asked(self):
        desk = self.desktop("/pfx")
        self.wow(prefix="/other")
        answer, _ = self.close([desk], wait=60, detach=True)
        self.assertEqual("no-window", answer["result"])
        self.assertEqual([], self.popen.calls)

    def test_without_a_shown_desktop_nothing_is_asked(self):
        self.wow()
        answer, _ = self.close([], wait=60, detach=True)
        self.assertEqual("no-window", answer["result"])
        self.assertEqual([], self.popen.calls)

    def test_a_steam_apps_close_never_takes_this_path(self):
        desk = self.desktop()
        self.wow()
        answer, _ = self.close([desk], wait=60, detach=True, app_id=2357570)
        self.assertEqual("no-window", answer["result"])
        self.assertEqual([], self.popen.calls)

    def test_no_wine_loader_stops_as_before(self):
        desk = self.desktop()
        self.wow(env={"PATH": "/nowhere"})
        with patch.object(agent.os, "readlink", side_effect=OSError):
            answer, _ = self.close([desk], wait=60, detach=True)
        self.assertEqual("no-close", answer["result"])
        self.assertEqual([], self.popen.calls)

    def test_the_loader_is_found_in_the_tools_files_bin(self):
        desk = self.desktop()
        self.wow(env={"STEAM_COMPAT_TOOL_PATHS": str(self.loader.parents[2])})
        with patch.object(agent.os, "readlink", side_effect=OSError):
            answer, _ = self.close([desk], wait=60, detach=True)
        self.assertEqual("asked", answer["result"])
        self.assertEqual(str(self.loader), self.popen.calls[0][0][0])

    def test_a_stopped_wow_is_hung_and_not_asked(self):
        desk = self.desktop()
        self.wow(state="T")
        answer, _ = self.close([desk], wait=60, detach=True)
        self.assertEqual("hung", answer["result"])
        self.assertEqual([], self.popen.calls)

    def test_the_program_name_falls_back_to_comm(self):
        desk = self.desktop()
        self.wow(windows_path="", comm="Wow.exe", program="Wow.exe")
        answer, _ = self.close([desk], wait=60, detach=True)
        self.assertEqual("asked", answer["result"])
        self.assertEqual(["/IM", "Wow.exe"], self.popen.calls[0][0][4:])

    def test_wow_with_its_own_window_keeps_the_window_close(self):
        # Forever Plus: no virtual desktop, WoW's own X window takes WM_DELETE_WINDOW as before.
        game = FakeGame(self.proc, 4242, 0x2800001, comm="Wow-ARM64.exe", app_id=None, exit_after=24.0)
        answer, x = self.close([game], wait=60)
        self.assertEqual("closed", answer["result"])
        self.assertIn((0x2800001, "WM_PROTOCOLS", ATOMS["WM_DELETE_WINDOW"]), x.sent)
        self.assertEqual([], self.popen.calls)
        self.assertNotIn("desktop", answer)

    def test_status_with_no_windows_follows_the_pids(self):
        self.wow()
        x = FakeX([], self.clock)
        answer = agent.close_status([600], [], shown=[":1"], connect=lambda d: x,
                                    list_windows=lambda server: server.windows(), proc=self.proc, clock=self.clock)
        self.assertEqual((True, None), (answer["running"], answer["pumping"]))


class RequestsTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name)
        (self.dir / "resp").mkdir()

    def ask(self, request):
        path = self.dir / "req.json"
        path.write_text(json.dumps(request))
        agent.answer(self.dir, path)
        return json.loads((self.dir / "resp" / "req.json").read_text())

    def test_close_game_is_a_request(self):
        with patch.object(agent, "close_game", return_value={"result": "closed", "asked": 1, "seconds": 2.0}) as close:
            answer = self.ask({"kind": "close-game", "closeWait": 30})
        self.assertTrue(answer["ok"], answer)
        self.assertEqual("closed", answer["result"])
        close.assert_called_once_with(None, 30.0, detach=False)

    def test_close_game_detach_and_close_status_are_requests(self):
        with patch.object(agent, "close_game", return_value={"result": "asked"}) as close:
            self.assertTrue(self.ask({"kind": "close-game", "closeWait": 60, "detach": True})["ok"])
        close.assert_called_once_with(None, 60.0, detach=True)
        with patch.object(agent, "close_status", return_value={"running": True, "pumping": True}) as status:
            answer = self.ask({"kind": "close-status", "pids": [4242], "windows": [6291457]})
        self.assertTrue(answer["ok"], answer)
        status.assert_called_once_with([4242], [6291457])
        self.assertEqual("INVALID_REQUEST", self.ask({"kind": "close-status", "pids": ["x"], "windows": []})["error"]["code"])

    def test_close_wait_is_checked(self):
        for bad in (-1, 121, "soon"):
            answer = self.ask({"kind": "close-game", "closeWait": bad})
            self.assertEqual("INVALID_REQUEST", answer["error"]["code"], bad)

    def test_quit_asks_the_game_to_close_before_the_clients_terminate(self):
        calls = []
        running = [True]

        def close_game(app_id, wait=None):
            calls.append(("close", app_id, wait))
            running[0] = False
            return {"result": "closed", "seconds": 14.0}

        def cdp_eval(*a, **kw):
            calls.append(("terminate",))
            return {}

        with patch.object(agent, "close_game", side_effect=close_game), \
                patch.object(agent, "cdp_eval", side_effect=cdp_eval), \
                patch.object(agent, "game_pids", side_effect=lambda app: [77] if running[0] else []):
            answer = self.ask({"kind": "quit", "appId": 2357570, "timeout": 15, "closeWait": 30})
        self.assertTrue(answer["ok"], answer)
        self.assertEqual([("close", 2357570, 30.0)], calls, "the game closed itself: no TerminateApp, no signals")
        self.assertEqual(["close: closed after 14.0 s"], answer["steps"])

    def test_quit_still_terminates_a_game_that_did_not_close(self):
        calls = []
        with patch.object(agent, "close_game", return_value={"result": "timeout", "seconds": 30.0}), \
                patch.object(agent, "cdp_eval", side_effect=lambda *a, **kw: calls.append("terminate")), \
                patch.object(agent, "game_pids", side_effect=lambda app: [] if calls else [77]):
            answer = self.ask({"kind": "quit", "appId": 2357570, "timeout": 15})
        self.assertTrue(answer["ok"], answer)
        self.assertEqual(["terminate"], calls)


class ServiceStopTest(unittest.TestCase):
    """The service: the player's Stop goes through the close first; the hard stop after it is the same as before."""

    def setUp(self):
        self.src = SERVICE.read_text()

    def body(self, start):
        at = self.src.index(start)
        return self.src[at:self.src.index("\n            }\n", at)]

    def test_the_players_stop_asks_the_game_to_close_before_stopping(self):
        stop = self.body("ACTION_STOP -> {")
        self.assertIn("beginGameClose(source)", stop)
        self.assertLess(stop.index("beginGameClose(source)"), stop.rindex("stopSession(0, source)"))
        self.assertRegex(stop, r"else if \(!beginGameClose\(source\)\) \{\s*stopSession\(0, source\)")

    def test_the_close_request_goes_to_the_guest_agent_and_ends_in_the_same_stop(self):
        begin = self.src[self.src.index("private fun beginGameClose"):self.src.index("private fun endGameClose")]
        self.assertIn('put("kind", "close-game")', begin)
        self.assertIn("stopSession(0, source)", begin)
        self.assertIn('"session.game_close"', begin, "events.jsonl records how the close went")

    def test_a_second_stop_while_closing_stops_at_once(self):
        stop = self.body("ACTION_STOP -> {")
        self.assertRegex(stop, r"else if \(closingGame\) \{[^}]*endGameClose\(\)\s*stopSession\(0, source\)")

    def test_the_session_is_not_paused_while_the_game_closes(self):
        self.assertIn("if (!SessionState.running || closingGame) return", self.src)

    def test_v2_the_app_drives_the_wait_in_short_steps(self):
        begin = self.src[self.src.index("private fun beginGameClose"):self.src.index("private fun endGameClose")]
        self.assertIn("GameCloseStop.run(", begin)
        self.assertIn('put("detach", true)', begin)
        self.assertIn('put("kind", "close-status")', begin)
        self.assertIn("AgentGuest.call(app, request, answerMs, trusted = true)", begin, "each request waits only the step's answer time")
        self.assertIn("Log.i(TAG", begin, "each decision goes into app.log")

    def test_the_hard_stop_is_unchanged(self):
        # Same Steam shutdown request, same teardown order as before the close step.
        self.assertIn("if (prootPid > 1 && steamClientMayRun) askSteamToExit(prootPid)", self.src)
        self.assertIn('val request = File(LinuxRuntime.sessionRoot(this), "steam-stop")', self.src)
        self.assertRegex(self.src, r"auxiliary\.forEach \{ \(pid, started\) -> teardown\(pid, started\) \}\s*"
                                   r"if \(prootPid > 1\) teardown\(prootPid\)")


if __name__ == "__main__":
    unittest.main()
