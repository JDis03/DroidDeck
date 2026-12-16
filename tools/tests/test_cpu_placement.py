"""droiddeck-cpu-placement: which cores games and Steam's own processes get, per chip (WL2)."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest import mock

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-cpu-placement"))
GAME_ENV = runpy.run_path(str(BIN / "droiddeck-game-env"))


def per_mhz(ratio, ghz, fastest_ghz):
    """cpu_capacity of a core `ratio` times as fast per MHz as the fastest one (1024 at fastest_ghz)."""
    return round(1024 * ratio * ghz / fastest_ghz)


# (top clock GHz, capacity or None) per core. Clocks are the players' device.txt "Core ceilings" lines;
# capacities: MT6991 (G925 tablet, 502/880/1024) and MT6989 (S10+, 450/871/1024) were read on the tablets, the others are what the kernel's
# capacity-dmips-mhz rule gives for those cores (in-order 0.30-0.57 of the prime per MHz, A720/A725 class
# 0.72-0.85, A715/X 0.9-0.97).
CHIPS = {
    # POCO X6 Pro (a player): 4x A510 2.2, 3x A715 3.2, 1x A715 3.35; a MediaTek-style and a Qualcomm-style tree
    "D8300": [(2.2, per_mhz(0.32, 2.2, 3.35))] * 4 + [(3.2, per_mhz(0.97, 3.2, 3.35))] * 3 + [(3.35, 1024)],
    "D8300 (0.57 per MHz)": [(2.2, per_mhz(0.57, 2.2, 3.35))] * 4 + [(3.2, per_mhz(0.97, 3.2, 3.35))] * 3 + [(3.35, 1024)],
    # Dimensity 9300: 4x A720 2.0, 3x X4 2.85, 1x X4 3.25
    "D9300": [(2.0, per_mhz(0.8, 2.0, 3.25))] * 4 + [(2.85, per_mhz(0.97, 2.85, 3.25))] * 3 + [(3.25, 1024)],
    # Galaxy Tab S10+ (MT6989, Dimensity 9300+): 4x A720 2.0, 3x X4 2.85, 1x X4 3.4. Read on the tablet 11-08 21:3x
    # (cpuN/cpu_capacity + cpufreq/cpuinfo_max_freq): cpu0-3 450 at 2.0 GHz, cpu4-6 871 at 2.85, cpu7 1024 at 3.4.
    "S10+ D9300+": [(2.0, 450)] * 4 + [(2.85, 871)] * 3 + [(3.4, 1024)],
    # G925 tablet (MT6991, Dimensity 9400+): read on the tablet
    "D9400 Ultra": [(2.4, 502)] * 4 + [(3.3, 880)] * 3 + [(3.73, 1024)],
    # Dimensity 9500 (MT6993): 4x C1-Pro 2.7, 3x C1-Premium 3.5, 1x C1-Ultra 4.21
    "D9500": [(2.7, per_mhz(0.72, 2.7, 4.21))] * 4 + [(3.5, per_mhz(0.9, 3.5, 4.21))] * 3 + [(4.21, 1024)],
    # Snapdragon 8 Gen 2: 3x A510 2.0, 4x A715/A710 2.8, 1x X3 3.2 (qcom tree: 1024 / 1792 / 1894 dmips)
    "8 Gen 2": [(2.0, per_mhz(1024 / 1894, 2.0, 3.2))] * 3 + [(2.8, per_mhz(1792 / 1894, 2.8, 3.2))] * 4 + [(3.2, 1024)],
    # Exynos 1380: 4x A55 2.0, 4x A78 2.4
    "Exynos 1380": [(2.0, per_mhz(0.4, 2.0, 2.4))] * 4 + [(2.4, 1024)] * 4,
    # Dimensity 1080 (MT6877, Galaxy A34): 6x A55 2.0, 2x A78 2.6
    "D1080 2+6": [(2.0, per_mhz(0.4, 2.0, 2.6))] * 6 + [(2.6, 1024)] * 2,
    # Snapdragon 8 Elite: 6x Oryon 3.53, 2x Oryon 4.32 (one core design)
    "8 Elite": [(3.53, per_mhz(1.0, 3.53, 4.32))] * 6 + [(4.32, 1024)] * 2,
    # A kernel without capacities, and one that gives every core 1024
    "D8300 no capacity": [(2.2, None)] * 4 + [(3.2, None)] * 3 + [(3.35, None)],
    "D8300 all 1024": [(2.2, 1024)] * 4 + [(3.2, 1024)] * 3 + [(3.35, 1024)],
    "one kind": [(2.0, 1024)] * 8,
}

# (small cores, game cores, background cores)
EXPECTED = {
    "D8300": ({0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 2, 3}),
    "D8300 (0.57 per MHz)": ({0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 2, 3}),
    "D9300": (set(), set(), {0, 1, 2, 3}),
    "S10+ D9300+": (set(), set(), {0, 1, 2, 3}),
    "D9400 Ultra": (set(), set(), {0, 1, 2, 3}),
    "D9500": (set(), set(), {0, 1, 2, 3}),
    "8 Gen 2": ({0, 1, 2}, {3, 4, 5, 6, 7}, {0, 1, 2}),
    "Exynos 1380": ({0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 2, 3}),
    "D1080 2+6": ({0, 1, 2, 3, 4, 5}, set(), {0, 1, 2, 3, 4, 5}),
    "8 Elite": (set(), set(), {0, 1, 2, 3, 4, 5}),
    "D8300 no capacity": (set(), set(), {0, 1, 2, 3}),
    "D8300 all 1024": (set(), set(), {0, 1, 2, 3}),
    "one kind": (set(), set(), set()),
}


def fake_sysfs(root, cores):
    root = Path(root)
    (root / "online").write_text("0-%d\n" % (len(cores) - 1))
    for n, (ghz, capacity) in enumerate(cores):
        (root / ("cpu%d" % n) / "cpufreq").mkdir(parents=True)
        (root / ("cpu%d" % n) / "cpufreq/cpuinfo_max_freq").write_text("%d\n" % round(ghz * 1e6))
        if capacity is not None:
            (root / ("cpu%d" % n) / "cpu_capacity").write_text("%d\n" % capacity)
    return str(root)


class TopologyTest(unittest.TestCase):
    def test_each_chip_maps_to_its_cores(self):
        for chip, cores in CHIPS.items():
            with tempfile.TemporaryDirectory() as tmp:
                topology = MODULE["Topology"](root=fake_sysfs(tmp, cores))
                self.assertEqual((topology.little(), topology.game(), topology.slow()), EXPECTED[chip], chip)

    def test_a_players_chip_keeps_a_margin_from_the_all_big_ones(self):
        # The small cores' speed per MHz against the fastest core's, for the chips above: in-order cores
        # stay under 0.6, the A720/C1-Pro class stays clearly over it.
        for chip in ("D9300", "S10+ D9300+", "D9400 Ultra", "D9500"):
            freq, cap = CHIPS[chip][0]
            ratio = (cap / freq) / (1024 / CHIPS[chip][-1][0])
            self.assertGreater(ratio, MODULE["SMALL_PER_MHZ"] + 0.1, chip)

    def test_lists_are_printed_the_way_taskset_reads_them(self):
        fmt = MODULE["fmt"]
        self.assertEqual(fmt({0, 1, 2, 3}), "0-3")
        self.assertEqual(fmt({4, 5, 6, 7, 0}), "0,4-7")
        self.assertEqual(fmt(set()), "")

    def test_the_switch(self):
        mode = MODULE["mode"]
        self.assertEqual(mode({}), {"game", "stack"})
        self.assertEqual(mode({"DD_AUTO_CORES": "0"}), set())
        self.assertEqual(mode({"DD_AUTO_CORES": "game"}), {"game"})
        self.assertEqual(mode({"DD_AUTO_CORES": "stack"}), {"stack"})
        self.assertEqual(mode({"DD_AUTO_CORES": "1"}), {"game", "stack"})

    def test_the_session_log_line_names_what_happens(self):
        with tempfile.TemporaryDirectory() as tmp:
            topology = MODULE["Topology"](root=fake_sysfs(tmp, CHIPS["D8300"]))
            line = MODULE["describe"](topology, {"game", "stack"})
            self.assertIn("small cores 0-3", line)
            self.assertIn("games on 4-7", line)
            self.assertIn("off", MODULE["describe"](topology, set()))
        with tempfile.TemporaryDirectory() as tmp:
            topology = MODULE["Topology"](root=fake_sysfs(tmp, CHIPS["D9400 Ultra"]))
            self.assertIn("no small cores", MODULE["describe"](topology, {"game", "stack"}))


class FakeAffinity:
    def __init__(self, masks):
        self.masks = masks
        self.calls = []

    def get(self, tid):
        return set(self.masks[tid])

    def set(self, tid, cores):
        self.calls.append((tid, set(cores)))
        self.masks[tid] = set(cores)


def fake_proc(root, processes):
    """processes: pid -> (argv, [tids])"""
    for pid, (argv, tids) in processes.items():
        folder = Path(root) / str(pid)
        (folder / "task").mkdir(parents=True)
        (folder / "cmdline").write_bytes(b"".join(a.encode() + b"\0" for a in argv))
        for tid in tids:
            (folder / "task" / str(tid)).mkdir()
    return Path(root)


class StackHoldTest(unittest.TestCase):
    PROCESSES = {
        100: (["/root/.local/share/Steam/ubuntu12_64/steamrtarm64/steam", "-gamepadui"], [100, 101]),
        200: (["/s/FEX", "/root/.local/share/Steam/ubuntu12_64/steamwebhelper", "--type=renderer"], [200, 201]),
        300: (["gamescope", "-w", "1280"], [300]),
        400: (["/usr/bin/Xwayland", ":1"], [400]),
        500: (["pipewire"], [500]),
        600: (["C:\\Games\\re7.exe"], [600, 601]),
        700: (["/usr/bin/wineserver"], [700]),
        800: (["/s/reaper", "SteamLaunch", "AppId=418370"], [800]),
    }

    def run_focus(self, focus_values):
        every = set(range(8))
        with tempfile.TemporaryDirectory() as tmp:
            proc = fake_proc(Path(tmp) / "proc", self.PROCESSES)
            masks = {tid: set(every) for _, tids in self.PROCESSES.values() for tid in tids}
            masks[101] = {0, 1, 2, 3, 4, 5}  # a thread with a mask of its own
            affinity = FakeAffinity(masks)
            holder = MODULE["StackHolder"]({0, 1, 2, 3}, proc=proc, affinity=affinity, own=1)
            focus = Path(tmp) / "focus.json"
            ticks = iter(range(1000))
            governor = MODULE["Governor"](focus, holder, clock=lambda: next(ticks) * 100.0)
            states = []
            for n, app in enumerate(focus_values):
                focus.write_text(json.dumps({"focusedApp": app}))
                os.utime(focus, ns=(n + 1, n + 1))
                governor.tick()
                states.append({tid: frozenset(m) for tid, m in affinity.masks.items()})
            return states, affinity

    def test_steam_gamescope_and_xwayland_go_to_the_small_cores_while_a_game_has_focus(self):
        states, _ = self.run_focus([418370])
        held = states[0]
        for tid in (100, 101, 200, 201, 300, 400, 500):
            self.assertEqual(held[tid], {0, 1, 2, 3}, tid)
        for tid in (600, 601, 700, 800):  # the game, wineserver and Steam's launch wrapper are left alone
            self.assertEqual(held[tid], set(range(8)), tid)

    def test_steams_ui_in_front_gives_every_thread_its_own_mask_back(self):
        for back in (769, 0, None):
            states, _ = self.run_focus([418370, back])
            released = states[1]
            self.assertEqual(released[100], set(range(8)))
            self.assertEqual(released[101], {0, 1, 2, 3, 4, 5}, back)
            self.assertEqual(released[300], set(range(8)))

    def test_nothing_is_touched_while_steam_has_focus(self):
        _, affinity = self.run_focus([769, 0])
        self.assertEqual(affinity.calls, [])


class GameCoresTest(unittest.TestCase):
    def apply(self, chip, env, affinity, allowed=None):
        calls = []
        os_mod = GAME_ENV["os"]
        with tempfile.TemporaryDirectory() as tmp:
            root = fake_sysfs(tmp, CHIPS[chip])
            module = dict(MODULE, Topology=lambda: MODULE["Topology"](root=root))
            env = dict({"STEAM_COMPAT_DATA_PATH": "/steam/compatdata/418370"}, **env)
            with mock.patch.object(os_mod, "sched_getaffinity", return_value=set(affinity), create=True), \
                    mock.patch.dict(GAME_ENV["auto_game_cores"].__globals__, {"allowed_cores": lambda: allowed, "online_cores": lambda: set(range(16))}), \
                    mock.patch.object(os_mod, "sched_setaffinity", side_effect=lambda pid, cores: calls.append(set(cores)),
                                      create=True):
                GAME_ENV["auto_game_cores"](env, module)
        return calls

    def test_a_players_game_runs_on_the_big_cores(self):
        self.assertEqual(self.apply("D8300", {}, range(8)), [{4, 5, 6, 7}])
        self.assertEqual(self.apply("8 Gen 2", {}, range(8)), [{3, 4, 5, 6, 7}])

    def test_all_big_chips_are_left_as_they_are(self):
        for chip in ("D9300", "S10+ D9300+", "D9400 Ultra", "D9500", "8 Elite", "D8300 no capacity", "one kind"):
            self.assertEqual(self.apply(chip, {}, range(8)), [], chip)

    def test_too_few_big_cores_keep_every_core(self):
        self.assertEqual(self.apply("D1080 2+6", {}, range(8)), [])

    def test_the_players_and_the_games_picks_win(self):
        for env in ({"DD_AUTO_CORES": "0"}, {"DD_AUTO_CORES": "stack"}, {"DROIDDECK_GAME_CORES": "0-7"},
                    {"DD_GAME_CPUS": "0-7"}, {"WINE_CPU_TOPOLOGY": "8:0,1,2,3,4,5,6,7"}, {"PROTON_CPU_TOPOLOGY": "4:0,1,2,3"},
                    {"STEAM_COMPAT_DATA_PATH": ""}):
            self.assertEqual(self.apply("D8300", env, range(8)), [], env)

    def test_a_game_started_from_a_held_steam_thread_gets_its_cores(self):
        self.assertEqual(self.apply("D8300", {}, {0, 1, 2, 3}), [{4, 5, 6, 7}])
        self.assertEqual(self.apply("D8300", {"DD_AUTO_CORES": "stack"}, {0, 1, 2, 3}), [set(range(8))])
        self.assertEqual(self.apply("D8300", {"WINE_CPU_TOPOLOGY": "4:0,1,2,3"}, {0, 1}), [set(range(8))])

    def test_a_big_core_paused_at_launch_stays_in_the_games_mask(self):
        # D8300: small 0-3, big 4-7; core 7 paused right now (missing from the active mask, still in the task's own mask).
        # Before, the game was pinned to {4, 5, 6} for the whole session.
        self.assertEqual(self.apply("D8300", {}, {0, 1, 2, 3, 4, 5, 6}, allowed=set(range(8))), [{4, 5, 6, 7}])
        # a held Steam thread's mask is the task's own mask too: unchanged
        self.assertEqual(self.apply("D8300", {}, {0, 1, 2, 3}, allowed={0, 1, 2, 3}), [{4, 5, 6, 7}])

    def test_windows_then_sees_the_big_cores_fastest_first(self):
        os_mod = GAME_ENV["os"]
        env = {"STEAM_COMPAT_DATA_PATH": "/steam/compatdata/418370"}
        speeds = {c: cap for c, (_, cap) in enumerate(CHIPS["D8300"])}
        with mock.patch.dict(GAME_ENV["cpu_topology"].__globals__, {"online_cores": lambda: set(range(8)), "allowed_cores": lambda: None}), \
                mock.patch.dict(GAME_ENV["fastest_first"].__globals__, {"core_speeds": lambda cores: speeds}), \
                mock.patch.object(os_mod, "sched_getaffinity", return_value={4, 5, 6, 7}, create=True):
            GAME_ENV["cpu_topology"](env, ())
        self.assertEqual(env["WINE_CPU_TOPOLOGY"], "4:7,4,5,6")


if __name__ == "__main__":
    unittest.main()


class FakePriority:
    """nice per thread; `floor` is the lowest nice the session may set (20 - RLIMIT_NICE)."""

    def __init__(self, nices, floor=-20):
        self.nices = nices
        self.floor_value = floor
        self.calls = []

    def get(self, tid):
        return self.nices[tid]

    def set(self, tid, nice):
        if nice < self.floor_value and nice < self.nices[tid]:
            raise PermissionError(tid)
        self.calls.append((tid, nice))
        self.nices[tid] = nice

    def floor(self):
        return self.floor_value


class WebHelperPriorityTest(unittest.TestCase):
    """PERF-FROM-LOGS 3.2: CPU-bound games ('other' = 61% of hitch time). Chromium raises its own display
    threads (nice -8 when allowed; Android's init gives apps RLIMIT_NICE 40), so Steam's web helper
    outranks the game's threads while a game runs, on every chip, small cores or not. While a game has
    focus its threads go to nice 11 and get their own value back after; nothing else is touched (gamescope
    and Xwayland show the game's frames, PipeWire plays its sound, the Steam client runs Steam Input)."""
    PROCESSES = StackHoldTest.PROCESSES

    def run_focus(self, focus_values, floor=-20, nices=None):
        with tempfile.TemporaryDirectory() as tmp:
            proc = fake_proc(Path(tmp) / "proc", self.PROCESSES)
            base = {tid: 0 for _, tids in self.PROCESSES.values() for tid in tids}
            base.update({200: -8, 201: 0})
            base.update(nices or {})
            priority = FakePriority(base, floor=floor)
            holder = MODULE["WebHelperPriority"](11, proc=proc, priority=priority, own=1)
            focus = Path(tmp) / "focus.json"
            ticks = iter(range(1000))
            governor = MODULE["Governor"](focus, [holder], clock=lambda: next(ticks) * 100.0)
            states = []
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                for n, app in enumerate(focus_values):
                    focus.write_text(json.dumps({"focusedApp": app}))
                    os.utime(focus, ns=(n + 1, n + 1))
                    governor.tick()
                    states.append(dict(priority.nices))
                printed = out.getvalue()
            return states, priority, printed

    def test_the_web_helper_yields_to_the_game_while_it_has_focus(self):
        states, _, printed = self.run_focus([418370])
        self.assertEqual(states[0][200], 11)
        self.assertEqual(states[0][201], 11)
        for tid in (100, 101, 300, 400, 500, 600, 601, 700, 800):
            self.assertEqual(states[0][tid], 0, tid)
        self.assertIn("steamwebhelper", printed)
        self.assertIn("nice 11", printed)

    def test_steams_ui_in_front_gives_each_thread_its_own_priority_back(self):
        for back in (769, 0, None):
            states, _, _ = self.run_focus([418370, back])
            self.assertEqual(states[1][200], -8, back)
            self.assertEqual(states[1][201], 0, back)

    def test_chromiums_own_background_threads_get_their_10_back(self):
        states, priority, _ = self.run_focus([418370, 418370, 769], nices={201: 10})
        self.assertEqual([st[201] for st in states], [11, 11, 10])

    def test_threads_already_lower_are_left_alone(self):
        states, priority, _ = self.run_focus([418370, 769], nices={201: 15})
        self.assertEqual(states[0][201], 15)
        self.assertEqual(states[1][201], 15)
        self.assertNotIn((201, 11), priority.calls)

    def test_a_thread_whose_priority_could_not_come_back_is_not_lowered(self):
        # RLIMIT_NICE lets the session go no lower than nice 0: thread 200 (-8) would stay at 0 after.
        states, priority, printed = self.run_focus([418370, 769], floor=0)
        self.assertEqual(states[0][200], -8)
        self.assertEqual(states[0][201], 11)
        self.assertEqual(states[1][201], 0)
        self.assertNotIn((200, 11), priority.calls)
        self.assertIn("left", printed)

    def test_nothing_is_touched_while_steam_has_focus(self):
        _, priority, _ = self.run_focus([769, 0])
        self.assertEqual(priority.calls, [])

    def test_the_switch(self):
        self.assertEqual(MODULE["webhelper_nice"]({}), 11)
        for value in ("0", "off"):
            self.assertIsNone(MODULE["webhelper_nice"]({"DD_WEBHELPER_NICE": value}))
        self.assertEqual(MODULE["webhelper_nice"]({"DD_WEBHELPER_NICE": "5"}), 5)
        self.assertEqual(MODULE["webhelper_nice"]({"DD_WEBHELPER_NICE": "junk"}), 11)



class WebHelperPriorityThreadsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.proc = fake_proc(Path(self.tmp.name) / "proc", {200: (["/s/FEX", "/x/steamwebhelper"], [200, 201])})
        self.priority = FakePriority({200: -8, 201: 0})
        self.holder = MODULE["WebHelperPriority"](11, proc=self.proc, priority=self.priority, own=1)

    def tearDown(self):
        self.tmp.cleanup()

    def test_a_thread_started_during_the_hold_goes_to_normal_after(self):
        self.holder.hold()
        (self.proc / "200" / "task" / "202").mkdir()
        self.priority.nices[202] = 11  # inherited from its lowered parent
        self.holder.hold()
        self.holder.release()
        self.assertEqual(self.priority.nices, {200: -8, 201: 0, 202: 0})

    def test_a_thread_that_raised_itself_again_is_lowered_at_the_next_scan(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.holder.hold()
            self.priority.nices[201] = -8  # Chromium set the thread's type again
            self.holder.hold()
            self.assertEqual(self.priority.nices[201], 11)
            self.holder.release()
        self.assertEqual(self.priority.nices, {200: -8, 201: 0})


class SteamOverlayTest(unittest.TestCase):
    """Steam's overlay (guide button / Shift+Tab menu, quick-access menu, toasts) and its on-screen keyboard
    are steamwebhelper pages that gamescope draws over the game while focus stays on the game. While any
    of them shows, the web helper has its own priority back (it is Steam's UI in front, only drawn on top);
    once it closes, back to 11 at the next tick, not after the 10-s rescan."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.proc = fake_proc(root / "proc", {200: (["/s/FEX", "/x/steamwebhelper"], [200, 201])})
        self.priority = FakePriority({200: -8, 201: 0})
        holder = MODULE["WebHelperPriority"](11, proc=self.proc, priority=self.priority, own=1)
        self.focus = root / "focus.json"
        self.keyboard = root / "keyboard.json"
        self.now = 0.0
        self.governor = MODULE["Governor"](self.focus, [holder], clock=lambda: self.now)
        self.stamp = 0

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, path, value):
        self.stamp += 1
        path.write_text(json.dumps(value))
        os.utime(path, ns=(self.stamp, self.stamp))

    def tick(self, seconds=0.1):
        self.now += seconds  # well inside RESCAN: only a change may act
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.governor.tick()
        return out.getvalue()

    def test_the_overlay_gives_the_web_helper_its_priority_back_and_closing_it_lowers_it_at_once(self):
        self.write(self.focus, {"focusedApp": 418370, "steamOverlay": False})
        self.tick()
        self.assertEqual(self.priority.nices, {200: 11, 201: 11})
        self.write(self.focus, {"focusedApp": 418370, "steamOverlay": True})
        printed = self.tick()
        self.assertEqual(self.priority.nices, {200: -8, 201: 0})
        self.assertIn("overlay", printed)
        self.tick()
        self.assertEqual(self.priority.nices, {200: -8, 201: 0})  # stays back while it shows
        self.write(self.focus, {"focusedApp": 418370, "steamOverlay": False})
        self.tick()
        self.assertEqual(self.priority.nices, {200: 11, 201: 11})

    def test_the_on_screen_keyboard_gives_it_back_too(self):
        self.write(self.focus, {"focusedApp": 418370})
        self.tick()
        self.assertEqual(self.priority.nices, {200: 11, 201: 11})
        self.write(self.keyboard, {"steamKeyboard": True, "seq": 1})
        self.tick()
        self.assertEqual(self.priority.nices, {200: -8, 201: 0})
        self.write(self.keyboard, {"steamKeyboard": False, "seq": 2})
        self.tick()
        self.assertEqual(self.priority.nices, {200: 11, 201: 11})

    def test_a_game_started_with_the_overlay_up_waits_for_it_to_close(self):
        self.write(self.focus, {"focusedApp": 418370, "steamOverlay": True})
        self.tick()
        self.assertEqual(self.priority.calls, [])
        self.write(self.focus, {"focusedApp": 418370, "steamOverlay": False})
        self.tick()
        self.assertEqual(self.priority.nices, {200: 11, 201: 11})

    def test_a_broken_or_missing_keyboard_file_means_no_keyboard(self):
        self.keyboard.write_text('{"steamKey')
        self.write(self.focus, {"focusedApp": 418370})
        self.tick()
        self.assertEqual(self.priority.nices, {200: 11, 201: 11})

    def test_sleeps_until_the_next_rescan_while_nothing_changes(self):
        self.write(self.focus, {"focusedApp": 769})
        self.tick()
        self.assertEqual(self.governor.timeout(), MODULE["RESCAN"])
        self.write(self.focus, {"focusedApp": 418370})
        self.tick()  # held at self.now
        self.now += 3.0
        self.assertAlmostEqual(self.governor.timeout(), MODULE["RESCAN"] - 3.0)
        self.write(self.focus, {"focusedApp": 418370, "steamOverlay": True})
        self.tick()
        self.assertEqual(self.governor.timeout(), MODULE["RESCAN"])  # nothing held, nothing to rescan


class FakeWatch:
    def __init__(self, wakes):
        self.wakes = list(wakes)
        self.timeouts = []
        self.alive = True

    def wait(self, timeout):
        self.timeouts.append(timeout)
        return self.wakes.pop(0) if self.wakes else False

    def close(self):
        pass


class HoldLoopTest(unittest.TestCase):
    """The hold sleeps in the kernel until the agent writes focus.json/keyboard.json (temp file + rename:
    IN_MOVED_TO) or the 10-s rescan is due: no polling for hours while a game runs."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.focus = self.dir / "focus.json"

    def tearDown(self):
        self.tmp.cleanup()

    def agent_write(self, name, value):
        tmp = self.dir / (name + ".tmp")  # how droiddeck-agent's write_json does it
        tmp.write_text(json.dumps(value))
        os.replace(tmp, self.dir / name)

    def test_a_write_wakes_the_watch_at_once(self):
        watch = MODULE["FolderWatch"](self.dir, ("focus.json", "keyboard.json"))
        try:
            timer = __import__("threading").Timer(0.05, self.agent_write, ("focus.json", {"focusedApp": 1}))
            start = __import__("time").monotonic()
            timer.start()
            self.assertTrue(watch.wait(5.0))
            self.assertLess(__import__("time").monotonic() - start, 1.0)
            timer = __import__("threading").Timer(0.05, self.agent_write, ("keyboard.json", {"steamKeyboard": True}))
            timer.start()
            self.assertTrue(watch.wait(5.0))
        finally:
            watch.close()

    def test_nothing_written_or_other_files_do_not_wake_it(self):
        watch = MODULE["FolderWatch"](self.dir, ("focus.json", "keyboard.json"))
        try:
            self.agent_write("hello.json", {"pid": 1})
            (self.dir / "ime.json").write_text("{}")
            with mock.patch.object(MODULE["select"], "select", wraps=MODULE["select"].select) as sel:
                self.assertFalse(watch.wait(0.2))
            # the unrelated writes were read in one go and the watch went back to sleep, no spinning
            self.assertLessEqual(sel.call_count, 3)
        finally:
            watch.close()

    def test_the_loop_ticks_only_on_writes_and_rescans(self):
        governor = MODULE["Governor"](self.focus, [], clock=lambda: 0.0)
        watch = FakeWatch([False, True, False])
        ticks = []
        governor.tick = lambda: ticks.append(1)
        slept = []
        MODULE["hold_loop"](governor, open_watch=lambda: watch, sleep=slept.append, rounds=3)
        self.assertEqual(len(ticks), 3)
        self.assertEqual(slept, [])
        self.assertEqual(watch.timeouts, [MODULE["RESCAN"]] * 3)

    def test_without_inotify_it_polls_and_says_so_once(self):
        governor = MODULE["Governor"](self.focus, [], clock=lambda: 0.0)
        governor.tick = lambda: None
        slept = []
        with contextlib.redirect_stdout(io.StringIO()) as out:
            MODULE["hold_loop"](governor, open_watch=lambda: OSError(38, "no inotify"), sleep=slept.append, rounds=3)
        self.assertEqual(slept, [MODULE["POLL"]] * 3)
        self.assertEqual(out.getvalue().count("warning: no inotify"), 1)

    def test_a_missing_folder_falls_back_until_it_exists_then_watches(self):
        result = MODULE["FolderWatch"].open(self.dir / "agent", ("focus.json",))
        self.assertIsInstance(result, OSError)
        (self.dir / "agent").mkdir()
        watch = MODULE["FolderWatch"].open(self.dir / "agent", ("focus.json",))
        self.assertIsInstance(watch, MODULE["FolderWatch"])
        watch.close()

    def test_the_folder_going_away_ends_the_watch(self):
        folder = self.dir / "agent"
        folder.mkdir()
        watch = MODULE["FolderWatch"](folder, ("focus.json",))
        try:
            folder.rmdir()
            self.assertFalse(watch.wait(2.0))
            self.assertFalse(watch.alive)
        finally:
            watch.close()


# ---------------------------------------------------------------------------------------------------------
# CPU boost (DD_CPU_BOOST=1, default off): a CPU-limited game's threads onto the fast cores, kept only while
# it measurably helps. Every test runs on a fake /proc, a fake sysfs, a
# fake perf feed (the server's `perf:` lines) and a fake clock. Fake pids/tids are above the kernel's largest
# pid_max (4194304), so not even a bug could reach a real process; and the real affinity calls raise.
# ---------------------------------------------------------------------------------------------------------
FAKE_BASE = 5_000_000
REAL_PID_MAX = 4_194_304


class SafeAffinity:
    """FakeAffinity that refuses anything but the fake tree's tids (never os.getpid(), never a real pid)."""

    def __init__(self, masks, proc):
        self.masks = masks
        self.proc = Path(proc)
        self.calls = []

    def check(self, tid):
        assert tid != os.getpid() and tid > REAL_PID_MAX and tid in self.masks, "not a fake tid: %r" % tid
        assert str(self.proc) != "/proc"

    def get(self, tid):
        self.check(tid)
        return set(self.masks[tid])

    def set(self, tid, cores):
        self.check(tid)
        self.calls.append((tid, set(cores)))
        self.masks[tid] = set(cores)


def stat_line(tid, comm, cpu):
    """/proc/<pid>/task/<tid>/stat with `processor` (field 39) = cpu."""
    fields = ["S"] + ["0"] * 35 + [str(cpu)] + ["0"] * 13  # fields 3..52
    return "%d (%s) %s\n" % (tid, comm, " ".join(fields))


def perf_line(t, pid, comm, fps, gpu, verdict="NONE", thermal=0, cap=100, even=False):
    p50 = 1000.0 / fps
    p90 = p50 * (1.05 if even else 1.4)
    return ("%02d:%02d:%06.3f vkbridge-server I perf: pid=%d comm=%s s=10.0 verdict=%s n=%d fps=%.1f ft_p50=%.1f ft_p90=%.1f "
            "worst_ms=60 over=0 repeats=0 gpu_busy=%s gpu_mhz=900 gpu_mhz_max=1170 present_ms=4.00 driver_ms=3.00 queue_ms=0.10 "
            "ipc_ms=0.50 local_ms=0.00 app_wait_ms=5.00 top_cpu=67 game_cpu=265 compile_ms=0 upload_ms=0 hitches=none thermal=%s "
            "cap=%s mem_avail_mb=3000 swap_used_mb=900\n"
            % (t // 3600, t // 60 % 60, t % 60, pid, comm, verdict, round(fps * 10), fps, p50, p90, gpu, thermal, cap))


class FakeGame:
    """A game in a fake /proc that runs `fps` = (unboosted, boosted) depending on where its main thread is, with a
    perf line every 10 s, Steam's stack and wineserver next to it, and the agent's focus.json."""
    APP = 814380

    def __init__(self, tmp, chip="S10+ D9300+", fps=(20.0, 30.0), gpu=None, inherited=None, workers=10,
                 main_run=(0.67, 0.78), worker_run=(0.12, 0.10), worker_wait=(0.01, 0.01), env=None, focus_pid=None,
                 scaling=None, verdict=None, even=False, refresh=120):
        self.root = Path(tmp)
        cores = CHIPS[chip]
        (self.root / "sys").mkdir()
        self.sysfs = fake_sysfs(self.root / "sys", cores)
        for n, (ghz, _) in enumerate(cores):
            khz = round((scaling or {}).get(n, ghz) * 1e6)
            (self.root / "sys" / ("cpu%d" % n) / "cpufreq/scaling_max_freq").write_text("%d\n" % khz)
        self.ncores = len(cores)
        self.proc = self.root / "proc"
        self.pid = FAKE_BASE + 4242
        self.main = self.pid + 1  # Sekiro's busiest thread is not the process's first one
        self.workers = [self.pid + 2 + k for k in range(workers)]
        self.stack = {FAKE_BASE + 100: ["/root/.local/share/Steam/ubuntu12_64/steamrtarm64/steam"],
                      FAKE_BASE + 300: ["gamescope", "-w", "1280"],
                      FAKE_BASE + 700: ["/usr/bin/wineserver"]}
        every = set(range(self.ncores))
        inherited = set(inherited if inherited is not None else every)
        self.masks = {}
        for pid, argv in self.stack.items():
            self.make_process(pid, argv, [pid], ppid=FAKE_BASE + 1)
            self.masks[pid] = set(every)
        self.make_process(self.pid, ["Z:\\sekiro.exe"], [], ppid=FAKE_BASE + 1,
                          environ={"SteamAppId": str(self.APP), "WINE_CPU_TOPOLOGY": "8:7,4,5,6,0,1,2,3"})
        self.comms = {self.pid: "sekiro.exe", self.main: "sekiro.exe"}
        self.comms.update({w: "FD4JobWorker" for w in self.workers})
        self.counters = {}
        self.cpu_override = {}  # tid -> the `processor` its stat shows (a kernel or vendor that ignored the mask)
        for tid in [self.pid, self.main] + self.workers:
            self.add_thread(tid, self.comms[tid], inherited)
        self.affinity = SafeAffinity(self.masks, self.proc)
        self.fps, self.gpu = fps, gpu or (lambda boosted, n: 40)
        self.main_run, self.worker_run, self.worker_wait = main_run, worker_run, worker_wait
        self.verdict = verdict or (lambda boosted, n: ("NONE", 0, 100))
        self.even = even
        self.feed = self.root / "vkbridge-server.log"
        self.feed.write_text("")
        self.focus = self.root / "agent" / "focus.json"
        self.focus.parent.mkdir()
        self.stamp = 0
        self.write_focus(self.APP, self.pid if focus_pid is None else focus_pid)
        self.now = 0.0
        self.window = []
        self.windows = 0
        self.env = dict({"DD_CPU_BOOST": "1", "DD_REFRESH": str(refresh)}, **(env or {}))
        self.out = io.StringIO()
        self.extra_run = {}

    def make_process(self, pid, argv, tids, ppid, environ=None):
        folder = self.proc / str(pid)
        (folder / "task").mkdir(parents=True)
        (folder / "cmdline").write_bytes(b"".join(a.encode() + b"\0" for a in argv))
        (folder / "status").write_text("Name:\t%s\nPid:\t%d\nPPid:\t%d\n" % (argv[0].rsplit("/", 1)[-1][:15], pid, ppid))
        (folder / "environ").write_bytes(b"".join(("%s=%s" % kv).encode() + b"\0" for kv in (environ or {}).items()))
        for tid in [pid] + list(tids):
            (folder / "task" / str(tid)).mkdir(exist_ok=True)
            (folder / "task" / str(tid) / "schedstat").write_text("0 0 0\n")
            (folder / "task" / str(tid) / "comm").write_text(argv[0].rsplit("/", 1)[-1][:15] + "\n")
            (folder / "task" / str(tid) / "stat").write_text(stat_line(tid, "x", 0))

    def add_thread(self, tid, comm, mask):
        folder = self.proc / str(self.pid) / "task" / str(tid)
        folder.mkdir(exist_ok=True)
        (folder / "comm").write_text(comm + "\n")
        self.comms[tid] = comm
        self.masks[tid] = set(mask)
        self.counters[tid] = [0, 0]
        self.write_thread(tid)

    def write_thread(self, tid):
        folder = self.proc / str(self.pid) / "task" / str(tid)
        run, wait = self.counters[tid]
        (folder / "schedstat").write_text("%d %d 100\n" % (run, wait))
        (folder / "stat").write_text(stat_line(tid, self.comms[tid], self.cpu_override.get(tid, max(self.masks[tid]))))

    def write_focus(self, app, pid, overlay=False):
        self.stamp += 1
        windows = [{"window": 77, "appId": app, "pid": pid}] if pid else []
        self.focus.write_text(json.dumps({"focusedApp": app, "focusedWindow": 77, "focusableWindows": windows,
                                          "steamOverlay": overlay}))
        os.utime(self.focus, ns=(self.stamp * 10**9, self.stamp * 10**9))

    def boosted(self):
        return self.masks.get(self.main) == {self.ncores - 1}

    def second(self):
        """One second of the game: counters, then a perf line every 10 s."""
        self.now += 1.0
        b = self.boosted()
        if not (self.proc / str(self.pid)).exists():
            return
        for tid in list(self.counters):
            if tid == self.main:
                run, wait = self.main_run[b], 0.05
            elif tid == self.pid:
                run, wait = 0.01, 0.0
            else:
                run, wait = self.worker_run[b], self.worker_wait[b]
            run = self.extra_run.get(tid, run)
            self.counters[tid][0] += int(run * 1e9)
            self.counters[tid][1] += int(wait * 1e9)
            self.write_thread(tid)
        fps = self.fps(b, self.windows) if callable(self.fps) else self.fps[b]
        self.window.append((fps, b))
        if len(self.window) == 10:
            mean = sum(f for f, _ in self.window) / 10
            boosted = sum(1 for _, x in self.window if x) >= 5
            verdict, thermal, cap = self.verdict(boosted, self.windows)
            with open(self.feed, "a") as f:
                f.write(perf_line(int(self.now), self.pid, "sekiro.exe", mean, self.gpu(boosted, self.windows), verdict,
                                  thermal, cap, even=self.even))
            self.window = []
            self.windows += 1

    def booster(self):
        topology = MODULE["Topology"](root=self.sysfs)
        with contextlib.redirect_stdout(self.out):
            return MODULE["make_booster"](self.env, topology, proc=self.proc, affinity=self.affinity, clock=lambda: self.now,
                                          sysfs=self.sysfs, feed_path=self.feed, own=FAKE_BASE + 1)

    def governor(self, booster):
        return MODULE["Governor"](self.focus, [], clock=lambda: self.now, booster=booster)

    def run(self, seconds, governor):
        with contextlib.redirect_stdout(self.out):
            for _ in range(seconds):
                self.second()
                governor.tick()

    def log(self):
        return self.out.getvalue()


class RealProcessGuard:
    """Real sched_setaffinity/getaffinity raise for the whole test: only SafeAffinity may be called."""

    def setUp(self):
        os_mod = MODULE["os"]
        self.patches = [mock.patch.object(os_mod, "sched_setaffinity", side_effect=AssertionError("real setaffinity")),
                        mock.patch.object(os_mod, "sched_getaffinity", side_effect=AssertionError("real getaffinity"))]
        for p in self.patches:
            p.start()
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        for p in self.patches:
            p.stop()
        self.tmp.cleanup()

    def game(self, **kw):
        g = FakeGame(self.tmp.name, **kw)
        b = g.booster()
        self.assertIsNotNone(b, g.log())
        return g, b, g.governor(b)

    def assertNoRealTouch(self, game):
        for tid, _ in game.affinity.calls:
            self.assertGreater(tid, REAL_PID_MAX)
            self.assertNotEqual(tid, os.getpid())
            self.assertTrue((game.proc / str(tid)).exists() or any((game.proc / str(game.pid) / "task" / str(tid)).exists()
                                                                   for _ in [0]) or tid in game.masks)


class BoostLayoutTest(unittest.TestCase):
    def layout(self, chip):
        with tempfile.TemporaryDirectory() as tmp:
            return MODULE["boost_layout"](MODULE["Topology"](root=fake_sysfs(tmp, CHIPS[chip])))

    def test_s10_plus_real_capacities_put_the_main_thread_on_7_and_helpers_on_4_to_6(self):
        main, helpers = self.layout("S10+ D9300+")
        self.assertEqual((main, helpers), (7, {4, 5, 6}))

    def test_other_layouts_with_four_fast_cores_engage(self):
        self.assertEqual(self.layout("D9400 Ultra"), (7, {4, 5, 6}))
        self.assertEqual(self.layout("D9300"), (7, {4, 5, 6}))
        self.assertEqual(self.layout("D9500"), (7, {4, 5, 6}))
        self.assertEqual(self.layout("8 Gen 2"), (7, {3, 4, 5, 6}))
        self.assertEqual(self.layout("Exynos 1380"), (7, {4, 5, 6}))

    def test_two_plus_six_no_capacity_one_kind_and_8_elite_are_no_ops(self):
        for chip in ("D1080 2+6", "D8300 no capacity", "D8300 all 1024", "one kind", "8 Elite"):
            main, why = self.layout(chip)
            self.assertIsNone(main, chip)
            self.assertIsInstance(why, str)


class BoostSwitchTest(RealProcessGuard, unittest.TestCase):
    def test_off_unless_bl_cpu_boost_is_1_and_then_nothing_is_touched(self):
        g = FakeGame(self.tmp.name)
        g.env = {"DD_REFRESH": "120"}
        self.assertIsNone(g.booster())
        self.assertEqual(g.log(), "")  # nothing runs, nothing is said
        gov = g.governor(None)
        g.run(120, gov)
        self.assertEqual(g.affinity.calls, [])
        self.assertIsNone(gov.booster)

    def test_off_values(self):
        topology = MODULE["Topology"](root=fake_sysfs(self.tmp.name, CHIPS["S10+ D9300+"]))
        for env in ({}, {"DD_CPU_BOOST": "0"}, {"DD_CPU_BOOST": "off"}, {"DD_CPU_BOOST": "junk"}):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertIsNone(MODULE["make_booster"](env, topology, proc=Path(self.tmp.name), affinity=object(),
                                                         feed_path=Path(self.tmp.name) / "x"), env)
            self.assertEqual(out.getvalue(), "")

    def test_the_players_core_picks_turn_it_off(self):
        topology = MODULE["Topology"](root=fake_sysfs(self.tmp.name, CHIPS["S10+ D9300+"]))
        for extra in ({"DD_AUTO_CORES": "0"}, {"DD_AUTO_CORES": "off"}, {"DD_CLIENT_CPUS": "4-7"}, {"DROIDDECK_GAME_CORES": "4-7"},
                      {"DD_GAME_CPUS": "0-7"}, {"WINE_CPU_TOPOLOGY": "4:4,5,6,7"}):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                b = MODULE["make_booster"](dict({"DD_CPU_BOOST": "1"}, **extra), topology, proc=Path(self.tmp.name),
                                           affinity=object(), feed_path=Path(self.tmp.name) / "x")
            self.assertIsNone(b, extra)
            self.assertIn("off", out.getvalue())

    def test_a_layout_it_cannot_use_says_so_and_stays_off(self):
        topology = MODULE["Topology"](root=fake_sysfs(self.tmp.name, CHIPS["D1080 2+6"]))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertIsNone(MODULE["make_booster"]({"DD_CPU_BOOST": "1"}, topology, proc=Path(self.tmp.name), affinity=object(),
                                                     feed_path=Path(self.tmp.name) / "x"))
        self.assertIn("off", out.getvalue())

    def test_the_feed_defaults_to_the_servers_log_in_the_session_folder(self):
        self.assertEqual(MODULE["boost_feed_path"]({"DD_DEBUG_DIR": "/data/x/logs/s1"}), Path("/data/x/logs/s1/vkbridge-server.log"))
        self.assertEqual(MODULE["boost_feed_path"]({"DD_DEBUG_DIR": "/a", "DD_CPU_BOOST_FEED": "/b/f.log"}), Path("/b/f.log"))
        self.assertIsNone(MODULE["boost_feed_path"]({}))


class PerfFeedTest(unittest.TestCase):
    def test_reads_new_perf_lines_only_and_keeps_partial_lines(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "vkbridge-server.log"
            path.write_text("old line\n" + perf_line(1, 9, "old.exe", 10.0, 50))
            feed = MODULE["PerfFeed"](path)
            self.assertEqual(feed.poll(), [])  # what was there before the daemon looked is history
            line = perf_line(20, FAKE_BASE + 1, "a.exe", 29.5, "?", verdict="GPU", thermal="?", cap="?")
            with open(path, "a") as f:
                f.write("x perf: GPU busy from nothing readable\n" + line[:40])
            self.assertEqual(feed.poll(), [])
            with open(path, "a") as f:
                f.write(line[40:] + "perf-threads: pid=1 comm=a s=10.0 cpu=1 top=- others=-\n")
            (w,) = feed.poll()
            self.assertEqual((w["pid"], w["comm"], w["fps"], w["verdict"], w["gpu_busy"], w["thermal"], w["cap"]),
                             (FAKE_BASE + 1, "a.exe", 29.5, "GPU", None, None, None))

    def test_a_new_log_starts_from_its_top(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "vkbridge-server.log"
            feed = MODULE["PerfFeed"](path)
            self.assertEqual(feed.poll(), [])
            path.write_text(perf_line(10, 7, "b.exe", 20.0, 40))
            self.assertEqual([w["pid"] for w in feed.poll()], [7])
            path.write_text(perf_line(10, 8, "c", 20.0, 40))  # shorter: a new file
            self.assertEqual([w["pid"] for w in feed.poll()], [8])


class BoostTrialTest(RealProcessGuard, unittest.TestCase):
    def test_sekiro_pattern_trial_then_keep(self):
        g, b, gov = self.game(fps=(20.0, 30.0), gpu=lambda boosted, n: [10, 46, 30, 15][n % 4])
        g.run(19, gov)
        self.assertFalse(g.boosted())
        g.run(1, gov)  # two even windows: trial
        self.assertTrue(g.boosted(), g.log())
        self.assertIn("trial", g.log())
        g.run(30, gov)  # settle + 2 measured windows
        log = g.log()
        self.assertIn("keep", log)
        self.assertEqual(b.state, "on")
        self.assertEqual(g.masks[g.main], {7})
        for w in g.workers + [g.pid]:
            self.assertEqual(g.masks[w], {4, 5, 6}, w)
        # Steam client, gamescope and wineserver are NOT moved while boosted (S10+ Sekiro 11-08, same session: hand pin
        # 31.1 fps, the same pin + wineserver on cpus 0-3 21.6 fps, stock 20.4; the daemon moving them gave +3%)
        for pid in g.stack:
            self.assertEqual(g.masks[pid], set(range(8)), pid)
        self.assertNotIn("Steam/wineserver on", log)
        keep = [l for l in log.splitlines() if "keep" in l][0]
        for part in ("pre 20.0", "boost 30.0", "gpu_busy", "NONE", "main %d" % g.main, "sekiro.exe", "helpers on 4-6",
                     "fast 4-7", "capacity", "scaling_max", "read-back", "helper rq"):
            self.assertIn(part, keep)
        self.assertNoRealTouch(g)

    def test_bright_memory_pattern_high_gpu_busy_while_boosted_stays_on(self):
        unboosted = [77, 84, 52, 92, 96, 80]
        g, b, gov = self.game(fps=(21.7, 29.0), gpu=lambda boosted, n: [91, 95, 98, 93][n % 4] if boosted else unboosted[n % 6])
        g.run(50, gov)
        self.assertEqual(b.state, "on", g.log())
        g.run(200, gov)  # 20 windows at gpu_busy 91-98: no release
        self.assertEqual(b.state, "on", g.log())
        self.assertTrue(g.boosted())
        self.assertNotIn("off:", g.log())

    def test_stray_pattern_rolls_back_and_backs_off_then_the_prefilter_skips_it(self):
        g, b, gov = self.game(fps=(12.4, 11.9), gpu=lambda boosted, n: [93, 97, 95, 96][n % 4])
        g.run(50, gov)
        log = g.log()
        self.assertIn("rollback", log)
        self.assertIn("backoff 600 s", log)
        self.assertFalse(g.boosted())
        self.assertEqual(b.state, "idle")
        rollback_at = g.now
        self.assertLessEqual(rollback_at, 50)  # trial at 20 s, rolled back 30 s later: 3 windows boosted, one of them -4%
        g.run(900, gov)
        self.assertEqual(g.log().count(" trial:"), 1, g.log())  # backoff, then the GPU pre-filter (median >= 92, min >= 88)
        self.assertFalse(g.boosted())
        for tid in [g.pid, g.main] + g.workers + list(g.stack):
            self.assertEqual(g.masks[tid], set(range(8)), tid)

    def test_with_no_gpu_reading_the_backoff_doubles(self):
        g, b, gov = self.game(fps=(12.4, 11.9), gpu=lambda boosted, n: "?")
        g.run(50 + 600 + 60, gov)
        self.assertEqual(g.log().count(" trial:"), 2, g.log())
        self.assertIn("backoff 1200 s", g.log())

    def test_uneven_pre_windows_do_not_start_a_trial(self):
        g, b, gov = self.game(fps=lambda boosted, n: [20.0, 25.0][n % 2])
        g.run(60, gov)
        self.assertNotIn(" trial:", g.log())
        self.assertEqual(g.affinity.calls, [])

    def test_a_game_holding_the_panels_pace_is_left_alone(self):
        g, b, gov = self.game(fps=(30.0, 30.0), even=True, refresh=60)
        g.run(60, gov)
        self.assertEqual(g.affinity.calls, [])

    def test_a_capped_top_core_is_refused(self):
        g, b, gov = self.game(scaling={7: 2.2})
        g.run(60, gov)
        self.assertEqual(g.affinity.calls, [])
        self.assertIn("capped", g.log())


class BoostReleaseTest(RealProcessGuard, unittest.TestCase):
    def on(self, **kw):
        g, b, gov = self.game(**kw)
        g.run(50, gov)
        self.assertEqual(b.state, "on", g.log())
        return g, b, gov

    def assertRestored(self, g):
        for tid in [g.pid, g.main] + g.workers + list(g.stack):
            self.assertEqual(g.masks[tid], set(range(8)), tid)

    def test_focus_loss_restores_every_mask(self):
        g, b, gov = self.on()
        g.write_focus(769, None)
        g.run(1, gov)
        self.assertRestored(g)
        self.assertIn("off:", g.log())
        self.assertIn("focus", g.log().splitlines()[-1])

    def test_the_overlay_restores_too(self):
        g, b, gov = self.on()
        g.write_focus(g.APP, g.pid, overlay=True)
        g.run(1, gov)
        self.assertRestored(g)

    def test_the_game_exiting_restores_the_stack(self):
        g, b, gov = self.on()
        import shutil
        shutil.rmtree(g.proc / str(g.pid))
        g.run(2, gov)
        for pid in g.stack:  # never moved while boosted (BOOST_MOVE_STACK off): still every core
            self.assertEqual(g.masks[pid], set(range(8)), pid)
        self.assertIn("exited", g.log())
        self.assertEqual(b.state, "idle")

    def test_sigterm_restores(self):
        g, b, gov = self.on()
        with contextlib.redirect_stdout(g.out), self.assertRaises(SystemExit):
            gov.stop()
        self.assertRestored(g)

    def test_thermal_releases_with_a_backoff(self):
        g, b, gov = self.on(verdict=lambda boosted, n: ("THERMAL", 3, 100) if n >= 6 else ("NONE", 0, 100))
        g.run(20, gov)
        self.assertRestored(g)
        self.assertIn("thermal", g.log().lower().splitlines()[-1])
        self.assertIn("backoff 600 s", g.log())
        g.run(300, gov)
        self.assertEqual(g.log().count(" trial:"), 1)

    def test_a_capped_cluster_that_still_gains_keeps_it(self):
        # S10+ Sekiro 11-08 (cpb1 B3/B4): boosted, a cluster's cap fell 100 -> 67% in ~80 s while fps held 29.3-29.6
        # (pre 19.9); releasing on cap < 70 threw that away. The governor handles heat; fps decides.
        g, b, gov = self.on(verdict=lambda boosted, n: ("NONE", 0, 67) if n >= 6 and boosted else ("NONE", 0, 100))
        g.run(60, gov)
        self.assertEqual(b.state, "on", g.log())

    def test_a_capped_cluster_that_lost_the_gain_releases(self):
        g, b, gov = self.on(fps=lambda boosted, n: (21.0 if n >= 6 else 30.0) if boosted else 20.0,
                            verdict=lambda boosted, n: ("NONE", 0, 60) if n >= 6 and boosted else ("NONE", 0, 100))
        g.run(40, gov)
        self.assertRestored(g)
        self.assertIn("cap 60", g.log())

    def test_busy_helpers_waiting_for_a_core_release(self):
        g, b, gov = self.on(worker_wait=(0.01, 0.01))
        g.worker_wait = (0.01, 0.30)  # helpers now wait for a core 30/40 of their time
        g.run(30, gov)
        self.assertRestored(g)
        self.assertIn("rq", g.log().splitlines()[-1])
        self.assertIn("backoff", g.log().splitlines()[-1])

    def test_helpers_that_already_waited_before_the_boost_do_not_release_it(self):
        # S10+ Sekiro 11-08 (cpb1, cpu-boost3.log): helper rq 54% unboosted, 61% boosted, fps 19.9 -> 30.1 kept; a fixed
        # 25% limit turned it off 20 s after keep. The limit is the pre-boost rq + 15 points (at least 25%).
        g, b, gov = self.on(worker_wait=(0.14, 0.16))  # (unboosted, boosted) with worker_run (0.12, 0.10): 54% -> 62%
        self.assertEqual(b.state, "on", g.log())
        g.run(30, gov)
        self.assertEqual(b.state, "on", g.log())

    def test_a_lasting_fps_drop_with_an_unboosted_confirm_turns_it_off(self):
        g, b, gov = self.on()
        g.fps = (20.0, 19.0)  # the scene changed: boosted is now worse than unboosted
        g.run(120, gov)
        self.assertRestored(g)
        self.assertEqual(b.state, "idle")
        self.assertIn("probe", g.log())

    def test_a_periodic_probe_keeps_a_boost_that_still_helps(self):
        g, b, gov = self.on()
        g.run(330, gov)
        self.assertIn("probe", g.log())
        self.assertEqual(b.state, "on", g.log())
        self.assertTrue(g.boosted())

    def test_no_frames_for_a_while_restores(self):
        g, b, gov = self.on()
        g.fps = None
        g.second = lambda: setattr(g, "now", g.now + 1.0)  # the game stops presenting
        g.run(40, gov)
        self.assertRestored(g)


class BoostThreadsTest(RealProcessGuard, unittest.TestCase):
    def on(self, **kw):
        g, b, gov = self.game(**kw)
        g.run(50, gov)
        self.assertEqual(b.state, "on", g.log())
        return g, b, gov

    def test_a_thread_started_during_the_boost_gets_the_helper_mask_and_its_process_mask_back(self):
        g, b, gov = self.on()
        new = g.pid + 500
        g.add_thread(new, "streamer", {7})  # started by the main thread: inherited its mask
        g.run(1, gov)
        self.assertEqual(g.masks[new], {4, 5, 6})
        g.write_focus(769, None)
        g.run(1, gov)
        self.assertEqual(g.masks[new], set(range(8)))

    def test_a_steam_process_started_during_the_boost_stays_where_it_is(self):
        g, b, gov = self.on()
        late = FAKE_BASE + 800
        g.make_process(late, ["/x/steamwebhelper", "--type=renderer"], [], ppid=FAKE_BASE + 100)
        g.masks[late] = set(range(8))
        g.run(11, gov)
        self.assertEqual(g.masks[late], set(range(8)))  # BOOST_MOVE_STACK off (S10+ Sekiro 11-08: wineserver on 0-3 cost the gain)
        g.write_focus(769, None)
        g.run(1, gov)
        self.assertEqual(g.masks[late], set(range(8)))

    def test_wine_resetting_a_mask_is_caught_and_set_again(self):
        g, b, gov = self.on()
        g.masks[g.workers[0]] = set(range(8))
        g.run(1, gov)
        self.assertEqual(g.masks[g.workers[0]], {4, 5, 6})
        self.assertIn("reset", g.log())

    def test_the_processor_read_back_says_nothing_when_placement_held_even_after_a_probe(self):
        g, b, gov = self.on()
        g.run(330, gov)  # through the 5-min probe and its re-apply
        self.assertIn("probe", g.log())
        self.assertNotIn("boost check", g.log())

    def test_the_processor_read_back_names_threads_that_ran_outside_their_mask(self):
        g, b, gov = self.game()
        g.cpu_override[g.workers[0]] = 0  # the vendor's scheduler kept it on cpu0
        g.run(22, gov)
        self.assertIn("boost check", g.log())
        self.assertIn("1 of 12 threads", g.log())

    def test_the_main_thread_moves_only_after_a_clear_lead(self):
        g, b, gov = self.on()
        challenger = g.workers[3]
        g.main_run = (0.67, 0.5)  # the main thread's role moved: it drops to 50% ...
        g.extra_run[challenger] = 0.95  # ... and a worker runs 95% (> 1.3x once the 10-s shares cross)
        g.run(2, gov)
        self.assertEqual(g.masks[g.main], {7})
        g.run(12, gov)
        self.assertEqual(g.masks[challenger], {7})
        self.assertEqual(g.masks[g.main], {4, 5, 6})

    def test_the_games_own_mask_is_never_widened(self):
        g, b, gov = self.game(inherited={4, 5, 6, 7})
        own = g.workers[0]
        g.masks[own] = {4}
        g.run(50, gov)
        self.assertEqual(b.state, "on", g.log())
        self.assertEqual(g.masks[g.main], {7})
        self.assertEqual(g.masks[own], {4})  # {4} & helpers
        for tid, cores in g.affinity.calls:
            if tid not in g.stack:
                self.assertLessEqual(cores, {4, 5, 6, 7})
        g.write_focus(769, None)
        g.run(1, gov)
        self.assertEqual(g.masks[g.main], {4, 5, 6, 7})
        self.assertEqual(g.masks[own], {4})

    def test_a_game_kept_off_the_top_core_is_left_alone(self):
        g, b, gov = self.game(inherited={0, 1, 2, 3, 4, 5})
        g.run(60, gov)
        self.assertEqual(g.affinity.calls, [])

    def test_a_presenting_pid_that_is_not_the_focused_app_is_never_touched(self):
        g, b, gov = self.game(focus_pid=FAKE_BASE + 99999)
        (g.proc / str(g.pid) / "environ").write_bytes(b"SteamAppId=1\0")
        g.run(120, gov)
        self.assertEqual(g.affinity.calls, [])

    def test_the_focused_windows_child_process_counts_as_the_game(self):
        launcher = FAKE_BASE + 4000
        g, b, gov = self.game(focus_pid=launcher)
        g.make_process(launcher, ["launcher.exe"], [], ppid=FAKE_BASE + 1)
        g.masks[launcher] = set(range(8))
        (g.proc / str(g.pid) / "status").write_text("Name:\tsekiro.exe\nPid:\t%d\nPPid:\t%d\n" % (g.pid, launcher))
        (g.proc / str(g.pid) / "environ").write_bytes(b"")
        g.run(50, gov)
        self.assertEqual(b.state, "on", g.log())
        self.assertEqual(g.masks[launcher], set(range(8)))  # only the presenting pid's threads move

    def test_a_game_picking_its_own_cores_is_left_alone(self):
        g, b, gov = self.game()
        (g.proc / str(g.pid) / "environ").write_bytes(b"SteamAppId=814380\0DROIDDECK_GAME_CORES=4-7\0")
        g.run(60, gov)
        self.assertEqual(g.affinity.calls, [])
        g2_tmp = tempfile.TemporaryDirectory()
        try:
            g2 = FakeGame(g2_tmp.name)
            (g2.proc / str(g2.pid) / "environ").write_bytes(b"SteamAppId=814380\0WINE_CPU_TOPOLOGY=4:7,4,5,6\0")
            b2 = g2.booster()
            g2.run(60, g2.governor(b2))
            self.assertEqual(g2.affinity.calls, [])
        finally:
            g2_tmp.cleanup()

    def test_nothing_but_the_fake_trees_threads_is_ever_set(self):
        g, b, gov = self.on()
        g.run(400, gov)
        allowed = set(g.masks)
        self.assertTrue(g.affinity.calls)
        for tid, _ in g.affinity.calls:
            self.assertIn(tid, allowed)
            self.assertGreater(tid, REAL_PID_MAX)
        self.assertEqual(b.proc, g.proc)
        self.assertNotEqual(str(b.proc), "/proc")
        self.assertNotEqual(b.own, os.getpid())

    def test_the_tick_is_one_second_only_while_a_game_has_focus(self):
        g, b, gov = self.game()
        g.run(1, gov)
        self.assertEqual(gov.timeout(), MODULE["BOOST_TICK"])
        g.write_focus(769, None)
        g.run(1, gov)
        self.assertEqual(gov.timeout(), MODULE["RESCAN"])
