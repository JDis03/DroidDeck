"""droiddeck-ntsync (preload/ntsync.c): a waiter left asleep while its object reads signaled is named in the log.

Resident Evil Village's castle load stalls on about half of its starts on a G925 tablet (test76/test77): 37 of the
game's threads sit in INFINITE waits of the emulation (futex on q->signaled, slots 0x548 = sizeof(struct ns_q) apart) and
nothing wakes them. Whether a wakeup was lost or the game deadlocked is not visible in any log. The emulation now checks its
sleeping waiters once a second from its own wait path (never from a wake path or a nested wait): a waiter asleep >= N s
(DD_NTSYNC_LOST_MS, default 5000) while an object it waits on reads signaled gets one stderr line, once per waiter, at most
8 a process:
  droiddeck-ntsync: lost wakeup? waiter tid T (pid P) asleep M ms on event#S (a=A b=B gen G, queue head H), wait any 1/1
The forged case: a waiter queued on an auto-reset event whose signaled field is set in the shared region without a wake.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

PRELOAD = Path(__file__).resolve().parents[1] / "linuxfs/preload"

PROGRAM = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

struct event_args { uint32_t manual, signaled; };
struct wait_args { uint64_t timeout, objs; uint32_t count, index, flags, owner, alert, pad; };
#define NT_WAIT_ANY _IOWR('N', 0x82, struct wait_args)
#define NT_CREATE_EVENT _IOW('N', 0x87, struct event_args)
#define NT_EVENT_SET _IOR('N', 0x88, uint32_t)

/* the emulation's shared region (ntsync.c, NS_VERSION 2): head 64 KiB, 65536 objects of 128 B */
#define OBJ_OFF 65536ul
#define OBJ_SZ 128ul
#define SLOTS 65536ul
struct obj { uint32_t lock, type, gen, all_hint, a, b, ownerdead, busy, any_head, any_tail, all_head, all_tail; };

static int dev;
static volatile int stop_ticker, waiter_back;
static volatile long waiter_tid;

static uint64_t mono_ns(int64_t delta_ms) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec + (uint64_t)(delta_ms * 1000000);
}

static int wait_on(int obj, uint32_t owner, uint64_t timeout) {
  struct wait_args w = {timeout, (uintptr_t)&obj, 1, 0, 0, owner, 0, 0};
  int r;
  do { r = ioctl(dev, NT_WAIT_ANY, &w); } while (r < 0 && errno == EINTR);
  return r < 0 ? errno : 0;
}

static int lost_ev, tick_ev;
static void *waiter(void *p) {
  (void)p;
  waiter_tid = syscall(SYS_gettid);
  int r = wait_on(lost_ev, 31, UINT64_MAX);
  waiter_back = r == 0 ? 1 : -1;
  return NULL;
}
/* timed waits = the emulation's own wait path runs (games have such threads; the scan rides on them) */
static void *ticker(void *p) {
  (void)p;
  while (!stop_ticker) wait_on(tick_ev, 32, mono_ns(100));
  return NULL;
}

static struct obj *find_queued_event(void *region) {
  for (unsigned long s = 0; s < SLOTS; s++) {
    struct obj *o = (struct obj *)((char *)region + OBJ_OFF + s * OBJ_SZ);
    if (o->type == 3 && o->any_head) return o;
  }
  return NULL;
}

int main(int argc, char **argv) {
  alarm(60);
  int forged = argc > 1 && !strcmp(argv[1], "forged");
  dev = open("/dev/ntsync", O_RDWR | O_CLOEXEC);
  if (dev < 0) { printf("no device %d\n", errno); return 1; }
  struct event_args auto_unset = {0, 0};
  lost_ev = ioctl(dev, NT_CREATE_EVENT, &auto_unset);
  tick_ev = ioctl(dev, NT_CREATE_EVENT, &auto_unset);
  pthread_t w, t;
  pthread_create(&w, NULL, waiter, NULL);
  pthread_create(&t, NULL, ticker, NULL);
  usleep(300000);
  if (forged) {
    /* the device fd is the region's memfd: set the event's signaled field without the emulation's wake */
    off_t size = lseek(dev, 0, SEEK_END);
    void *region = mmap(NULL, OBJ_OFF + SLOTS * OBJ_SZ, PROT_READ | PROT_WRITE, MAP_SHARED, dev, 0);
    if (region == MAP_FAILED) { printf("no region %d (size %lld)\n", errno, (long long)size); return 1; }
    struct obj *o = find_queued_event(region);
    if (!o) { printf("no queued event\n"); return 1; }
    __atomic_store_n(&o->b, 1, __ATOMIC_SEQ_CST);
    printf("forged slot %ld waiter tid %ld\n", (long)(((char *)o - (char *)region - OBJ_OFF) / OBJ_SZ), waiter_tid);
  }
  fflush(stdout);
  usleep(3000000); /* DD_NTSYNC_LOST_MS=1500 in the test: >= 2 scans past the limit */
  if (!forged) printf("waiter back before the set: %d\n", waiter_back);
  uint32_t v = 0;
  ioctl(lost_ev, NT_EVENT_SET, &v); /* a real set: wakes the waiter in both cases */
  pthread_join(w, NULL);
  stop_ticker = 1;
  pthread_join(t, NULL);
  printf("done waiter=%d tid=%ld\n", waiter_back, waiter_tid);
  return waiter_back == 1 ? 0 : 1;
}
"""

LINE = re.compile(r"droiddeck-ntsync: lost wakeup\? waiter tid (\d+) \(pid \d+\) asleep (\d+) ms on event#(\d+) "
                  r"\(a=0 b=1 gen \d+, queue head \d+\), wait any 1/1")


class NtsyncLostWakeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not shutil.which("cc"):
            raise unittest.SkipTest("no compiler")
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        (tmp / "prog.c").write_text(PROGRAM)
        sources = sorted(str(p) for p in PRELOAD.glob("*.c"))
        subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-Wall", "-pthread", "-o", str(tmp / "libddsession.so"), *sources, "-ldl"],
                       check=True)
        subprocess.run(["cc", "-O1", "-pthread", "-o", str(tmp / "prog"), str(tmp / "prog.c")], check=True)
        cls.program = tmp / "prog"
        cls.preload = tmp / "libddsession.so"

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_program(self, *args):
        env = dict(os.environ, LD_PRELOAD=str(self.preload), DD_SYNC="1", DD_NTSYNC_LOST_MS="1500")
        out = subprocess.run([str(self.program), *args], env=env, capture_output=True, text=True, timeout=90)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        return out

    def test_a_forged_lost_wakeup_is_named_once(self):
        out = self.run_program("forged")
        m = re.search(r"forged slot (\d+) waiter tid (\d+)", out.stdout)
        self.assertIsNotNone(m, out.stdout)
        lines = [l for l in out.stderr.splitlines() if "lost wakeup?" in l]
        self.assertEqual(len(lines), 1, out.stderr)
        hit = LINE.search(lines[0])
        self.assertIsNotNone(hit, lines[0])
        self.assertEqual(hit.group(1), m.group(2))  # the waiter's own tid
        self.assertEqual(hit.group(3), m.group(1))  # the forged object's slot
        self.assertGreaterEqual(int(hit.group(2)), 1500)

    def test_normal_waits_and_sets_stay_silent(self):
        out = self.run_program()
        self.assertIn("waiter back before the set: 0", out.stdout)  # it really slept on an unsignaled event
        self.assertNotIn("lost wakeup?", out.stderr)


if __name__ == "__main__":
    unittest.main()
