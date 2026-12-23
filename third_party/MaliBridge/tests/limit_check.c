/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * limit_check: server/server_limit.c on its own - the arithmetic behind the session report's "limited by" line.
 *   1  switch values;
 *   2  GPU windows from raw counters (busy %, average clock, GPU off, bad timestamps);
 *   3  the totals the counter thread feeds and the report's snapshot deltas (stale, no new sample, cycles standing still);
 *   4  /proc stat parsing (names with spaces and parentheses, long names, junk);
 *   5  per-thread shares over a fake /proc tree (hottest foreground thread, background thread kept apart, a thread born in the
 *      interval, a vanished process);
 *   6  the classifier on its boundaries and with an unknown side;
 *   7  scenarios: a GPU-bound game (Dark Souls III on the Tab S10+: ~19 fps, GPU saturated, main thread half busy), a CPU-bound one
 * (Sekiro on a Mali-G925 tablet: main thread 78 %, GPU half idle), a menu (both idle), a compile stall;
 *   8  the summary line and the JSON object (names sanitised, nothing under LM_MIN_SECONDS).
 * `limit_check --json` prints the scenario JSON objects, one per line, for host/limit_test.sh to parse.
 * Prints "OK: ..." / "FAILED: ..." last.
 */
#include "../server/server_limit.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int steps, fails;
static void check(int ok, const char *what)
{
    steps++;
    if (!ok) {
        fails++;
        printf("  FAIL %s\n", what);
    }
}
#define NEAR(a, b) (fabs((a) - (b)) < 1e-6)

static void put_stat(const char *root, int pid, int tid, const char *comm, unsigned long ut, unsigned long st)
{
    char p[300];
    snprintf(p, sizeof(p), "%s/%d", root, pid);
    mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/%d/task", root, pid);
    mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/%d/task/%d", root, pid, tid);
    mkdir(p, 0755);
    snprintf(p, sizeof(p), "%s/%d/task/%d/stat", root, pid, tid);
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "%d (%s) S 1 1 1 0 -1 4194560 100 0 0 0 %lu %lu 0 0 20 0 1 0 12345 1000000 100 18446744073709551615 1 1 0 0 0 0 0 0 0 0 0 0 17 3 0 0 0 0 0\n",
            tid, comm, ut, st);
    fclose(f);
}

static void scenario(lm_stats *s, int ticks, double busy, double mhz, double hot, double bg, const char *name)
{
    for (int i = 0; i < ticks; i++) {
        double j = (i % 5) - 2; /* a little spread */
        double b = busy < 0 ? busy : fmin(100, fmax(0, busy + j)), h = hot < 0 ? hot : fmin(100, fmax(0, hot + j));
        lm_stats_add(s, 2.0, lm_classify(b, h, bg), b, mhz, h, name);
    }
}

int main(int argc, char **argv)
{
    int json = argc > 1 && !strcmp(argv[1], "--json");

    /* 1 */
    check(lm_parse_mode(NULL) == LM_MODE_OFF && lm_parse_mode("") == LM_MODE_OFF && lm_parse_mode("0") == LM_MODE_OFF &&
              lm_parse_mode("1") == LM_MODE_ALL && lm_parse_mode("on") == LM_MODE_ALL && lm_parse_mode("gpu") == LM_MODE_GPU &&
              lm_parse_mode("CPU") == LM_MODE_CPU && lm_parse_mode("banana") == LM_MODE_OFF,
          "1 switch values");

    /* 2 */
    lm_gpu_win w = lm_gpu_window(0.94e9, 1.0e9, 1000000000ull, 2000000000ull);
    check(w.valid && NEAR(w.busy, 94.0) && NEAR(w.mhz, 1000.0), "2a 94 % busy at 1000 MHz over one second");
    w = lm_gpu_window(0.5e9, 1.1e9, 0, 500000000ull); /* half a second: the clock is cycles per second */
    check(w.valid && NEAR(w.mhz, 2200.0) && fabs(w.busy - 45.4545) < 0.001, "2b a half-second window scales the clock");
    w = lm_gpu_window(0, 0, 0, 1000000000ull);
    check(w.valid && w.busy == 0 && w.mhz == 0, "2c no cycles counted = GPU off = 0 % busy");
    w = lm_gpu_window(2e9, 1e9, 0, 1000000000ull);
    check(w.valid && w.busy == 100.0, "2d busy never above 100 %");
    w = lm_gpu_window(1, 1, 5, 5);
    check(!w.valid, "2e an empty time span is invalid");
    w = lm_gpu_window(NAN, 1, 0, 10);
    check(!w.valid, "2f NaN is invalid");

    /* 3 */
    lm_gpu_snap a, b;
    lm_gpu_reset();
    check(!lm_gpu_snapshot(&a, 100.0), "3a nothing fed: no snapshot");
    lm_gpu_feed(0.9e9, 1.0e9, 1.0, 100.0);
    check(lm_gpu_snapshot(&a, 101.0) && a.n == 1, "3b one sample");
    lm_gpu_feed(0.5e9, 1.0e9, 1.0, 101.0);
    lm_gpu_feed(0.3e9, 1.0e9, 1.0, 102.0);
    check(lm_gpu_snapshot(&b, 102.5) && b.n == 3, "3c three samples");
    w = lm_gpu_delta(&a, &b);
    check(w.valid && NEAR(w.busy, 40.0) && NEAR(w.mhz, 1000.0), "3d the delta covers only the two newer samples (40 %)");
    w = lm_gpu_delta(&b, &b);
    check(!w.valid, "3e no sample in between: invalid");
    lm_gpu_feed(0, 0, 2.0, 103.0);
    lm_gpu_snapshot(&a, 103.0);
    w = lm_gpu_delta(&b, &a);
    check(w.valid && w.busy == 0 && w.mhz == 0, "3f cycles standing still = GPU off, 0 % (not a division by zero)");
    check(!lm_gpu_snapshot(&a, 103.0 + LM_STALE_S + 1), "3g an old sample is not now");
    lm_gpu_feed(-1, 1, 1, 1);
    lm_gpu_feed(1, 1, 0, 1);
    lm_gpu_snapshot(&b, 103.0);
    check(b.n == 4, "3h bad feeds are dropped");
    lm_gpu_reset();

    /* 4 */
    uint64_t t;
    char c[16];
    check(lm_parse_stat("4242 (DarkSoulsIII.ex) S 1 1 1 0 -1 4194560 100 0 0 0 150 20 0 0 20 0 1 0 1 2 3", &t, c) && t == 170 && !strcmp(c, "DarkSoulsIII.ex"),
          "4a plain line");
    check(lm_parse_stat("7 (a b) c) R 1 1 1 0 -1 0 0 0 0 0 5 6 0 0", &t, c) && t == 11 && !strcmp(c, "a b) c"), "4b comm with a space and a parenthesis");
    check(lm_parse_stat("7 (averyveryverylongthreadname) R 1 1 1 0 -1 0 0 0 0 0 5 6 0", &t, c) && strlen(c) == 15, "4c long comm cut to 15");
    check(!lm_parse_stat("7 (x) R 1 1 1", &t, c) && !lm_parse_stat("garbage", &t, c) && !lm_parse_stat("", &t, c), "4d short and junk lines refused");
    check(lm_is_background("dxvk-shader-3") && lm_is_background("dxvk-pcompile-1") && lm_is_background("vkb-transcode") && lm_is_background("wine-audio") &&
              !lm_is_background("DarkSoulsIII.ex") && !lm_is_background("dxvk-submit") && !lm_is_background("vkb-present") && !lm_is_background("RenderThread"),
          "4e background names");

    /* 5 */
    char root[] = "/tmp/limit_check_XXXXXX";
    if (!mkdtemp(root)) return 2;
    lm_thr *th = calloc(1, sizeof(*th));
    put_stat(root, 900, 900, "Game.exe", 1000, 100);
    put_stat(root, 900, 901, "dxvk-submit", 500, 0);
    put_stat(root, 900, 902, "dxvk-shader-1", 0, 0);
    int n = lm_thr_scan(th, root, 900, 10.0, 100);
    check(n == 3 && th->hot < 0 && th->primed, "5a first scan: threads counted, shares not known yet");
    put_stat(root, 900, 900, "Game.exe", 1000 + 150, 100 + 10); /* +160 ticks in 2 s = 80 % */
    put_stat(root, 900, 901, "dxvk-submit", 500 + 40, 0);        /* 20 % */
    put_stat(root, 900, 902, "dxvk-shader-1", 190, 10);         /* 100 % but a compile thread */
    put_stat(root, 900, 903, "newborn", 100, 0);                /* born in the interval: 50 % */
    n = lm_thr_scan(th, root, 900, 12.0, 100);
    check(n == 4 && th->ok, "5b second scan reads four threads");
    check(NEAR(th->hot, 80.0) && th->hot_tid == 900 && !strcmp(th->hot_name, "Game.exe"), "5c hottest foreground thread: Game.exe at 80 %");
    check(NEAR(th->bg, 100.0) && !strcmp(th->bg_name, "dxvk-shader-1"), "5d the compile thread is kept apart: 100 %");
    put_stat(root, 900, 900, "Renamed", 1000 + 150 + 5, 100 + 10); /* +5 in 2 s = 2.5 %; renamed with prctl: still the same thread */
    put_stat(root, 900, 903, "newborn", 100 + 190, 0);               /* 95 % now */
    n = lm_thr_scan(th, root, 900, 14.0, 100);
    check(NEAR(th->hot, 95.0) && !strcmp(th->hot_name, "newborn"), "5e a new hottest thread takes over");
    put_stat(root, 900, 903, "newborn", 5, 0); /* the tid reused by a younger thread: its own ticks over the interval, not a negative */
    put_stat(root, 900, 900, "Renamed", 1000 + 150 + 5 + 20, 100 + 10); /* +20 = 10 % */
    lm_thr_scan(th, root, 900, 16.0, 100);
    check(NEAR(th->hot, 10.0) && !strcmp(th->hot_name, "Renamed"), "5e2 a renamed thread keeps its baseline (no 100 % spike), a reused tid does not underflow");
    check(lm_thr_scan(th, root, 12345, 18.0, 100) == -1 && !th->ok && th->hot < 0, "5f a process that is gone: unreadable, no share");
    free(th);
    {
        char cmd[400];
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
        if (system(cmd)) {}
    }

    /* 6 */
    check(lm_classify(95, 50, 0) == LM_GPU, "6a GPU saturated, thread half busy -> GPU");
    check(lm_classify(55, 78, 0) == LM_CPU, "6b main thread 78 %, GPU 55 % -> CPU");
    check(lm_classify(95, 90, 0) == LM_BOTH, "6c both saturated -> both");
    check(lm_classify(40, 40, 0) == LM_WAIT, "6d both low -> waiting");
    check(lm_classify(40, 40, 80) == LM_COMPILE, "6e both low with a compile thread busy -> compiling");
    check(lm_classify(95, 50, 99) == LM_GPU, "6f a busy compile thread does not hide a saturated GPU");
    check(lm_classify(72, 0, 0) == LM_GPU && lm_classify(71.9, 0, 0) == LM_WAIT, "6g GPU boundary at 0.8 x 90 = 72 %");
    check(lm_classify(0, 68, 0) == LM_CPU && lm_classify(0, 67.9, 0) == LM_WAIT, "6h thread boundary at 0.8 x 85 = 68 %");
    check(lm_classify(-1, 90, 0) == LM_CPU && lm_classify(-1, 30, 0) == LM_NOT_CPU, "6i GPU unknown: the thread decides or the CPU is ruled out");
    check(lm_classify(95, -1, 0) == LM_GPU && lm_classify(30, -1, 0) == LM_NOT_GPU, "6j thread unknown: the GPU decides or is ruled out");
    check(lm_classify(-1, -1, 0) == -1, "6k both unknown: not counted");
    check(lm_classify(80, 75, 0) == LM_GPU && lm_classify(75, 80, 0) == LM_CPU, "6l the side nearer its saturation wins");

    /* 7, 8 */
    char line[900], js[1300];
    lm_stats ds3 = {0}, sekiro = {0}, menu = {0}, comp = {0}, mixed = {0}, shortrun = {0}, nogpu = {0};
    scenario(&ds3, 60, 96, 1100, 45, 5, "DarkSoulsIII.ex");
    scenario(&sekiro, 60, 55, 800, 78, 5, "sekiro.exe");
    scenario(&menu, 30, 8, 300, 5, 0, "steamwebhelper");
    scenario(&comp, 30, 30, 700, 25, 95, "Game.exe");
    scenario(&mixed, 20, 96, 1000, 40, 0, "Game.exe");
    scenario(&mixed, 20, 40, 1000, 80, 0, "Game.exe");
    scenario(&shortrun, 4, 96, 1000, 40, 0, "Game.exe");
    scenario(&nogpu, 30, -1, 0, 80, 0, "Game.exe");
    check(lm_headline(&ds3) == LM_GPU && ds3.t[LM_GPU] > 0.9 * ds3.secs, "7a DS3 on the S10+ classifies as GPU");
    check(lm_headline(&sekiro) == LM_CPU && sekiro.t[LM_CPU] > 0.9 * sekiro.secs, "7b Sekiro on the G925 tablet classifies as CPU");
    check(lm_headline(&menu) == LM_WAIT, "7c an idle menu is waiting");
    check(lm_headline(&comp) == LM_COMPILE, "7d a compile stall is compiling");
    check(lm_headline(&mixed) < 0 && mixed.t[LM_GPU] > 0 && mixed.t[LM_CPU] > 0, "7e half GPU, half CPU: no headline (mixed)");
    lm_text(&mixed, line, sizeof(line));
    check(strstr(line, "limited by: mixed") && strstr(line, "GPU 50%") && strstr(line, "CPU 50%"), "7e2 and the line lists both");
    check(NEAR(lm_hist_median(ds3.busy_hist, ds3.busy_n), 95.0) || NEAR(lm_hist_median(ds3.busy_hist, ds3.busy_n), 100.0) ||
              NEAR(lm_hist_median(ds3.busy_hist, ds3.busy_n), 90.0),
          "7f median busy near 96");
    check(lm_hist_median(menu.busy_hist, 0) < 0, "7g no samples: no median");
    check(lm_text(&shortrun, line, sizeof(line)) == 0 && !line[0], "8a under 10 s: no line");
    check(lm_text(&ds3, line, sizeof(line)) > 0 && strstr(line, "limited by: mostly GPU") && strstr(line, "GPU busy median 9") && strstr(line, "1100 MHz") &&
              strstr(line, "hottest game thread median"),
          "8b DS3 line");
    check(lm_text(&sekiro, line, sizeof(line)) > 0 && strstr(line, "limited by: mostly CPU") && strstr(line, "thread sekiro.exe") && strstr(line, "of a core"),
          "8c Sekiro line names the thread");
    check(lm_text(&nogpu, line, sizeof(line)) > 0 && strstr(line, "GPU busy unknown") && strstr(line, "limited by: mostly CPU"), "8d without counters the thread decides and the line says GPU unknown");
    lm_stats evil = {0};
    for (int i = 0; i < 10; i++) lm_stats_add(&evil, 2.0, LM_CPU, 10, 500, 90, "a|b`\n\"x\\");
    check(lm_text(&evil, line, sizeof(line)) > 0 && !strchr(line, '\n') && !strchr(line, '`') && !strchr(line, '|') && strstr(line, "a?b???x?"), "8e thread names are sanitised");
    lm_json(&evil, js, sizeof(js));
    check(strstr(js, "\"verdict\": \"CPU\"") && strstr(js, "\"cpu_thread\": \"a?b???x?\"") && js[0] == '{' && js[strlen(js) - 1] == '}', "8f JSON");
    lm_json(&shortrun, js, sizeof(js));
    check(strstr(js, "too short") != NULL, "8g JSON of a short run says so");
    char tiny[20];
    size_t tl = lm_text(&ds3, tiny, sizeof(tiny));
    check(tl < sizeof(tiny) && strlen(tiny) == tl, "8h a small buffer is cut, not overrun");

    if (json) {
        lm_stats *all[] = {&ds3, &sekiro, &menu, &comp, &mixed, &evil, &nogpu, &shortrun};
        for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
            lm_json(all[i], js, sizeof(js));
            printf("%s\n", js);
        }
        return 0;
    }
    if (fails) printf("FAILED: %d of %d checks\n", fails, steps);
    else printf("OK: %d checks\n", steps);
    return fails != 0;
}
