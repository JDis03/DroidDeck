"""droiddeck-ui-memory: the Steam stack readout, the schedule, the DevTools notification and the helper loop, without a session."""
import base64
import hashlib
import importlib.machinery
import importlib.util
import json
from pathlib import Path
import socket
import struct
import tempfile
import threading
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
loader = importlib.machinery.SourceFileLoader("droiddeck_ui_memory", str(BIN / "droiddeck-ui-memory"))
spec = importlib.util.spec_from_loader(loader.name, loader)
um = importlib.util.module_from_spec(spec)
loader.exec_module(um)

STATUS = "Name:\tsteamwebhelper\nVmRSS:\t  500000 kB\nRssAnon:\t  200000 kB\nRssFile:\t  280000 kB\nRssShmem:\t   20480 kB\nVmSwap:\t   51200 kB\n"


def make_proc(root, pid, comm, args, status, ppid=None, maps=None):
    d = Path(root) / str(pid)
    d.mkdir()
    (d / "comm").write_text(comm + "\n")
    (d / "cmdline").write_bytes(b"\0".join(a.encode() for a in args) + b"\0")
    (d / "status").write_text(status if ppid is None else "PPid:\t%d\n%s" % (ppid, status))
    if maps is not None:
        (d / "maps").write_text(maps)


def status(anon_mb, shmem_mb=0, swap_mb=0):
    return "RssAnon:\t%d kB\nRssShmem:\t%d kB\nVmSwap:\t%d kB\n" % (anon_mb * 1024, shmem_mb * 1024, swap_mb * 1024)


class ParseTest(unittest.TestCase):
    def test_modes(self):
        self.assertEqual("on", um.parse_mode(" On "))
        self.assertEqual("measure", um.parse_mode('"measure"'))
        self.assertIsNone(um.parse_mode("maybe"))
        self.assertIsNone(um.parse_mode(None))

    def test_status_counts_anon_and_shmem_not_file(self):
        self.assertEqual({"resident_kb": 200000 + 20480, "swap_kb": 51200}, um.parse_status(STATUS))
        self.assertEqual({"resident_kb": 0, "swap_kb": 0}, um.parse_status("Name:\tx\n"))

    def test_meminfo(self):
        mem = um.parse_meminfo("MemTotal:    7340032 kB\nMemAvailable:    2097152 kB\nSwapTotal:   3670016 kB\nSwapFree:   1048576 kB\n")
        self.assertEqual({"total_mb": 7168, "available_mb": 2048, "swap_total_mb": 3584, "swap_free_mb": 1024}, mem)
        self.assertIsNone(um.parse_meminfo("")["available_mb"])

    def test_game_focus(self):
        self.assertEqual(1113560, um.game_focused({"focusedApp": 1113560}))
        for snap in ({"focusedApp": 769}, {"focusedApp": 0}, {"focusedApp": None}, {}, None, {"focusedApp": True}, {"focusedApp": "7"}):
            self.assertIsNone(um.game_focused(snap), snap)

    def test_roles(self):
        helper = "/root/.local/share/Steam/steamrtarm64/steamwebhelper"
        self.assertEqual("client", um.classify("steam", ["/root/.local/share/Steam/ubuntu12_32/steam", "-gamepadui"]))
        self.assertEqual("web helper", um.classify("steamwebhelper", [helper, "-lang=en_US"]))
        self.assertEqual("gpu process", um.classify("steamwebhelper", [helper, "--type=gpu-process"]))
        self.assertEqual("renderer", um.classify("steamwebhelper", [helper, "--type=renderer", "--lang=en"]))
        self.assertEqual("utility", um.classify("steamwebhelper", [helper, "--type=utility"]))
        self.assertEqual("other helper", um.classify("steamwebhelper", [helper, "--type=zygote"]))
        self.assertIsNone(um.classify("steam-launch-wra", ["steam-launch-wrapper", "--"]))
        self.assertIsNone(um.classify("wineserver", ["wineserver"]))


class SampleTest(unittest.TestCase):
    def test_stack_by_role(self):
        with tempfile.TemporaryDirectory() as root:
            helper = "/x/steamwebhelper"
            make_proc(root, 10, "steam", ["/x/steam"], status(12))
            make_proc(root, 11, "steamwebhelper", [helper, "-lang=en"], status(100, 20, 5))
            make_proc(root, 12, "steamwebhelper", [helper, "--type=gpu-process"], status(150))
            make_proc(root, 13, "steamwebhelper", [helper, "--type=renderer"], status(200, 0, 300))
            make_proc(root, 14, "steamwebhelper", [helper, "--type=renderer"], status(220, 0, 100))
            make_proc(root, 15, "steam-launch-wra", ["steam-launch-wrapper"], status(9))
            make_proc(root, 16, "bash", ["bash"], status(99))
            (Path(root) / "self").mkdir()
            roles = um.sample(root)
        self.assertEqual({"client", "web helper", "gpu process", "renderer"}, set(roles))
        self.assertEqual(2, roles["renderer"]["n"])
        self.assertEqual((200 + 220) * 1024, roles["renderer"]["resident_kb"])
        self.assertEqual(12 + 120 + 150 + 420, um.total_mb(roles))
        self.assertEqual(5 + 400, um.swapped_mb(roles))
        text = um.describe(roles)
        self.assertIn("renderer x2 420 (swapped 400)", text)
        self.assertIn("= 702 MB in memory, 405 MB swapped", text)

    def test_zygote_children_get_their_real_roles(self):
        # Steam's web helper on the S10+ (probe 11-19): the GPU process and the renderers keep '--type=zygote' in their
        # arguments (forked from a zygote), so the arguments alone call them 'other helper'. The parent chain and the
        # bridge's Vulkan library in the maps tell them apart: a zygote's parent is the web helper; a zygote child that
        # maps libvulkan_droidbridge.so is the GPU process; the other zygote children are renderers.
        with tempfile.TemporaryDirectory() as root:
            helper = "/x/steamwebhelper"
            bridge = "7f00000000-7f00100000 r-xp 00000000 fd:00 1 /usr/local/lib/vkbridge/libvulkan_droidbridge.so\n"
            plain = "7f00000000-7f00100000 r-xp 00000000 fd:00 2 /usr/lib/aarch64-linux-gnu/libc.so.6\n"
            make_proc(root, 10, "steam", ["/x/steam"], status(12), ppid=1)
            make_proc(root, 11, "steamwebhelper", [helper, "-lang=en"], status(66), ppid=10, maps=bridge)
            make_proc(root, 20, "steamwebhelper", [helper, "--type=zygote", "--no-zygote-sandbox"], status(13), ppid=11, maps=plain)
            make_proc(root, 21, "steamwebhelper", [helper, "--type=zygote"], status(13), ppid=11, maps=plain)
            make_proc(root, 30, "steamwebhelper", [helper, "--type=zygote", "--no-zygote-sandbox"], status(57), ppid=20, maps=plain + bridge)
            make_proc(root, 31, "steamwebhelper", [helper, "--type=zygote"], status(16), ppid=21, maps=plain)
            make_proc(root, 32, "steamwebhelper", [helper, "--type=zygote"], status(245), ppid=21, maps=plain)
            make_proc(root, 40, "steamwebhelper", [helper, "--type=utility", "--utility-sub-type=network.mojom.NetworkService"], status(16), ppid=11)
            roles = um.sample(root)
        self.assertEqual({"client", "web helper", "zygote", "gpu process", "renderer", "utility"}, set(roles))
        self.assertEqual((2, 26 * 1024), (roles["zygote"]["n"], roles["zygote"]["resident_kb"]))
        self.assertEqual((1, 57 * 1024), (roles["gpu process"]["n"], roles["gpu process"]["resident_kb"]))
        self.assertEqual((2, (16 + 245) * 1024), (roles["renderer"]["n"], roles["renderer"]["resident_kb"]))
        self.assertNotIn("other helper", roles)
        self.assertIn("gpu process 57", um.describe(roles))

    def test_unreadable_processes_are_skipped(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root) / "20").mkdir()  # no files at all
            make_proc(root, 21, "steam", ["/x/steam"], "garbage")
            roles = um.sample(root)
        self.assertEqual(0, um.total_mb(roles))
        self.assertEqual("no Steam process found", um.describe(um.sample("/nonexistent")))


class PlanTest(unittest.TestCase):
    GAME = 1113560

    def run_plan(self, mode, events, total_mb=8000):
        """events: (time, game or None, available) -> list of (time, action); MemTotal 8000 MB = low under 1000."""
        plan, out = um.Plan(), []
        plan.total_mb = total_mb
        for now, game, available in events:
            action = plan.step(now, game, available, mode)
            if action in ("trim", "measure"):
                plan.did(action, now)
            if action:
                out.append((now, action))
        return out

    # Memory-low gate (11-18, MEMCUT cut 2): every trim, the first one too, only while the phone is low on memory by the
    # bridge's line (vkb_mem_low: MemAvailable under an eighth of RAM, low until it is over a sixth again); a phone with room
    # sees no change (measure lines only). total_mb unknown = never low.
    def run_gate(self, events, total_mb=8000):
        plan, out = um.Plan(), []
        plan.total_mb = total_mb  # the Helper sets it from MemTotal on every tick
        for now, game, available in events:
            action = plan.step(now, game, available, "on")
            if action in ("trim", "measure"):
                plan.did(action, now)
            if action:
                out.append((now, action))
        return out

    def test_gate_no_trim_while_memory_is_plenty(self):
        got = self.run_gate([(t, self.GAME, 3000) for t in range(0, 400)])
        self.assertEqual([], [t for t, a in got if a == "trim"])
        self.assertIn("measure", [a for t, a in got])

    def test_gate_first_trim_when_memory_turns_low(self):
        events = [(t, self.GAME, 3000) for t in range(0, 60)] + [(t, self.GAME, 900) for t in range(60, 100)]
        self.assertEqual([60], [t for t, a in self.run_gate(events) if a == "trim"])

    def test_gate_stays_low_until_a_sixth(self):
        events = ([(t, self.GAME, 900) for t in range(0, 30)] + [(t, self.GAME, 1200) for t in range(30, 300)]
                  + [(t, self.GAME, 1500) for t in range(300, 700)])
        self.assertEqual([um.FAST_DELAY_S, um.FAST_DELAY_S + um.REPEAT_S, um.FAST_DELAY_S + 2 * um.REPEAT_S],
                         [t for t, a in self.run_gate(events) if a == "trim"])

    def test_gate_unknown_total_never_trims(self):
        got = self.run_gate([(t, self.GAME, 500) for t in range(0, 300)], total_mb=None)
        self.assertEqual([], [t for t, a in got if a == "trim"])

    def test_off_does_nothing(self):
        self.assertEqual([], self.run_plan("off", [(t, self.GAME, 500) for t in range(0, 600, 5)]))

    def test_trim_waits_for_the_delay_then_once(self):
        events = [(t, self.GAME, 1500) for t in range(0, 100)]  # low on a 16 GB phone (under 2000), not short (over 1000)
        self.assertEqual([(um.DELAY_S, "trim")], self.run_plan("on", events, total_mb=16000))

    def test_short_memory_shortens_the_delay(self):
        events = [(t, self.GAME, 600) for t in range(0, 30)]
        self.assertEqual([(um.FAST_DELAY_S, "trim")], self.run_plan("on", events))

    def test_repeat_only_when_memory_stays_low(self):
        low = [(t, self.GAME, 1200) for t in range(0, 400)]
        got = self.run_plan("on", low, total_mb=12000)  # low under 1500
        self.assertEqual([um.DELAY_S + k * um.REPEAT_S for k in range(3)], [t for t, a in got if a == "trim"][:3])
        high = [(t, self.GAME, 3000) for t in range(0, 400)]
        self.assertEqual(["measure", "measure"], [a for t, a in self.run_plan("on", high, total_mb=12000)])  # never low: no trim

    def test_measure_mode_never_trims(self):
        got = self.run_plan("measure", [(t, self.GAME, 600) for t in range(0, 700)])
        self.assertEqual({"measure"}, {a for t, a in got})
        self.assertEqual([5, 305, 605], [t for t, a in got])

    def test_client_focus_resets_and_reports_the_return(self):
        events = [(t, self.GAME, 3000) for t in range(0, 20)] + [(t, None, 3000) for t in range(20, 25)]
        events += [(t, self.GAME, 3000) for t in range(25, 100)]
        got = self.run_plan("measure", events)
        self.assertEqual([(15, "measure"), (20, "return")], got[:2])
        # the second focus period is the next measure, but not before RETURN_EVERY_S after the first
        self.assertEqual("measure", got[2][1])
        self.assertGreaterEqual(got[2][0] - got[0][0], um.RETURN_EVERY_S)

    def test_overlay_toggling_does_not_trim_more_than_every_two_minutes(self):
        events = []
        for start in range(0, 600, 30):  # 20 s in the game, 10 s on the client
            events += [(t, self.GAME, 800) for t in range(start, start + 20)]
            events += [(t, None, 800) for t in range(start + 20, start + 30)]
        trims = [t for t, a in self.run_plan("on", events) if a == "trim"]
        self.assertTrue(len(trims) >= 3)
        self.assertTrue(all(b - a >= um.REPEAT_S for a, b in zip(trims, trims[1:])), trims)

    def test_unknown_focus_never_acts(self):
        self.assertEqual([], self.run_plan("on", [(t, None, 100) for t in range(0, 600)]))

    def test_backoff_doubles_and_resets(self):
        b = um.Backoff()
        self.assertFalse(b.blocked(0))
        b.failed(0)
        self.assertTrue(b.blocked(59))
        self.assertFalse(b.blocked(60))
        b.failed(60)
        self.assertTrue(b.blocked(60 + 119))
        for _ in range(10):
            b.failed(0)
        self.assertEqual(um.BACKOFF_MAX_S, b.step)
        b.ok()
        self.assertFalse(b.blocked(1))
        self.assertEqual(um.BACKOFF_START_S, b.step)


class FakeBrowser(threading.Thread):
    """Chromium's DevTools server: /json/version (browser target), /json (pages), WebSockets that answer or refuse."""

    def __init__(self, browser_knows_memory, page_knows_memory):
        super().__init__(daemon=True)
        self.know = {"/devtools/browser/1": browser_knows_memory, "/devtools/page/1": page_knows_memory}
        self.server = socket.socket()
        self.server.bind(("127.0.0.1", 0))
        self.server.listen(8)
        self.port = self.server.getsockname()[1]
        self.seen = []

    def run(self):
        while True:
            try:
                conn, _ = self.server.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(conn,), daemon=True).start()

    def reply(self, conn, value):
        payload = json.dumps(value).encode()
        header = bytes([0x81, 126]) + struct.pack(">H", len(payload)) if len(payload) > 125 else bytes([0x81, len(payload)])
        conn.sendall(header + payload)

    def serve(self, conn):
        head = b""
        while b"\r\n\r\n" not in head:
            head += conn.recv(4096)
        request = head.decode()
        path = request.split(" ", 2)[1]
        if path in ("/json/version", "/json"):
            browser = {"Browser": "Chrome/126", "webSocketDebuggerUrl": "ws://127.0.0.1:%d/devtools/browser/1" % self.port}
            page = {"title": "SharedJSContext", "type": "page", "webSocketDebuggerUrl": "ws://127.0.0.1:%d/devtools/page/1" % self.port}
            service = {"title": "sw", "type": "service_worker", "webSocketDebuggerUrl": "ws://127.0.0.1:%d/devtools/page/9" % self.port}
            body = json.dumps(browser if path == "/json/version" else [page, service]).encode()
            conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n" % len(body) + body)
            conn.close()
            return
        key = [l.split(":", 1)[1].strip() for l in request.split("\r\n") if l.lower().startswith("sec-websocket-key")][0]
        accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        conn.sendall(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: %s\r\n\r\n" % accept).encode())
        b0, b1 = conn.recv(2)
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", conn.recv(2))[0]
        mask = conn.recv(4)
        data = b""
        while len(data) < n:
            data += conn.recv(n - len(data))
        message = json.loads(bytes(b ^ mask[i % 4] for i, b in enumerate(data)))
        self.seen.append((path, message))
        self.reply(conn, {"method": "Inspector.noise", "params": {}})
        if self.know.get(path):
            self.reply(conn, {"id": message["id"], "result": {}})
        else:
            self.reply(conn, {"id": message["id"], "error": {"code": -32601, "message": "'Memory.simulatePressureNotification' wasn't found"}})
        import time
        time.sleep(0.2)
        conn.close()


class DevToolsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.agent = um.load_agent(BIN)

    def start(self, browser, page):
        fake = FakeBrowser(browser, page)
        fake.start()
        self.addCleanup(fake.server.close)
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        agent_dir = Path(temp.name)
        (agent_dir / "cdp-port").write_text(str(fake.port))
        return fake, agent_dir

    def test_the_browser_target_takes_it_first(self):
        fake, agent_dir = self.start(True, True)
        label, reasons = um.trim(self.agent, agent_dir)
        self.assertEqual(("browser", []), (label, reasons))
        self.assertEqual([("/devtools/browser/1", {"id": 1, "method": "Memory.simulatePressureNotification", "params": {"level": "critical"}})], fake.seen)

    def test_falls_back_to_a_page_target_and_names_the_refusal(self):
        fake, agent_dir = self.start(False, True)
        label, reasons = um.trim(self.agent, agent_dir)
        self.assertEqual("page 'SharedJSContext'", label)
        self.assertEqual(1, len(reasons))
        self.assertIn("browser refused", reasons[0])
        self.assertEqual(["/devtools/browser/1", "/devtools/page/1"], [p for p, m in fake.seen])  # the service worker is never tried

    def test_nobody_takes_it(self):
        fake, agent_dir = self.start(False, False)
        label, reasons = um.trim(self.agent, agent_dir)
        self.assertIsNone(label)
        self.assertEqual(2, len(reasons))

    def test_no_devtools_port_is_a_reason_not_a_crash(self):
        with tempfile.TemporaryDirectory() as temp:
            label, reasons = um.trim(self.agent, Path(temp))
        self.assertIsNone(label)
        self.assertIn("DevTools", reasons[0])


class HelperTest(unittest.TestCase):
    def make(self, mode, trim_result=("browser", []), memory=None):
        self.now = [0.0]
        self.lines, self.calls = [], []
        self.focus = [{"focusedApp": 1113560}]
        self.memory = memory or [{"total_mb": 7300, "available_mb": 900, "swap_total_mb": 3600, "swap_free_mb": 100}]
        self.stack = [
            {"renderer": {"n": 2, "resident_kb": 420 * 1024, "swap_kb": 0}, "gpu process": {"n": 1, "resident_kb": 150 * 1024, "swap_kb": 0}},
            {"renderer": {"n": 2, "resident_kb": 300 * 1024, "swap_kb": 0}, "gpu process": {"n": 1, "resident_kb": 100 * 1024, "swap_kb": 0}},
        ]

        def read_stack():
            return self.stack[0] if not self.calls else self.stack[1]

        def do_trim():
            self.calls.append("trim")
            return trim_result

        def sleep(seconds):
            self.now[0] += seconds
        return um.Helper(mode, Path("/x"), lambda: self.focus[0], lambda: self.memory[0], read_stack, do_trim,
                         clock=lambda: self.now[0], sleep=sleep, out=self.lines.append)

    def run_for(self, helper, seconds):
        for _ in range(seconds):
            helper.tick()
            helper.sleep(1)

    def test_on_trims_once_and_reports_the_difference(self):
        helper = self.make("on")
        self.run_for(helper, 20)
        self.assertEqual(["trim"], self.calls)
        self.assertEqual(1, len(self.lines))
        self.assertIn("taken by the browser target", self.lines[0])
        self.assertIn("Steam stack 570 -> 400 MB in memory (-170)", self.lines[0])

    def test_measure_reads_but_does_not_call_devtools(self):
        helper = self.make("measure")
        self.run_for(helper, 20)
        self.assertEqual([], self.calls)
        self.assertEqual(1, len(self.lines))
        self.assertIn("570 MB in memory", self.lines[0])

    def test_a_refused_trim_backs_off_and_says_why(self):
        helper = self.make("on", trim_result=(None, ["browser refused: nope", "page 'x' refused: nope"]))
        self.run_for(helper, 100)
        self.assertEqual(1, len(self.calls))  # inside the backoff / rate limit
        self.assertIn("was not taken (browser refused: nope; page 'x' refused: nope)", self.lines[0])
        self.run_for(helper, 200)
        self.assertGreaterEqual(len(self.calls), 2)

    def test_an_exception_in_a_tick_is_logged_and_the_loop_goes_on(self):
        helper = self.make("on")
        helper.read_focus = lambda: (_ for _ in ()).throw(RuntimeError("boom"))
        helper.sleep = lambda s: (_ for _ in ()).throw(StopIteration()) if helper.out else None
        with self.assertRaises(StopIteration):
            helper.run()
        self.assertIn("tick failed: RuntimeError: boom", self.lines[0])

    def test_steam_client_focus_does_nothing_but_the_return_line(self):
        helper = self.make("on")
        self.focus[0] = {"focusedApp": 769}
        self.run_for(helper, 60)
        self.assertEqual([], self.calls)
        self.assertEqual([], self.lines)


if __name__ == "__main__":
    unittest.main()
