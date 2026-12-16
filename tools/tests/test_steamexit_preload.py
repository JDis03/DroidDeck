"""The Steam client's crash at its exit (log T048, log T049, log T050; log T051 on Adreno): Valve's client aborts in free()
or segfaults right after its "Shutdown" line, its own crash handler writes nothing, and no log says which library it was.
libddsession's steamexit.c says when the client starts to exit (caller, threads still running) and, on a crash signal,
the thread and the frames as library+offset, then hands the signal on so the exit status stays what it was."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

PRELOAD = Path(__file__).resolve().parents[1] / "linuxfs/preload"

# argv[1] picks how the "client" ends. Every way also runs with the preload off, and the status must match.
PROGRAM = r"""
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static const char *how;
static volatile int exiting;
static void own_handler(int sig) { (void)sig; write(1, "[own handler]", 13); signal(sig, SIG_DFL); raise(sig); }
__attribute__((noinline)) static void bad_free(void) {
  char *p = malloc(64);
  free(p + 16);  /* free(): invalid pointer -> abort() */
}
static void at_exit(void) {
  printf("[atexit]");
  fflush(stdout);
  exiting = 1;
  if (!strcmp(how, "heap") || !strcmp(how, "heap-own")) bad_free();
  if (!strcmp(how, "thread")) sleep(5);
}
static void *worker(void *arg) {
  (void)arg;
  while (!exiting) usleep(1000);
  *(volatile int *)0 = 1;  /* a thread still running faults while main is in exit */
  return NULL;
}
int main(int argc, char **argv) {
  how = argv[1];
  atexit(at_exit);
  printf("ran");
  if (!strcmp(how, "heap-own")) signal(SIGABRT, own_handler);  /* Steam's breakpad comes in after the preload */
  if (!strcmp(how, "thread")) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
  if (!strcmp(how, "running")) { fflush(stdout); *(volatile int *)0 = 1; }
  if (!strcmp(how, "return")) return 0;
  exit(0);
}
"""


@unittest.skipUnless(shutil.which("cc"), "needs cc")
class SteamExitPreloadTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp())
        cls.lib = cls.tmp / "libsteamexit.so"
        subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-Wall", "-Werror", "-pthread", "-o", str(cls.lib),
                        str(PRELOAD / "steamexit.c"), str(PRELOAD / "gpuexit.c"), "-ldl"], check=True)
        source = cls.tmp / "program.c"
        source.write_text(PROGRAM)
        bindir = cls.tmp / "Steam/steamrtarm64"
        bindir.mkdir(parents=True)
        cls.client = bindir / "steam"
        subprocess.run(["cc", "-O1", "-g", "-pthread", "-o", str(cls.client), str(source)], check=True)
        cls.elsewhere = cls.tmp / "steam"
        shutil.copy(cls.client, cls.elsewhere)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_it(self, exe, how, *args, preload=True, env=None):
        e = {k: v for k, v in os.environ.items() if k not in ("DD_STEAM_EXIT_DIAG", "LD_PRELOAD")}
        if preload:
            e["LD_PRELOAD"] = str(self.lib)
        e.update(env or {})
        return subprocess.run([str(exe), how, *args], env=e, capture_output=True, text=True, timeout=30)

    def same_status(self, how):
        with_it, without = self.run_it(self.client, how), self.run_it(self.client, how, preload=False)
        self.assertEqual(with_it.returncode, without.returncode, how)
        self.assertEqual(with_it.stdout, without.stdout, how)
        return with_it

    def test_a_clean_exit_says_who_called_exit_and_which_threads_run(self):
        r = self.same_status("exit")
        self.assertEqual(r.returncode, 0)
        self.assertEqual(r.stdout, "ran[atexit]")
        self.assertRegex(r.stderr, r"droiddeck: steam client \d+ is exiting: exit\(0\) called from steam\+0x[0-9a-f]+.*; "
                                   r"1 thread\(s\) still running: steam x1\n")
        self.assertNotIn("frames", r.stderr)

    def test_returning_from_main_is_seen_by_the_exit_handler(self):
        r = self.same_status("return")
        self.assertEqual(r.returncode, 0)
        self.assertRegex(r.stderr, r"steam client \d+ is exiting: its exit handlers \(main returned or exit\(\) was called elsewhere\); "
                                   r"1 thread\(s\) still running")

    def test_the_heap_abort_at_exit_names_the_thread_and_the_frames(self):
        r = self.same_status("heap")
        self.assertEqual(r.returncode, -6)
        # glibc words it by version: "free(): invalid pointer", "double free or corruption (!prev)", ...
        self.assertRegex(r.stderr, r"free\(\)|double free|corruption")
        self.assertRegex(r.stderr, r"steam client \d+: SIGABRT during its exit, thread \d+ \(steam, the exiting thread\), code -6; "
                                   r"frames \(library\+file offset\):\n")
        frames = [line for line in r.stderr.splitlines() if line.startswith("droiddeck:   ")]
        self.assertTrue(frames, r.stderr)
        self.assertTrue(any("libc.so" in line for line in frames), frames)
        self.assertTrue(any(" steam+0x" in line for line in frames), frames)  # the client's own code that freed it

    def test_steams_own_handler_still_gets_the_signal(self):
        r = self.same_status("heap-own")
        self.assertEqual(r.returncode, -6)
        self.assertIn("[own handler]", r.stdout)
        self.assertIn("SIGABRT during its exit", r.stderr)
        self.assertEqual(r.stderr.count("frames (library+file offset)"), 1)

    def test_a_thread_that_faults_while_main_exits_is_named_as_another_thread(self):
        r = self.same_status("thread")
        self.assertEqual(r.returncode, -11)
        self.assertRegex(r.stderr, r"steam client \d+ is exiting: exit\(0\).*; 2 thread\(s\) still running")
        self.assertRegex(r.stderr, r"SIGSEGV during its exit, thread \d+ \(steam, not the exiting thread\), code 1, address 0x0;")

    def test_a_crash_while_running_is_said_too(self):
        r = self.same_status("running")
        self.assertEqual(r.returncode, -11)
        self.assertRegex(r.stderr, r"steam client \d+: SIGSEGV while running, thread \d+ \(steam\), code 1, address 0x0;")
        self.assertIn(" steam+0x", r.stderr)

    def test_other_processes_and_steams_helper_calls_say_nothing(self):
        for exe, args in ((self.elsewhere, ()), (self.client, ("-shutdown",)), (self.client, ("steam://rungameid/10",))):
            r = self.run_it(exe, "heap", *args)
            self.assertEqual(r.returncode, -6)
            self.assertNotIn("droiddeck:", r.stderr, (exe, args))

    def test_it_can_be_turned_off(self):
        r = self.run_it(self.client, "heap", env={"DD_STEAM_EXIT_DIAG": "0"})
        self.assertEqual(r.returncode, -6)
        self.assertNotIn("droiddeck:", r.stderr)


if __name__ == "__main__":
    unittest.main()
