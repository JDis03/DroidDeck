"""The fake Deck pad's report thread must not send a report every millisecond while nothing changes.

Idle: after the input has been still for a moment the thread sends only a heartbeat (default 250 Hz), not one report
per low-latency interval (1 kHz).  Press: a change the app writes (snapshot + wake word) must reach Steam at once, long
before the next heartbeat.  The cadence while input is changing is covered by the host scheduling test
(test_fakeinput_pacing_sim.py).
"""
import ctypes
import random
import mmap
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

SOURCE = Path(__file__).resolve().parents[2] / "app/src/main/cpp/fakeinput_steam.cpp"
RING_MAGIC = 0x46494252
HEADER = 64
EVENT = 24
CAPACITY = 4096
RING_SIZE = HEADER + CAPACITY * EVENT
DECK_IMU = 64
TRITON_BLOCK = 256
WAKE_OFFSET = RING_SIZE + 60
LATENCY_OFFSET = RING_SIZE + 48
PAD_TYPE_OFFSET = RING_SIZE + 44

PROBE = r"""
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static long long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

int main(int argc, char **argv) {
    int fd = open("/dev/hidraw16", O_RDONLY | O_NONBLOCK);
    if (fd < 0) return 1;
    long long end = now_us() + atoll(argv[1]) * 1000;
    unsigned char report[64];
    unsigned prev = 0xffffffffu;
    int announced = 0;
    while (now_us() < end) {
        struct pollfd ready = {fd, POLLIN, 0};
        if (poll(&ready, 1, 20) != 1) continue;
        ssize_t n;
        while ((n = read(fd, report, sizeof(report))) > 0) {
            unsigned low = report[8] | report[9] << 8 | report[10] << 16 | (unsigned)report[11] << 24;
            if (!announced) { announced = 1; printf("ready\n"); fflush(stdout); }
            printf("R %lld %u %u\n", now_us(), low, report[4] | report[5] << 8 | report[6] << 16 | (unsigned)report[7] << 24);
            if (low != prev) printf("C %lld %u\n", now_us(), low);
            prev = low;
        }
        fflush(stdout);
    }
    fflush(stdout);
    return 0;
}
"""


def can_build():
    with tempfile.TemporaryDirectory() as tmp:
        probe = Path(tmp) / "probe.cpp"
        probe.write_text("#include <string>\nint main() { return std::string().size(); }\n")
        return subprocess.run(["g++", "-m64", "-static-libstdc++", "-o", str(Path(tmp) / "probe"), str(probe)],
                              capture_output=True).returncode == 0


@unittest.skipUnless(sys.platform == "linux" and os.uname().machine == "x86_64" and shutil.which("g++")
                     and shutil.which("gcc"), "needs gcc and g++ on an x86-64 Linux host")
class FakeinputPacingTest(unittest.TestCase):
    def setUp(self):
        if not can_build():
            self.skipTest("no 64-bit C++ toolchain")
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        library = self.tmp / "libfakeinput.so"
        subprocess.run(["g++", "-m64", "-shared", "-fPIC", "-O2", "-Wno-attributes", "-pthread", "-std=c++17",
                        "-static-libstdc++", "-static-libgcc", "-Wl,--exclude-libs,ALL", "-o", str(library),
                        str(SOURCE), "-ldl"], check=True, capture_output=True)
        (self.tmp / "probe.c").write_text(PROBE)
        probe = self.tmp / "probe-bin"
        subprocess.run(["gcc", "-m64", "-o", str(probe), str(self.tmp / "probe.c")], check=True)
        self.probe = self.tmp / "steam"  # the report thread only starts for the Steam client
        shutil.copy(probe, self.probe)
        hooks = self.tmp / "hooks"
        hooks.mkdir()
        (hooks / "event0").touch()
        self.ring = self.tmp / "ring0"
        data = bytearray(RING_SIZE + DECK_IMU + TRITON_BLOCK)
        struct.pack_into("<IIIIQQQ", data, 0, RING_MAGIC, 2, EVENT, CAPACITY, 5, 0, 0)
        struct.pack_into("<I", data, PAD_TYPE_OFFSET, 0x80000000)  # deck
        struct.pack_into("<I", data, LATENCY_OFFSET, 3)  # low latency: 1 kHz
        self.ring.write_bytes(bytes(data))
        self.env = dict(os.environ, LD_PRELOAD=str(library), FAKE_EVDEV_DIR=str(hooks), FAKE_EVDEV_DECK="1",
                        FAKE_EVDEV_MEMFD_PATHS="0=" + str(self.ring))

    def run_probe(self, millis, env=None, during=None):
        process = subprocess.Popen([str(self.probe), str(millis)], stdout=subprocess.PIPE, text=True,
                                   env=dict(self.env, **(env or {})))
        self.addCleanup(process.kill)
        if during:
            during()
        out, _ = process.communicate(timeout=millis / 1000 + 20)
        self.assertEqual(process.returncode, 0)
        return [line.split() for line in out.splitlines() if line[:1] in ("R", "C")]

    def test_an_idle_pad_sends_heartbeats_not_one_report_per_millisecond(self):
        lines = self.run_probe(1500)
        times = [int(l[1]) for l in lines if l[0] == "R"]
        self.assertTrue(times, "no report at all")
        start = times[0] + 300000  # past the hold after the first change
        idle = [t for t in times if start <= t < start + 1000000]
        self.assertLess(len(idle), 400, "an idle low-latency pad sent %d reports in 1 s (want ~250 heartbeats)"
                        % len(idle))
        self.assertGreater(len(idle), 150, "the heartbeat stopped: %d reports in 1 s" % len(idle))

    def test_a_press_reaches_steam_long_before_the_next_heartbeat(self):
        libc = ctypes.CDLL(None, use_errno=True)
        with open(self.ring, "r+b") as f, mmap.mmap(f.fileno(), 0) as shared:
            address = ctypes.addressof(ctypes.c_uint32.from_buffer(shared, WAKE_OFFSET))
            presses = []

            def press(bit):
                seq = struct.unpack_from("<Q", shared, 32)[0]
                struct.pack_into("<Q", shared, 32, seq + 1)
                struct.pack_into("<I", shared, 40, bit)
                struct.pack_into("<Q", shared, 32, seq + 2)
                word = struct.unpack_from("<I", shared, WAKE_OFFSET)[0]
                struct.pack_into("<I", shared, WAKE_OFFSET, (word + 1) & 0xffffffff)
                presses.append(time.monotonic_ns() // 1000)
                libc.syscall(202, ctypes.c_void_p(address), 1, 2147483647, None, None, 0)  # FUTEX_WAKE, shared

            process = subprocess.Popen([str(self.probe), "5500"], stdout=subprocess.PIPE, text=True,
                                       env=dict(self.env, FAKE_PAD_HEARTBEAT_HZ="20"))
            self.addCleanup(process.kill)
            self.assertEqual(process.stdout.readline(), "ready\n")
            time.sleep(0.6)
            for i in range(16):
                press(1 if i % 2 == 0 else 0)
                time.sleep(0.3)
            out, _ = process.communicate(timeout=30)
            del address
        changes = [int(t) for line in out.splitlines() for kind, t in [line.split()[:2]] if kind == "C"]
        delays = []
        for p in presses:
            later = [c for c in changes if c >= p]
            self.assertTrue(later, "a press never reached the pad")
            delays.append(later[0] - p)
        delays.sort()
        median = delays[len(delays) // 2]
        self.assertLess(median, 5000, "median press-to-report %d us, delays %s" % (median, delays))
        self.assertLess(delays[int(len(delays) * 0.9)], 30000, "delays %s" % delays)


    def drain(self, process):
        """Reads the probe's stdout while the test writes (the pipe holds only 64 KB, ~2 s of 1 kHz reports)."""
        lines = []
        thread = threading.Thread(target=lambda: lines.extend(process.stdout))
        thread.start()

        def finish():
            process.wait(timeout=30)
            thread.join()
            return "".join(lines)

        return finish

    def writer(self):
        """Opens the ring the way the app does: snapshot seqlock, IMU block, wake word + shared futex wake."""
        libc = ctypes.CDLL(None, use_errno=True)
        f = open(self.ring, "r+b")
        shared = mmap.mmap(f.fileno(), 0)
        self.addCleanup(f.close)
        self.addCleanup(shared.close)
        address = ctypes.addressof(ctypes.c_uint32.from_buffer(shared, WAKE_OFFSET))

        def wake():
            word = struct.unpack_from("<I", shared, WAKE_OFFSET)[0]
            struct.pack_into("<I", shared, WAKE_OFFSET, (word + 1) & 0xffffffff)
            libc.syscall(202, ctypes.c_void_p(address), 1, 2147483647, None, None, 0)

        def press(bit):
            seq = struct.unpack_from("<Q", shared, 32)[0]
            struct.pack_into("<Q", shared, 32, seq + 1)
            struct.pack_into("<I", shared, 40, bit)
            struct.pack_into("<Q", shared, 32, seq + 2)
            t = time.monotonic_ns() // 1000
            wake()
            return t

        def gyro(value):
            seq = struct.unpack_from("<Q", shared, RING_SIZE + 8)[0]
            struct.pack_into("<Q", shared, RING_SIZE + 8, seq + 1)
            struct.pack_into("<I", shared, RING_SIZE, 0x31554D49)
            struct.pack_into("<hhh", shared, RING_SIZE + 22, value, -value, value // 2)
            struct.pack_into("<Q", shared, RING_SIZE + 8, seq + 2)
            wake()

        return press, gyro

    def test_gyro_streaming_keeps_the_low_latency_rate(self):
        # Steam asked for IMU: a sample every 4 ms. The pad must keep sending ~1 report per ms (no heartbeat drop).
        press, gyro = self.writer()
        process = subprocess.Popen([str(self.probe), "2500"], stdout=subprocess.PIPE, text=True, env=self.env)
        self.addCleanup(process.kill)
        self.assertEqual(process.stdout.readline(), "ready\n")
        finish = self.drain(process)
        end = time.monotonic() + 2.0
        n = 0
        while time.monotonic() < end:
            gyro(100 + (n % 50))
            n += 1
            time.sleep(0.004)
        out = finish()
        times = [int(l.split()[1]) for l in out.splitlines() if l.startswith("R ")]
        start = times[0] + 500000
        window = [t for t in times if start <= t < start + 1000000]
        self.assertGreater(len(window), 800, "reports in 1 s of gyro streaming: %d (today ~940, idle would be 250)"
                           % len(window))

    def test_a_change_in_the_middle_of_a_heartbeat_gap_goes_out_within_a_millisecond(self):
        # default 250 Hz heartbeat = 4 ms gaps; the press lands at a random phase of the gap
        press, _ = self.writer()
        env = dict(self.env)
        if os.environ.get("PACING_TEST_HZ"):  # A/B: 0 = the old fixed-rate loop
            env["FAKE_PAD_HEARTBEAT_HZ"] = os.environ["PACING_TEST_HZ"]
        process = subprocess.Popen([str(self.probe), "12000"], stdout=subprocess.PIPE, text=True, env=env)
        self.addCleanup(process.kill)
        self.assertEqual(process.stdout.readline(), "ready\n")
        finish = self.drain(process)
        time.sleep(0.6)
        rng = random.Random(7)
        presses = []
        for i in range(60):
            presses.append(press(1 if i % 2 == 0 else 0))
            time.sleep(0.12 + rng.random() * 0.004)
        out = finish()
        reports = [int(l.split()[1]) for l in out.splitlines() if l.startswith("R ")]
        changes = [int(l.split()[1]) for l in out.splitlines() if l.startswith("C ")]
        mid = 0
        delays = []
        for n, p in enumerate(presses):
            later = [c for c in changes if c >= p]
            self.assertTrue(later, "press %d of %d never reached the pad (%d changes seen, last report %d us after it)"
                            % (n, len(presses), len(changes), reports[-1] - p))
            delays.append(later[0] - p)
            before = [r for r in reports if r < p]
            if before and 1500 <= p - before[-1] <= 2500:
                mid += 1
        delays.sort()
        q = lambda f: delays[min(len(delays) - 1, int(len(delays) * f))]
        print("PRESS-LATENCY-US hz=%s p50=%d p90=%d p99=%d max=%d n=%d" % (
            os.environ.get("PACING_TEST_HZ", "default"), q(0.5), q(0.9), q(0.99), delays[-1], len(delays)))
        if os.environ.get("PACING_TEST_HZ") == "0":
            return
        # tolerance: 1 ms bound for the median, 1.5 ms for p90 (scheduler jitter of a shared host), none above 5 ms
        self.assertLess(delays[len(delays) // 2], 1000, "delays %s" % delays)
        self.assertLess(delays[int(len(delays) * 0.9)], 1500, "delays %s" % delays)
        self.assertLess(delays[-1], 5000, "delays %s" % delays)
        self.assertGreater(mid, 0, "no press landed 1.5-2.5 ms into a heartbeat gap")

    def test_the_idle_stream_has_no_gap_and_no_counter_hole(self):
        lines = self.run_probe(6000)
        reports = [(int(l[1]), int(l[3])) for l in lines if l[0] == "R"]
        start = reports[0][0] + 400000
        idle = [r for r in reports if r[0] >= start]
        gaps = [b[0] - a[0] for a, b in zip(idle, idle[1:])]
        self.assertGreater(len(idle), 1000)
        self.assertLess(max(gaps), 4000 + 8000, "longest gap %d us (heartbeat 4000, tolerance 8000 for host jitter)"
                        % max(gaps))
        self.assertTrue(all(b[1] == a[1] + 1 for a, b in zip(reports, reports[1:])), "packet counter hole")


if __name__ == "__main__":
    unittest.main()
