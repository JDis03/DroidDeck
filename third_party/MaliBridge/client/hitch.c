/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The client's half of the per-hitch line (server/server_hitch.c has the line and the rest).
 * VKBRIDGE_HITCH_MS=<ms> in the guest's environment, else the server's value (vkbQueryServer's
 * hitch_ms: the game's preset, <cache dir>/env, the server's environment; 100 when nothing is set,
 * VKBRIDGE_HITCH_MS=0 turns it off). On by default since 2026-11-04: a player's log then names what
 * the long frames spent their time on without anyone setting a switch.
 *
 * On: each present is timed against the one before (one clock read per present), and the process's
 * round trips are timed (two clock reads each, conn.c, shared with VKBRIDGE_WAIT_STATS) into three
 * sums - the app's waits (vkWaitForFences, vkWaitSemaphores, vkQueueWaitIdle, vkDeviceWaitIdle),
 * the swapchain's own waits (the frame's fence in wsi.c, a free image at acquire) and every other
 * round trip - each with its longest and the thread that made it. A frame longer than the threshold
 * goes to the server as vkbHitch (no reply, in the asynchronous queue), with its window; the sums
 * start again at every present. About once a second the frames since the last such message go to
 * the server too (VKB_HITCH_K_WINDOW: how many, the longest, how many over the threshold, the
 * window's waits), for its per-second frames line. Off, a round trip and a present cost one load of
 * vkb_hitch_active each.
 *
 * The threads of a long frame (VKB_HITCH_K_THREADS, the server's "hitch threads:" line): a thread of its own (vkb-hitchsamp)
 * sleeps until the current frame would pass the threshold; when that frame is still running then, it reads every thread's
 * /proc/self/task/<tid>/{stat,schedstat} (and wchan when asleep) every SAMPLE_MS until the present, and sends what each did
 * over that time: on a core, waiting for one, asleep (in what), in uninterruptible sleep (the disk), major page faults. So a
 * hitch outside the bridge (cause=other/outside) names the game's thread and how it was held. Cost: one wakeup per threshold
 * of frames (none per present beyond two stores); the reads only while a frame is already over the threshold (every SAMPLE_MS
 * for its first 2 s, then every 2 s: a load or a quit is not a hitch), and none once the server's per-process budget of lines
 * is spent (VKB_HITCH_TH_LINES + 1 windows sent: it drops the rest).
 */
#define _GNU_SOURCE
#include "vkb_client.h"
#include "vkb_proto.h"

#include "../server/server_cpuprof.h" /* header only: the schedstat parser and wait classes, shared with server_perf.c */

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

int vkb_hitch_active;
__thread int vkb_hitch_in_present;

static uint32_t threshold_ms;
static int decided; /* the guest's environment read */
static int env_set; /* ... and it said something (the server's value is then ignored) */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; /* the present state and the longest waits */
static uint64_t t_prev, t_start, frames;
static vkb_hitch_wait acc[VKB_HITCH_W_COUNT];
static int enable_sent;
/* the window since the last VKB_HITCH_K_WINDOW message (under lock) */
#define WINDOW_NS 1000000000ull
static uint64_t win_t0, win_worst;
static uint32_t win_frames, win_over;
static vkb_hitch_wait win[VKB_HITCH_W_COUNT];
/* the window's frame times (server_perf.c: its p50/p90 and repeated frames): 0.25 ms bins to 100 ms, longer ones
 * by value (the rest of them, past WH_LONG, as 100 ms) */
#define WH_BIN_US 250u
#define WH_BINS 400u
#define WH_LONG 64u
static uint16_t win_hist[WH_BINS];
static uint32_t win_long[WH_LONG], win_nlong, win_long_lost;
static uint64_t prt_ns; /* the swapchain's waits that were round trips, this window (atomic) */
static uint32_t prt_n;

uint64_t vkb_hitch_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void decide_env(void)
{
    if (__atomic_load_n(&decided, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&lock);
    if (!decided) {
        const char *e = getenv("VKBRIDGE_HITCH_MS");
        if (e && *e) {
            char *end;
            unsigned long v = strtoul(e, &end, 10);
            if (*end || *e == '-') {
                VKB_WARN("VKBRIDGE_HITCH_MS=%.40s is not a number of milliseconds; not applied", e);
            } else {
                env_set = 1;
                threshold_ms = v > 60000 ? 60000 : (uint32_t)v;
            }
        }
        __atomic_store_n(&decided, 1, __ATOMIC_RELEASE);
        if (threshold_ms) __atomic_store_n(&vkb_hitch_active, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&lock);
}

/* ------------------------------------------------------------------ the threads of a long frame */

#define SAMPLE_MS 20u
#define TS_MAX 256
#define TS_LONGEST_NS 10000000000ull /* a frame sampled at most this long (a load screen) */
/* past this much of one frame (a load or a quit: no present, not a hitch) the threads are read only every SPARSE_NS, the present
 * still looked for every SPARSE_TICK_MS ( 12-11: RE3's 13 s quit on the X820 had vkb-hitchsamp at 27-31 % of a core, reading
 * 53 threads every 20 ms until the 10 s cap) */
#define DENSE_NS 2000000000ull
#define SPARSE_NS 2000000000ull
#define SPARSE_TICK_MS 50u
static uint64_t s_start, s_frame; /* atomic: the current frame's start (the last present) and the presents before it */
static int s_started;

typedef struct ts_acc {
    int tid;
    char name[16];
    uint64_t run0, rq0, maj0, run1, rq1, maj1;
    uint16_t run, sleep, disk;
    uint16_t wc[CPUPROF_WC_COUNT];
    int seen;
} ts_acc;

static int read_small(const char *path, char *b, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t r = read(fd, b, n - 1);
    close(fd);
    if (r <= 0) return 0;
    b[r] = 0;
    return 1;
}

/* One pass over the process's threads (not the sampler's own) into a[] (*na of them); first: the start values. */
static void sample_tasks(ts_acc *a, int *na, int first, int self_tid, long tick_ns)
{
    DIR *d = opendir("/proc/self/task");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        int tid = atoi(e->d_name);
        if (tid == self_tid) continue;
        char p[64], b[512], sb[128];
        snprintf(p, sizeof(p), "/proc/self/task/%d/stat", tid);
        if (!read_small(p, b, sizeof(b))) continue;
        char *l = strchr(b, '('), *r = strrchr(b, ')');
        if (!l || !r || r <= l || r[1] != ' ') continue;
        char st = r[2];
        /* after ") ": field 3 state, ... 12 majflt, 14 utime, 15 stime */
        unsigned long long f[16] = {0};
        char *q = r + 2;
        for (int i = 3; i <= 15 && *q; i++) {
            f[i] = strtoull(q, &q, 10);
            if (i == 3) f[i] = 0; /* the state letter */
            while (*q == ' ') q++;
            if (i == 3) { /* skip the letter */
            }
        }
        /* the state is a letter: re-parse the numbers from just after it */
        q = r + 3;
        for (int i = 4; i <= 15 && *q; i++) f[i] = strtoull(q, &q, 10);
        uint64_t run, rq = 0;
        cpuprof_sched sc;
        snprintf(p, sizeof(p), "/proc/self/task/%d/schedstat", tid);
        if (read_small(p, sb, sizeof(sb)) && cpuprof_parse_schedstat(sb, &sc)) run = sc.run_ns, rq = sc.wait_ns;
        else run = (f[14] + f[15]) * (uint64_t)tick_ns; /* no schedstat in this kernel: the clock ticks */
        ts_acc *t = NULL;
        for (int i = 0; i < *na && !t; i++)
            if (a[i].tid == tid) t = &a[i];
        if (!t) {
            if (*na >= TS_MAX) continue;
            t = &a[(*na)++];
            memset(t, 0, sizeof(*t));
            t->tid = tid;
            size_t nl = (size_t)(r - l - 1);
            memcpy(t->name, l + 1, nl > 15 ? 15 : nl);
            t->run0 = run, t->rq0 = rq, t->maj0 = f[12];
            if (!first) t->seen = 1; /* a thread started during the frame: from its first sample */
        }
        t->run1 = run, t->rq1 = rq, t->maj1 = f[12];
        if (first) continue;
        if (st == 'R') t->run++;
        else if (st == 'D') t->disk++;
        else {
            t->sleep++;
            snprintf(p, sizeof(p), "/proc/self/task/%d/wchan", tid);
            int wc = read_small(p, sb, sizeof(sb)) ? cpuprof_wchan_class(sb) : CPUPROF_WC_NONE;
            if (wc > CPUPROF_WC_NONE && wc < CPUPROF_WC_COUNT) t->wc[wc]++;
        }
    }
    closedir(d);
}

static void send_msg(const vkb_hitch_msg *m);

/* the process's read_bytes (/proc/self/io: what it read from storage, not the page cache); 0 when not readable */
static int read_bytes(uint64_t *v)
{
    char b[512];
    int fd = open("/proc/self/io", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    const char *r = strstr(b, "\nread_bytes: ");
    if (!r) return 0;
    *v = strtoull(r + 13, NULL, 10);
    return 1;
}

static uint32_t th_sent;      /* windows sent (the sampler thread only) */
static uint32_t th_long_sent; /* ... of them after the budget, for frames of VKB_HITCH_TH_LONG_MS and longer */

static void *sampler(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "vkb-hitchsamp", 0, 0, 0);
    int self = (int)syscall(SYS_gettid);
    long hz = sysconf(_SC_CLK_TCK);
    long tick_ns = hz > 0 ? 1000000000L / hz : 10000000L;
    ts_acc *a = calloc(TS_MAX, sizeof(*a));
    if (!a) return NULL;
    uint64_t done_st = 0; /* the frame (by its start) last sampled: one window per frame */
    for (;;) {
        uint64_t st = __atomic_load_n(&s_start, __ATOMIC_ACQUIRE), fr = __atomic_load_n(&s_frame, __ATOMIC_ACQUIRE);
        uint32_t thr = __atomic_load_n(&threshold_ms, __ATOMIC_RELAXED);
        struct timespec ts;
        /* a process that stopped presenting (a launcher, a wait screen): after its one window (at most TS_LONGEST_NS)
         * wait for the next present, instead of sampling every SAMPLE_MS again (11-21: 15-20 % of a core) */
        int late = th_sent > VKB_HITCH_TH_LINES; /* the server's budget of lines is spent: from now only frames of 1 s and longer */
        if (late && th_long_sent > VKB_HITCH_TH_LONG_LINES) { /* ... and theirs too (its "the rest not" line came with the last window):
                                             * more windows are dropped there, so no more /proc reads (a save load of long frames: 21 % of a core) */
            ts.tv_sec = 1, ts.tv_nsec = 0;
            nanosleep(&ts, NULL);
            continue;
        }
        if (!st || !thr || st == done_st) {
            ts.tv_sec = 0, ts.tv_nsec = 50000000;
            nanosleep(&ts, NULL);
            continue;
        }
        if (late && thr < VKB_HITCH_TH_LONG_MS) thr = VKB_HITCH_TH_LONG_MS; /* one wakeup a frame, no /proc read unless it reaches 1 s */
        uint64_t due = st + (uint64_t)thr * 1000000ull;
        ts.tv_sec = (time_t)(due / 1000000000ull), ts.tv_nsec = (long)(due % 1000000000ull);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        if (__atomic_load_n(&s_frame, __ATOMIC_ACQUIRE) != fr) continue; /* it ended in time */
        int na = 0;
        uint64_t t0 = vkb_hitch_now(), rb0 = 0, rb1 = 0;
        int io = read_bytes(&rb0);
        sample_tasks(a, &na, 1, self, tick_ns);
        uint32_t ns = 0;
        uint64_t last_sample = t0;
        do {
            uint64_t now = vkb_hitch_now();
            int dense = now - t0 < DENSE_NS;
            ts.tv_sec = 0, ts.tv_nsec = (long)(dense ? SAMPLE_MS : SPARSE_TICK_MS) * 1000000L;
            nanosleep(&ts, NULL);
            now = vkb_hitch_now();
            if (dense || now - last_sample >= SPARSE_NS) { /* past DENSE_NS: one read every SPARSE_NS, the present still seen on time */
                sample_tasks(a, &na, 0, self, tick_ns);
                ns++;
                last_sample = now;
            }
        } while (__atomic_load_n(&s_frame, __ATOMIC_ACQUIRE) == fr && vkb_hitch_now() - t0 < TS_LONGEST_NS);
        vkb_hitch_msg m;
        memset(&m, 0, sizeof(m));
        m.kind = VKB_HITCH_K_THREADS;
        m.frame = fr + 1; /* the number its present gets (vkb_hitch_present) */
        m.threshold_ms = thr;
        m.th_ms = (uint32_t)((vkb_hitch_now() - t0) / 1000000ull);
        m.th_samples = (uint16_t)(ns > 65535 ? 65535 : ns);
        m.th_threads = (uint16_t)na;
        uint64_t all = 0, maj = 0;
        int top[4] = {-1, -1, -1, -1};
        for (int i = 0; i < na; i++) {
            uint64_t ran = a[i].run1 - a[i].run0;
            all += ran, maj += a[i].maj1 - a[i].maj0;
            for (int k = 0; k < 3; k++) /* the three that ran longest */
                if (top[k] < 0 || ran > a[top[k]].run1 - a[top[k]].run0) {
                    for (int j = 2; j > k; j--) top[j] = top[j - 1];
                    top[k] = i;
                    break;
                }
        }
        int mf = -1; /* ... and the one with the most major faults, if not among them */
        for (int i = 0; i < na; i++)
            if (a[i].maj1 > a[i].maj0 && (mf < 0 || a[i].maj1 - a[i].maj0 > a[mf].maj1 - a[mf].maj0)) mf = i;
        if (mf >= 0 && mf != top[0] && mf != top[1] && mf != top[2]) top[3] = mf;
        io = io && read_bytes(&rb1);
        m.th_io = io ? 1 : 2;
        m.th_read_kb = io && rb1 > rb0 ? (uint32_t)((rb1 - rb0) >> 10 > 0xffffffffull ? 0xffffffffull : (rb1 - rb0) >> 10) : 0;
        m.th_ran_ms = (uint32_t)(all / 1000000ull);
        m.th_majflt = (uint32_t)maj;
        for (int k = 0; k < 4; k++) {
            if (top[k] < 0) continue;
            ts_acc *t = &a[top[k]];
            memcpy(m.th[k].name, t->name, sizeof(m.th[k].name));
            m.th[k].tid = t->tid;
            m.th[k].ran_ms = (uint32_t)((t->run1 - t->run0) / 1000000ull);
            m.th[k].rq_ms = (uint32_t)((t->rq1 - t->rq0) / 1000000ull);
            m.th[k].majflt = (uint32_t)(t->maj1 - t->maj0);
            m.th[k].run = t->run, m.th[k].sleep = t->sleep, m.th[k].disk = t->disk;
            int best = 0;
            for (int w = 1; w < CPUPROF_WC_COUNT; w++)
                if (t->wc[w] > t->wc[best]) best = w;
            m.th[k].wc = (uint16_t)(t->wc[best] ? best : 0);
        }
        send_msg(&m);
        if (late) th_long_sent++;
        else th_sent++;
        done_st = st;
    }
    return NULL;
}

/* What the server said at vkbQueryServer (physdev.c); the guest's environment wins. */
void vkb_hitch_server_ms(uint32_t ms)
{
    decide_env();
    if (env_set || !ms) return;
    pthread_mutex_lock(&lock);
    if (!threshold_ms) threshold_ms = ms > 60000 ? 60000 : ms;
    pthread_mutex_unlock(&lock);
    __atomic_store_n(&vkb_hitch_active, 1, __ATOMIC_RELEASE);
}

void vkb_hitch_waited(int kind, uint32_t cmd, uint64_t ns)
{
    vkb_hitch_wait *a = &acc[kind];
    __atomic_add_fetch(&a->ns, ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&a->n, 1, __ATOMIC_RELAXED);
    if (ns <= __atomic_load_n(&a->max_ns, __ATOMIC_RELAXED)) return;
    /* the thread's name, read again every 256 frames (a syscall: not at each new longest) */
    static __thread char name[16];
    static __thread uint64_t name_frame;
    uint64_t f = __atomic_load_n(&frames, __ATOMIC_RELAXED);
    if (!name[0] || f - name_frame >= 256) {
        prctl(PR_GET_NAME, name, 0, 0, 0);
        name[sizeof(name) - 1] = 0;
        name_frame = f;
    }
    pthread_mutex_lock(&lock);
    if (ns > a->max_ns) {
        __atomic_store_n(&a->max_ns, ns, __ATOMIC_RELAXED);
        a->max_cmd = cmd;
        memcpy(a->max_thread, name, sizeof(a->max_thread));
        a->max_thread[sizeof(a->max_thread) - 1] = 0;
    }
    pthread_mutex_unlock(&lock);
}

/* A round trip of cmd that took ns (conn.c). */
void vkb_hitch_rt(uint32_t cmd, uint64_t ns)
{
    int kind = VKB_HITCH_W_RT;
    if (cmd == VKB_CMD_vkWaitForFences || cmd == VKB_CMD_vkWaitSemaphores || cmd == VKB_CMD_vkQueueWaitIdle || cmd == VKB_CMD_vkDeviceWaitIdle)
        kind = vkb_hitch_in_present ? VKB_HITCH_W_PRESENT : VKB_HITCH_W_APP;
    if (kind == VKB_HITCH_W_PRESENT) {
        __atomic_add_fetch(&prt_ns, ns, __ATOMIC_RELAXED);
        __atomic_add_fetch(&prt_n, 1, __ATOMIC_RELAXED);
    }
    vkb_hitch_waited(kind, cmd, ns);
}

static void send_msg(const vkb_hitch_msg *m)
{
    vkb_call c;
    vkb_call_begin(&c, VKB_CMD_vkbHitch, 0);
    vkb_enc_raw(&c.e, m, sizeof(*m));
    vkb_call_exec_async(&c);
}

/* The frame's sums into the window's (under lock). */
static void window_add(void)
{
    for (int i = 0; i < VKB_HITCH_W_COUNT; i++) {
        win[i].ns += __atomic_load_n(&acc[i].ns, __ATOMIC_RELAXED);
        win[i].n += __atomic_load_n(&acc[i].n, __ATOMIC_RELAXED);
        if (acc[i].max_ns > win[i].max_ns) {
            win[i].max_ns = acc[i].max_ns;
            win[i].max_cmd = acc[i].max_cmd;
            memcpy(win[i].max_thread, acc[i].max_thread, sizeof(win[i].max_thread));
        }
    }
}

/* A frame's time into the window's distribution (under lock). */
static void hist_add(uint64_t ft_ns)
{
    uint64_t b = ft_ns / (WH_BIN_US * 1000ull);
    if (b < WH_BINS) win_hist[b]++;
    else if (win_nlong < WH_LONG) win_long[win_nlong++] = ft_ns / 1000 > UINT32_MAX ? UINT32_MAX : (uint32_t)(ft_ns / 1000);
    else win_long_lost++;
}

/* The window's frame times at 50 and 90 % (us, a bin's middle) and its repeated frames: each frame over 1.5x the
 * median counts round(frame / median) - 1 refreshes on which the picture before stayed; then the window starts
 * again (under lock). */
static void hist_take(uint32_t *p50, uint32_t *p90, uint32_t *repeats)
{
    uint64_t n = win_nlong + win_long_lost;
    for (uint32_t i = 0; i < WH_BINS; i++) n += win_hist[i];
    *p50 = *p90 = *repeats = 0;
    for (uint32_t i = 1; i < win_nlong; i++) /* a few long frames: insertion sort */
        for (uint32_t j = i; j > 0 && win_long[j - 1] > win_long[j]; j--) {
            uint32_t t = win_long[j];
            win_long[j] = win_long[j - 1], win_long[j - 1] = t;
        }
    if (n) {
        uint64_t want50 = n / 2, want90 = n * 9 / 10, acc = 0;
        int got50 = 0, got90 = 0;
        for (uint32_t i = 0; i < WH_BINS && !got90; i++) {
            acc += win_hist[i];
            uint32_t mid = i * WH_BIN_US + WH_BIN_US / 2;
            if (!got50 && acc > want50) *p50 = mid, got50 = 1;
            if (acc > want90) *p90 = mid, got90 = 1;
        }
        for (uint32_t i = 0; i < win_nlong && !got90; i++) {
            acc++;
            if (!got50 && acc > want50) *p50 = win_long[i], got50 = 1;
            if (acc > want90) *p90 = win_long[i], got90 = 1;
        }
        if (!got50) *p50 = WH_BINS * WH_BIN_US;
        if (!got90) *p90 = WH_BINS * WH_BIN_US;
        double med = *p50, rep = 0;
        for (uint32_t i = 0; i < WH_BINS; i++) {
            double mid = i * WH_BIN_US + WH_BIN_US / 2.0;
            if (win_hist[i] && mid > 1.5 * med) rep += win_hist[i] * (double)(long)(mid / med + 0.5 - 1);
        }
        for (uint32_t i = 0; i < win_nlong; i++)
            if (win_long[i] > 1.5 * med) rep += (double)(long)(win_long[i] / med + 0.5 - 1);
        if (win_long_lost) rep += win_long_lost * (double)(long)(WH_BINS * WH_BIN_US / med + 0.5 - 1);
        *repeats = rep > UINT32_MAX ? UINT32_MAX : (uint32_t)rep;
    }
    memset(win_hist, 0, sizeof(win_hist));
    win_nlong = win_long_lost = 0;
}

/* At each vkQueuePresentKHR, before anything of it runs (wsi.c). */
void vkb_hitch_present(void)
{
    decide_env();
    if (!__atomic_load_n(&vkb_hitch_active, __ATOMIC_ACQUIRE)) return;
    uint64_t now = vkb_hitch_now();
    vkb_hitch_msg m, wm;
    int send = 0, send_win = 0;
    pthread_mutex_lock(&lock);
    if (!enable_sent) {
        /* the server keeps what it does for this process from now on (if it did not already) */
        enable_sent = 1;
        memset(&m, 0, sizeof(m));
        m.threshold_ms = threshold_ms;
        VKB_INFO("hitch attribution: frames over %u ms are reported to the server, whose log names what they spent their time on",
                 threshold_ms);
        if (!s_started) {
            pthread_t th;
            pthread_attr_t at;
            pthread_attr_init(&at);
            pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            s_started = !pthread_create(&th, &at, sampler, NULL);
            pthread_attr_destroy(&at);
        }
        pthread_mutex_unlock(&lock);
        send_msg(&m);
        pthread_mutex_lock(&lock);
    }
    __atomic_store_n(&frames, frames + 1, __ATOMIC_RELAXED); /* read without the lock in vkb_hitch_waited */
    uint64_t ft = t_start ? now - t_start : 0;
    if (t_start && ft >= (uint64_t)threshold_ms * 1000000ull) {
        memset(&m, 0, sizeof(m));
        m.frame = frames;
        m.t_prev = t_prev;
        m.t_start = t_start;
        m.t_end = now;
        m.threshold_ms = threshold_ms;
        for (int i = 0; i < VKB_HITCH_W_COUNT; i++) {
            m.w[i].ns = __atomic_load_n(&acc[i].ns, __ATOMIC_RELAXED);
            m.w[i].n = __atomic_load_n(&acc[i].n, __ATOMIC_RELAXED);
            m.w[i].max_ns = acc[i].max_ns;
            m.w[i].max_cmd = acc[i].max_cmd;
            memcpy(m.w[i].max_thread, acc[i].max_thread, sizeof(m.w[i].max_thread));
        }
        send = 1;
    }
    if (t_start) {
        /* the window: from the first frame's start (the present before it) to this present */
        if (!win_t0) win_t0 = t_start;
        window_add();
        win_frames++;
        hist_add(ft);
        win_over += ft >= (uint64_t)threshold_ms * 1000000ull;
        if (ft > win_worst) win_worst = ft;
        if (now - win_t0 >= WINDOW_NS) {
            memset(&wm, 0, sizeof(wm));
            wm.kind = VKB_HITCH_K_WINDOW;
            wm.t_start = win_t0;
            wm.t_end = now;
            wm.threshold_ms = threshold_ms;
            wm.frames = win_frames;
            wm.worst_ns = win_worst;
            wm.over = win_over;
            memcpy(wm.w, win, sizeof(wm.w));
            hist_take(&wm.ft_p50_us, &wm.ft_p90_us, &wm.repeats);
            wm.present_rt_ns = __atomic_exchange_n(&prt_ns, 0, __ATOMIC_RELAXED);
            wm.present_rt_n = __atomic_exchange_n(&prt_n, 0, __ATOMIC_RELAXED);
            memset(win, 0, sizeof(win));
            win_t0 = now, win_frames = win_over = 0, win_worst = 0;
            send_win = 1;
        }
    }
    for (int i = 0; i < VKB_HITCH_W_COUNT; i++) {
        __atomic_store_n(&acc[i].ns, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&acc[i].n, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&acc[i].max_ns, 0, __ATOMIC_RELAXED);
        acc[i].max_thread[0] = 0;
    }
    t_prev = t_start;
    t_start = now;
    __atomic_store_n(&s_frame, frames, __ATOMIC_RELEASE); /* the sampler: a new frame from now */
    __atomic_store_n(&s_start, now, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&lock);
    if (send) send_msg(&m);       /* the frame's line first: the window's line counts it */
    if (send_win) send_msg(&wm);
}
