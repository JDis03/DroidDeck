/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Evidence: what limits the frame rate. The session report (server_report.c) had no GPU load and no per-thread CPU, so a slow
 * game could not be told apart as GPU-bound, CPU-bound (one hot thread) or waiting (on a sync, a compile, streaming, a frame cap).
 * This file is the arithmetic of that, with no server dependency (host/limit_test.sh links it on its own):
 *   - GPU busy % and average clock from the hardware counters' windows (server_hwcnt.c feeds it),
 *   - per-thread CPU share of a process from /proc/<pid>/task/<tid>/stat,
 *   - a classifier per report tick and a per-process summary line / JSON object.
 * Switch VKBRIDGE_GPU_BUSY (server-wide): 0 off (default), 1 all, gpu counters only, cpu thread shares only.
 */
#ifndef VKB_SERVER_LIMIT_H
#define VKB_SERVER_LIMIT_H

#include <stddef.h>
#include <stdint.h>

/* A saturated GPU reads about 90 % busy (the last percents are bubbles between passes); a saturated thread about 85 % of a core
 * (a CPU-bound game's main thread waits on round trips to the server: Sekiro/DS3 measured 77-80 %). A side counts as the limit at
 * LM_MIN_SCORE (0.8) of its saturation. To be tuned from the device round. */
#define LM_GPU_SAT 90.0
#define LM_CPU_SAT 85.0
#define LM_MIN_SCORE 0.8
#define LM_BG_BUSY 60.0 /* a background (compile/audio) thread this hot while nothing else limits: "compiling" */
#define LM_MAX_THREADS 256
#define LM_NAMES 8
#define LM_MIN_SECONDS 10.0 /* shorter than this: no line */
#define LM_STALE_S 6.0      /* a counter sample older than this is not "now" */

enum { LM_MODE_OFF = 0, LM_MODE_GPU = 1, LM_MODE_CPU = 2, LM_MODE_ALL = 3 };
int lm_parse_mode(const char *v); /* "1"/"on"/"all"/"true" -> ALL, "gpu", "cpu"; everything else (and NULL) -> OFF */

/* ---- GPU: windows of the hardware counters */
typedef struct {
    double busy; /* % of the clock cycles in which the GPU was active (0-100) */
    double mhz;  /* average clock while counted: cycles / seconds */
    int valid;
} lm_gpu_win;

lm_gpu_win lm_gpu_window(double active, double cycles, uint64_t ts_start_ns, uint64_t ts_end_ns);

typedef struct {
    double active, cycles, secs, t_mono;
    uint64_t n;
} lm_gpu_snap;

void lm_gpu_feed(double active, double cycles, double secs, double now_mono);
/* the totals so far; 0 when nothing was fed or the newest sample is older than LM_STALE_S at now_mono */
int lm_gpu_snapshot(lm_gpu_snap *s, double now_mono);
/* the window between two snapshots; invalid when no sample came in between. Cycles that did not advance = the GPU was off: busy 0 */
lm_gpu_win lm_gpu_delta(const lm_gpu_snap *prev, const lm_gpu_snap *cur);
void lm_gpu_reset(void);

/* ---- CPU: per-thread share of a core */
typedef struct {
    int tid;
    uint64_t ticks; /* utime + stime */
    char comm[16];
    int seen;
} lm_th;

typedef struct {
    lm_th th[LM_MAX_THREADS];
    int n, overflow;
    double t_last;
    int primed;      /* one scan done: shares are known from the next */
    int ok;          /* the last scan could read the process's threads */
    double hot;      /* hottest foreground thread's share of a core, % (-1: not known) */
    int hot_tid;
    char hot_name[16];
    double bg;       /* hottest background (compile, audio) thread, % */
    char bg_name[16];
} lm_thr;

/* "pid (comm) S ... utime stime ..." -> utime + stime and comm (comm may hold spaces and parentheses); 1 ok */
int lm_parse_stat(const char *line, uint64_t *ticks, char comm[16]);
int lm_is_background(const char *comm); /* compile / transcode / audio threads: not on the frame path */
/* One pass over proc_root/<pid>/task. Returns the threads read, -1 when the directory cannot be read. */
int lm_thr_scan(lm_thr *t, const char *proc_root, int pid, double now_mono, long clk_tck);

/* ---- classifier */
/* WAIT: neither side is near its limit (sync, present, streaming, a frame cap); COMPILE: the same with a compile thread busy;
 * NOT_CPU: the CPU side is known and is not the limit, the GPU is unknown; NOT_GPU: the reverse. */
enum { LM_WAIT, LM_GPU, LM_CPU, LM_BOTH, LM_COMPILE, LM_NOT_CPU, LM_NOT_GPU, LM_NCLASS };
/* -1 when both are unknown. busy: GPU busy % or <0 unknown; hot: hottest foreground thread % or <0 unknown; bg: hottest background thread % or <0 */
int lm_classify(double busy, double hot, double bg);
extern const char *const lm_class_name[LM_NCLASS];

typedef struct {
    double secs, t[LM_NCLASS];
    uint32_t ticks, busy_n, hot_n, mhz_n;
    uint32_t busy_hist[21], hot_hist[21]; /* 5 % buckets, 0..100 */
    double mhz_sum, hot_max;
    struct {
        char name[16];
        double t, max;
    } names[LM_NAMES]; /* foreground hot threads of the ticks that were CPU or BOTH */
} lm_stats;

void lm_stats_add(lm_stats *s, double dt, int cls, double busy, double mhz, double hot, const char *hot_name);
double lm_hist_median(const uint32_t *h, uint32_t n); /* % at the middle sample; -1 without samples */
/* The class with more than half of the time, else -1 */
int lm_headline(const lm_stats *s);
/* One line ("limited by: ...") into out; 0 (and out empty) when under LM_MIN_SECONDS were seen */
size_t lm_text(const lm_stats *s, char *out, size_t cap);
/* A JSON object ({"seconds": ...}) into out */
size_t lm_json(const lm_stats *s, char *out, size_t cap);

#endif
