"""droiddeck-ntsync (preload/ntsync.c) under load: no wait on objects that keep getting signaled stays asleep.

Base harness for Resident Evil Village's castle-load stall (37 threads in INFINITE emulation waits, nothing wakes them;
a G925 tablet). Shape of a Wine game's sync traffic:
  - 6 waiter threads: WAIT_ANY on 1-3 objects (auto/manual events, semaphores, a mutex taken and released) and WAIT_ALL on two
    semaphores, each with a 2 s timeout; waiters exit and are replaced every few hundred waits (thread-exit cleanup path);
  - 2 producers set/pulse every event and release every semaphore about every millisecond;
  - a signal thread sends SIGUSR1 to waiters; the handler does a nested 1 ms wait (Wine's suspend handler waits inside it);
  - a fork+exec child shares the device and the objects (cross-process waits and wakes on the memfd region).
Oracle: no wait takes >= 1 s (its objects were re-signaled ~1000 times meanwhile = a lost wakeup), every thread finishes,
and the lost-wakeup detector (DD_NTSYNC_LOST_MS=1000) prints nothing. A mechanism found on a device gets its own forced case.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

PRELOAD = Path(__file__).resolve().parents[1] / "linuxfs/preload"

# Wine installs its signal handlers from ntdll.so; the emulation defers only handlers installed from there (dd_from_ntdll),
# so the harness installs SIGUSR1 through a library named ntdll.so as well (a handler installed from the program itself is
# not deferred and can re-enter a held object lock: that is a harness artifact, not Wine's shape).
NTDLL = r"""
#define _GNU_SOURCE
#include <signal.h>
#include <string.h>
int install_plain(int sig, void (*fn)(int)) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = fn;
  sa.sa_flags = SA_RESTART;
  sigemptyset(&sa.sa_mask);
  return sigaction(sig, &sa, NULL);
}
"""

PROGRAM = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct sem_args { uint32_t count, max; };
struct mutex_args { uint32_t owner, count; };
struct event_args { uint32_t manual, signaled; };
struct wait_args { uint64_t timeout, objs; uint32_t count, index, flags, owner, alert, pad; };
#define NT_CREATE_SEM _IOW('N', 0x80, struct sem_args)
#define NT_SEM_RELEASE _IOWR('N', 0x81, uint32_t)
#define NT_WAIT_ANY _IOWR('N', 0x82, struct wait_args)
#define NT_WAIT_ALL _IOWR('N', 0x83, struct wait_args)
#define NT_CREATE_MUTEX _IOW('N', 0x84, struct mutex_args)
#define NT_MUTEX_UNLOCK _IOWR('N', 0x85, struct mutex_args)
#define NT_CREATE_EVENT _IOW('N', 0x87, struct event_args)
#define NT_EVENT_SET _IOR('N', 0x88, uint32_t)
#define NT_EVENT_PULSE _IOR('N', 0x8a, uint32_t)

#define NEV 6
#define NSEM 2
int install_plain(int sig, void (*fn)(int));
static int dev, ev[NEV], semo[NSEM], mtx, nested_ev;
static volatile int stop;
static int slow, waits, timeouts, bad;
static uint64_t worst_ns;
static pthread_mutex_t stat_mx = PTHREAD_MUTEX_INITIALIZER;

static uint64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int wait_objs(unsigned long req, const int *objs, uint32_t n, uint32_t owner, uint64_t rel_ms, uint32_t *idx) {
  struct wait_args w = {now_ns() + rel_ms * 1000000ull, (uintptr_t)objs, n, 0, 0, owner, 0, 0};
  int r;
  do { r = ioctl(dev, req, &w); } while (r < 0 && errno == EINTR);
  if (idx) *idx = w.index;
  return r < 0 ? errno : 0;
}

static void note(uint64_t ns, int r) {
  pthread_mutex_lock(&stat_mx);
  waits++;
  if (ns > worst_ns) worst_ns = ns;
  if (ns >= 1000000000ull) slow++;
  if (r == ETIMEDOUT) timeouts++;
  else if (r && r != EOWNERDEAD) bad++;
  pthread_mutex_unlock(&stat_mx);
}

static void on_usr1(int sig) {
  (void)sig;
  int saved = errno;
  wait_objs(NT_WAIT_ANY, &nested_ev, 1, 77, 1, NULL); /* nested wait inside a handler, as Wine's suspend does */
  errno = saved;
}

static void *waiter(void *p) {
  unsigned seed = (unsigned)(uintptr_t)p * 2654435761u;
  uint32_t owner = 100 + (uint32_t)(uintptr_t)p;
  for (int i = 0; i < 400 && !stop; i++) {
    int objs[3];
    uint32_t n = 1 + rand_r(&seed) % 3, idx = 0;
    int kind = rand_r(&seed) % 10;
    uint64_t t0 = now_ns();
    int r;
    if (kind == 0) {
      r = wait_objs(NT_WAIT_ALL, semo, NSEM, owner, 2000, NULL);
    } else if (kind == 1) {
      objs[0] = mtx;
      r = wait_objs(NT_WAIT_ANY, objs, 1, owner, 2000, &idx);
      if (!r || r == EOWNERDEAD) { struct mutex_args u = {owner, 0}; ioctl(mtx, NT_MUTEX_UNLOCK, &u); }
    } else {
      for (uint32_t k = 0; k < n; k++) objs[k] = (rand_r(&seed) % 3) ? ev[rand_r(&seed) % NEV] : semo[rand_r(&seed) % NSEM];
      for (uint32_t k = 1; k < n; k++) if (objs[k] == objs[0]) objs[k] = ev[(k + 1) % NEV];
      r = wait_objs(NT_WAIT_ANY, objs, n, owner, 2000, &idx);
    }
    note(now_ns() - t0, r);
  }
  return NULL;
}

static void *producer(void *p) {
  (void)p;
  uint32_t v;
  for (int i = 0; !stop; i++) {
    for (int k = 0; k < NEV; k++) { v = 0; ioctl(ev[k], (i + k) % 7 ? NT_EVENT_SET : NT_EVENT_PULSE, &v); }
    for (int k = 0; k < NSEM; k++) { v = 1; ioctl(semo[k], NT_SEM_RELEASE, &v); }
    usleep(1000);
  }
  return NULL;
}

static pthread_t ws[6];
static int ws_dead[6]; /* set before a join: a joined thread's pthread_t must never be signalled */
static pthread_mutex_t ws_mx = PTHREAD_MUTEX_INITIALIZER;
static void *signaller(void *p) {
  (void)p;
  while (!stop) {
    pthread_mutex_lock(&ws_mx);
    int k = rand() % 6;
    if (!ws_dead[k]) pthread_kill(ws[k], SIGUSR1);
    pthread_mutex_unlock(&ws_mx);
    usleep(2000);
  }
  return NULL;
}

static int run_child(int argc, char **argv) {
  (void)argc;
  dev = atoi(argv[2]);
  for (int k = 0; k < NEV; k++) ev[k] = atoi(argv[3 + k]);
  for (int k = 0; k < NSEM; k++) semo[k] = atoi(argv[3 + NEV + k]);
  mtx = atoi(argv[3 + NEV + NSEM]);
  nested_ev = ev[0];
  pthread_t w[2], pr;
  for (int k = 0; k < 2; k++) pthread_create(&w[k], NULL, waiter, (void *)(uintptr_t)(50 + k));
  pthread_create(&pr, NULL, producer, NULL);
  for (int k = 0; k < 2; k++) pthread_join(w[k], NULL);
  stop = 1;
  pthread_join(pr, NULL);
  printf("child waits=%d slow=%d timeouts=%d bad=%d worst_ms=%llu\n", waits, slow, timeouts, bad, (unsigned long long)(worst_ns / 1000000));
  return slow || bad;
}

int main(int argc, char **argv) {
  alarm(120);
  if (argc > 1 && !strcmp(argv[1], "child")) return run_child(argc, argv);
  dev = open("/dev/ntsync", O_RDWR); /* no CLOEXEC: the exec'd child inherits the device and the objects */
  if (dev < 0) { printf("no device %d\n", errno); return 1; }
  for (int k = 0; k < NEV; k++) { struct event_args a = {(uint32_t)(k < 2), 0}; ev[k] = ioctl(dev, NT_CREATE_EVENT, &a); }
  for (int k = 0; k < NSEM; k++) { struct sem_args a = {0, 4}; semo[k] = ioctl(dev, NT_CREATE_SEM, &a); }
  struct mutex_args ma = {0, 0};
  mtx = ioctl(dev, NT_CREATE_MUTEX, &ma);
  struct event_args na = {1, 1};
  nested_ev = ioctl(dev, NT_CREATE_EVENT, &na);
  for (int k = 0; k < NEV; k++) fcntl(ev[k], F_SETFD, 0);
  for (int k = 0; k < NSEM; k++) fcntl(semo[k], F_SETFD, 0);
  fcntl(mtx, F_SETFD, 0);
  if (install_plain(SIGUSR1, on_usr1) != 0) { printf("no handler %d\n", errno); return 1; }
  pid_t child = fork();
  if (child == 0) {
    char a[16][16], *av[16];
    int n = 0;
    av[n++] = argv[0];
    av[n++] = "child";
    snprintf(a[0], 16, "%d", dev); av[n++] = a[0];
    for (int k = 0; k < NEV; k++) { snprintf(a[1 + k], 16, "%d", ev[k]); av[n++] = a[1 + k]; }
    for (int k = 0; k < NSEM; k++) { snprintf(a[1 + NEV + k], 16, "%d", semo[k]); av[n++] = a[1 + NEV + k]; }
    snprintf(a[1 + NEV + NSEM], 16, "%d", mtx); av[n++] = a[1 + NEV + NSEM];
    av[n] = NULL;
    execv("/proc/self/exe", av);
    _exit(127);
  }
  pthread_t pr[2], sg;
  for (int k = 0; k < 2; k++) pthread_create(&pr[k], NULL, producer, NULL);
  pthread_mutex_lock(&ws_mx);
  for (int k = 0; k < 6; k++) pthread_create(&ws[k], NULL, waiter, (void *)(uintptr_t)k);
  pthread_mutex_unlock(&ws_mx);
  pthread_create(&sg, NULL, signaller, NULL);
  for (int round = 1; round < 4; round++) /* replace waiters as they finish: thread-exit cleanup under load */
    for (int k = 0; k < 6; k++) {
      pthread_mutex_lock(&ws_mx);
      ws_dead[k] = 1;
      pthread_mutex_unlock(&ws_mx);
      pthread_join(ws[k], NULL);
      pthread_mutex_lock(&ws_mx);
      pthread_create(&ws[k], NULL, waiter, (void *)(uintptr_t)(round * 10 + k));
      ws_dead[k] = 0;
      pthread_mutex_unlock(&ws_mx);
    }
  for (int k = 0; k < 6; k++) {
    pthread_mutex_lock(&ws_mx);
    ws_dead[k] = 1;
    pthread_mutex_unlock(&ws_mx);
    pthread_join(ws[k], NULL);
  }
  int cs = 0;
  waitpid(child, &cs, 0);
  stop = 1;
  for (int k = 0; k < 2; k++) pthread_join(pr[k], NULL);
  pthread_join(sg, NULL);
  printf("parent waits=%d slow=%d timeouts=%d bad=%d worst_ms=%llu child_status=%d\n", waits, slow, timeouts, bad,
         (unsigned long long)(worst_ns / 1000000), WIFEXITED(cs) ? WEXITSTATUS(cs) : -1);
  return slow || bad || !WIFEXITED(cs) || WEXITSTATUS(cs);
}
"""


class NtsyncStressTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not shutil.which("cc"):
            raise unittest.SkipTest("no compiler")
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        (tmp / "prog.c").write_text(PROGRAM)
        (tmp / "ntdll.c").write_text(NTDLL)
        sources = sorted(str(p) for p in PRELOAD.glob("*.c"))
        subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-Wall", "-pthread", "-o", str(tmp / "libddsession.so"), *sources, "-ldl"],
                       check=True)
        subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-o", str(tmp / "ntdll.so"), str(tmp / "ntdll.c")], check=True)
        subprocess.run(["cc", "-O1", "-pthread", "-o", str(tmp / "prog"), str(tmp / "prog.c"), str(tmp / "ntdll.so"),
                        "-Wl,-rpath," + str(tmp)], check=True)
        cls.program = tmp / "prog"
        cls.preload = tmp / "libddsession.so"

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_no_wait_outlives_a_thousand_signals(self):
        env = dict(os.environ, LD_PRELOAD=str(self.preload), DD_SYNC="1", DD_NTSYNC_LOST_MS="1000")
        proc = subprocess.Popen([str(self.program)], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            stdout, stderr = proc.communicate(timeout=60)
        except subprocess.TimeoutExpired:  # a hang: every thread's kernel wait + syscall, then kill
            dump = []
            for task in sorted(Path(f"/proc/{proc.pid}/task").iterdir()):
                def rd(n):
                    try:
                        return (task / n).read_text().strip()
                    except OSError as e:
                        return f"? ({e.errno})"
                dump.append(f"tid {task.name} {rd('comm')} wchan={rd('wchan')} syscall={rd('syscall')}")
            proc.kill()
            stdout, stderr = proc.communicate()
            self.fail("HANG after 60 s:\n" + "\n".join(dump) + "\n" + stdout + stderr)
        out = subprocess.CompletedProcess(proc.args, proc.returncode, stdout, stderr)
        report = out.stdout + out.stderr
        self.assertEqual(out.returncode, 0, report)
        m = re.search(r"parent waits=(\d+) slow=(\d+) timeouts=(\d+) bad=(\d+)", out.stdout)
        self.assertIsNotNone(m, report)
        self.assertGreaterEqual(int(m.group(1)), 6 * 400 * 3, report)  # the waits really ran (not a vacuous pass)
        self.assertEqual(m.group(2), "0", report)
        self.assertIn("child waits=", out.stdout, report)
        self.assertNotIn("lost wakeup?", out.stderr, report)


if __name__ == "__main__":
    unittest.main()
