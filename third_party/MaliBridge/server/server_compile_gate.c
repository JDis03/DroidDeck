/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A bound on how many pipeline compiles are inside the driver at once, across the whole server.
 *
 * Each app thread that creates a pipeline compiles it in the driver on its own server thread, so a
 * game that compiles on many threads at once - Unreal Engine's "compiling shaders" screen and its
 * PSO precaching (vkd3d-proton and DXVK hand the work to as many threads as there are cores), a
 * Fossilize replay - has as many Mali compilers running side by side. Each holds its own working
 * memory (tens to hundreds of MB for a large shader) and keeps a core at full clock. On a phone the
 * game already holds most of RAM, and a player reported the whole phone going down during such a
 * screen (Xiaomi 17T Pro, an Unreal game, 2026-10-28). The gate lets VKBRIDGE_COMPILE_THREADS
 * compiles in at a time (default: half the cores, at least 2, at most 4); while MemAvailable is
 * under an eighth of RAM (the server's low-memory line, server_memory.c) two, and only one under a
 * hard line (VKBRIDGE_COMPILE_LOW_MB, 900 MB) or with swap nearly used up (SwapFree under 5 %, as
 * server_memory.c's budget rule). Lead 5235: a 12 GB phone (X826B) sat at 1.3-1.7 GB free with 3-4 GB
 * of swap free through a whole LoP shader screen, under its eighth (1402 MB) and never over its sixth:
 * one slot for 13.3 min (4.5 on the Ultra), while its memory did not move with the slot count (server
 * anon 230-370 MB at four, 380-470 at one). The others wait
 * before reaching the driver, holding nothing, and the compile watchdog (server_guard.c) times only
 * the compile itself. A create that only asks the driver's cache
 * (VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) is not held back.
 *
 * Background compiles - the recipe replay's (vkb_compile_gate_try_bg) and those of a connection the client marked as our DXVK state
 * cache's replay thread (vkb_compile_gate_enter_bg, server_conn.c hello) - are compiles of pipelines the game may ask for later: they never
 * take a slot while a game compile waits, they use only spare slots (2 free, or the one where the limit is 1), and where the gate is at
 * one slot (memory low, or VKBRIDGE_COMPILE_THREADS=1) they also wait until no game compile ended in the last BG_GRACE_S: a game makes
 * its new pipelines in bursts at its draws, one create after another with a round trip between, and a background compile slipping into
 * that gap made every create of the burst wait a whole background compile (bgcompile_test: 4 state-cache threads at one slot held a
 * game's creates 261 ms each on average, 4 background compiles).
 * A background compile already in the driver is not stopped: the game's first create of a burst waits for that one at most.
 *
 * VKBRIDGE_COMPILE_THREADS=0 turns the gate off (as before: no bound). The first wait and the first
 * low-memory narrowing are logged once each; the totals go into the session report (server_report.c).
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define GATE_MAX 32
#define MEM_SAMPLE_S 0.25
#define BG_GRACE_S 0.025

static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t gate_bg_cond = PTHREAD_COND_INITIALIZER; /* background waiters (vkb_compile_gate_enter_bg) */
static int gate_limit = -1; /* -1: not read yet; 0: off */
static int gate_inside, gate_peak;
static int gate_tight;      /* low memory: 2 = narrowed to two, 1 = one at a time, 0 = the full limit */
static uint64_t gate_low_mb = 900; /* VKBRIDGE_COMPILE_LOW_MB: under it (or swap nearly used up), one at a time */
static double gate_sampled; /* last MemAvailable sample (monotonic s) */
static uint64_t gate_waits, gate_tight_waits;
static double gate_wait_s, gate_wait_max_s;
static __thread int tls_depth; /* a compile inside a compile (a layer's helper pipeline) passes */
static __thread int tls_held;  /* this thread's outermost enter holds a slot (vkb_compile_gate_drop may give it back early) */
static int gate_below;         /* leaves past zero (a double leave; logged once) */
static int gate_fg_waiting;    /* game (foreground) compiles waiting for a slot now */
static int gate_fg_inside;     /* game compiles in the driver now */
static double gate_fg_left;    /* when the last game compile gave its slot back (monotonic s) */
static uint64_t gate_bg_entries, gate_bg_waits;
static double gate_bg_wait_s;
static __thread int tls_fg;    /* the slot this thread holds is a game compile's */

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int vkb_compile_gate_default(int cores)
{
    int n = cores / 2;
    if (n < 2) n = 2;
    if (n > 4) n = 4;
    return n;
}

static void gate_env(void)
{
    const char *e = vkb_srv_env("VKBRIDGE_COMPILE_THREADS");
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    int n = vkb_compile_gate_default(cores > 0 ? (int)cores : 4);
    if (e && *e) {
        char *end = NULL;
        long v = strtol(e, &end, 10);
        if (end != e && v >= 0) n = v > GATE_MAX ? GATE_MAX : (int)v;
    }
    gate_limit = n;
    const char *lm = vkb_srv_env("VKBRIDGE_COMPILE_LOW_MB");
    if (lm && *lm) gate_low_mb = strtoull(lm, NULL, 10);
    if (n) VKB_INFO("compile gate: at most %d pipeline compiles in the driver at once (2 while memory is under an eighth of RAM, 1 under "
                    "%llu MB or with swap nearly used up; VKBRIDGE_COMPILE_THREADS, VKBRIDGE_COMPILE_LOW_MB)", n, (unsigned long long)gate_low_mb);
}

/* Under the lock: how many compiles memory allows now (gate_limit, 2 or 1). MemAvailable is read at most every MEM_SAMPLE_S.
 * Levels: 0 = the full limit; 2 = under an eighth of RAM (leave over a sixth); 1 = under min(gate_low_mb, an eighth), or under an eighth
 * with SwapFree under 5 % of SwapTotal (leave: over min(that + 256 MB, a sixth) and swap over 10 %). Never fewer slots than the old rule
 * (one under an eighth until a sixth) on any phone. */
static int cap_now(double t)
{
    if (t - gate_sampled >= MEM_SAMPLE_S) {
        gate_sampled = t;
        uint64_t avail = vkb_memavail_kb(), total = vkb_memtotal_mb() << 10;
        int level = gate_tight;
        if (avail && total) {
            uint64_t amb = avail >> 10, st = vkb_swaptotal_mb(), sf = st ? vkb_swapfree_mb() : 0;
            /* never under today's rule anywhere: the hard line at most an eighth (6 GB phones: ~700 MB, as before), left at most
             * at a sixth */
            uint64_t low = gate_low_mb < (total >> 10) / 8 ? gate_low_mb : (total >> 10) / 8;
            uint64_t back = low + 256 < (total >> 10) / 6 ? low + 256 : (total >> 10) / 6;
            int under8 = avail < total / 8;
            int swap_short = st && under8 && sf < st / 20;
            int swap_back = !st || sf > st / 10;
            if (amb < low || swap_short) level = 1;
            else if (level == 1 && (amb <= back || (under8 && !swap_back))) level = 1;
            else if (under8) level = 2;
            else if (level && avail <= total / 6) level = 2;
            else level = 0;
        } else {
            level = vkb_mem_low() ? 1 : 0;
        }
        if (level && !gate_tight)
            VKB_ONCE(VKB_LOG_WARN, "compile gate: memory is low (%llu MB free of %llu MB): %d pipeline compile(s) at a time until it recovers "
                     "(logged once)", (unsigned long long)(avail >> 10), (unsigned long long)(total >> 10), level);
        if (level == 1 && gate_tight != 1)
            VKB_ONCE(VKB_LOG_WARN, "compile gate: memory is very low (%llu MB free, under %llu MB or swap nearly used up): one pipeline compile "
                     "at a time (logged once)", (unsigned long long)(avail >> 10), (unsigned long long)gate_low_mb);
        gate_tight = level;
    }
    if (!gate_tight) return gate_limit;
    return gate_tight < gate_limit ? gate_tight : gate_limit;
}

int vkb_compile_gate_enter(VkPipelineCreateFlags flags)
{
    if (tls_depth++ > 0) return 0;
    if (flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) return 0;
    pthread_mutex_lock(&gate_lock);
    if (gate_limit < 0) gate_env();
    if (gate_limit == 0) {
        pthread_mutex_unlock(&gate_lock);
        return 0;
    }
    double t0 = now_s(), t = t0;
    int waited = 0;
    for (;;) {
        int limit = cap_now(t);
        if (gate_inside < limit) break;
        if (!waited) {
            waited = 1;
            gate_fg_waiting++;
            gate_waits++;
            if (gate_tight) gate_tight_waits++;
            VKB_ONCE(VKB_LOG_INFO, "compile gate: a pipeline compile waits for a free slot (%d in the driver; logged once)", gate_inside);
        }
        /* wake now and then to look at memory again: a slot can also open by memory recovering */
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_nsec += 100 * 1000 * 1000;
        if (dl.tv_nsec >= 1000000000) {
            dl.tv_sec++;
            dl.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&gate_cond, &gate_lock, &dl);
        t = now_s();
    }
    if (waited) gate_fg_waiting--;
    gate_inside++;
    gate_fg_inside++;
    tls_held = 1;
    tls_fg = 1;
    if (gate_inside > gate_peak) gate_peak = gate_inside;
    if (waited) {
        double w = t - t0;
        gate_wait_s += w;
        if (w > gate_wait_max_s) gate_wait_max_s = w;
    }
    pthread_mutex_unlock(&gate_lock);
    if (__builtin_expect(vkb_pcache_lazy_making, 0)) { /* host tests ( LAZYGATE): a lazy make that took a slot imitates a compile in it */
        const char *h = getenv("VKBRIDGE_TEST_GATE_HOLD_MS");
        if (h && *h) usleep((useconds_t)atoi(h) * 1000);
    }
    return 1;
}

/* a recipe replay's compile (server_recipe_layer.c) enters only with 2 slots free (1 where the limit is 1) and never while
 * memory is low (the gate is down to one slot then: the game's own compile must never wait for a background one); it never
 * waits here (its caller pauses and asks again). */
int vkb_compile_gate_try_bg(void)
{
    pthread_mutex_lock(&gate_lock);
    if (gate_limit < 0) gate_env();
    if (gate_limit == 0) {
        pthread_mutex_unlock(&gate_lock);
        tls_depth++;
        return 0;
    }
    int need = gate_limit >= 2 ? 2 : 1;
    double t = now_s();
    if (cap_now(t) < gate_limit || gate_limit - gate_inside < need || gate_fg_waiting || (gate_limit == 1 && t - gate_fg_left < BG_GRACE_S)) {
        pthread_mutex_unlock(&gate_lock);
        return -1;
    }
    gate_inside++;
    gate_bg_entries++;
    tls_depth++;
    tls_held = 1;
    tls_fg = 0;
    if (gate_inside > gate_peak) gate_peak = gate_inside;
    pthread_mutex_unlock(&gate_lock);
    return 1;
}

/* A background create on its own app thread (the DXVK state cache's replay, server_conn.c hello): a synchronous call, so it waits here
 * instead of failing, until no game compile waits and a spare slot is free (2, or 1 where the limit is 1), and where the gate is at one
 * slot until BG_GRACE_S after the game's last compile; memory low: only with nothing in the driver. 1 a slot taken, 0 none (nested, a
 * cache-only create, the gate off): vkb_compile_gate_leave(r) after either way. */
int vkb_compile_gate_enter_bg(VkPipelineCreateFlags flags)
{
    if (tls_depth++ > 0) return 0;
    if (flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) return 0;
    pthread_mutex_lock(&gate_lock);
    if (gate_limit < 0) gate_env();
    if (gate_limit == 0) {
        pthread_mutex_unlock(&gate_lock);
        return 0;
    }
    double t0 = now_s(), t = t0;
    int waited = 0;
    for (;;) {
        int limit = cap_now(t);
        int need = limit >= 2 ? 2 : 1;
        double grace = limit == 1 ? BG_GRACE_S - (t - gate_fg_left) : 0;
        if (!gate_fg_waiting && limit - gate_inside >= need && grace <= 0) break;
        if (!waited) {
            waited = 1;
            gate_bg_waits++;
            VKB_ONCE(VKB_LOG_INFO, "compile gate: a background compile (the DXVK state cache's) waits: game compiles go first, and at one slot it "
                                   "waits %.0f ms after the game's last one (logged once)", BG_GRACE_S * 1000.0);
        }
        long ns = grace > 0 && grace < 0.1 ? (long)(grace * 1e9) + 1000000 : 100 * 1000 * 1000;
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_nsec += ns;
        while (dl.tv_nsec >= 1000000000) {
            dl.tv_sec++;
            dl.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&gate_bg_cond, &gate_lock, &dl);
        t = now_s();
    }
    gate_inside++;
    gate_bg_entries++;
    tls_held = 1;
    tls_fg = 0;
    if (gate_inside > gate_peak) gate_peak = gate_inside;
    if (waited) gate_bg_wait_s += t - t0;
    pthread_mutex_unlock(&gate_lock);
    return 1;
}

void vkb_compile_gate_bg_stats(uint64_t *entries, uint64_t *waits, double *wait_s)
{
    pthread_mutex_lock(&gate_lock);
    if (entries) *entries = gate_bg_entries;
    if (waits) *waits = gate_bg_waits;
    if (wait_s) *wait_s = gate_bg_wait_s;
    pthread_mutex_unlock(&gate_lock);
}

static void gate_give_back(void)
{
    pthread_mutex_lock(&gate_lock);
    if (--gate_inside < 0) {
        gate_inside = 0;
        if (!gate_below++) VKB_ERR("compile gate: its count went below 0 (a slot given back twice); held at 0");
    }
    if (tls_fg) {
        tls_fg = 0;
        if (gate_fg_inside > 0) gate_fg_inside--;
        gate_fg_left = now_s();
    }
    /* a game compile waiting gets the slot as before (one woken); background waiters look again only when none waits (their own
     * condition: a signal must never be spent on a waiter that goes back to sleep) */
    if (gate_fg_waiting) pthread_cond_signal(&gate_cond);
    else pthread_cond_broadcast(&gate_bg_cond);
    pthread_mutex_unlock(&gate_lock);
}

void vkb_compile_gate_leave(int took)
{
    tls_depth--;
    if (!took || !tls_held) return; /* not held, or given back early (vkb_compile_gate_drop) */
    tls_held = 0;
    gate_give_back();
}

/* The calling thread's slot given back now, before its create ends: a create the compile watchdog interrupted (or a listed
 * suspect's) goes on to fallbacks and the compute stand-in, work that must never keep the slot (the G720 tablet, RE Village: three
 * callers stuck behind a compile stopped in the driver kept 3 of the 4 slots and the game's next creates waited for good).
 * Its vkb_compile_gate_leave then gives nothing back. 1 if a slot was given back. */
int vkb_compile_gate_drop(void)
{
    if (!tls_held) return 0;
    tls_held = 0;
    gate_give_back();
    return 1;
}

/* LAZYGATE (): a LAZYPIPE first-bind make of a key the pipeline cache holds (server_lazypipe.c make) is a find, not a
 * compile: it passes the gate (on: 1 before the make, 0 after), as a nested create does, instead of queueing behind real compiles
 * (Lies of P, X826B at low memory, gate at one slot: 8 such finds waited 100-700 ms behind 13 new compiles, p85 L1 08:01:00). */
static uint64_t gate_passed;
void vkb_compile_gate_pass(int on)
{
    if (on) tls_depth++, __atomic_add_fetch(&gate_passed, 1, __ATOMIC_RELAXED);
    else tls_depth--;
}
uint64_t vkb_compile_gate_passed(void) { return __atomic_load_n(&gate_passed, __ATOMIC_RELAXED); }

int vkb_compile_gate_inside(void)
{
    pthread_mutex_lock(&gate_lock);
    int n = gate_inside;
    pthread_mutex_unlock(&gate_lock);
    return n;
}

void vkb_compile_gate_stats(int *limit, int *peak, uint64_t *waits, uint64_t *tight_waits, double *wait_s, double *wait_max_s)
{
    pthread_mutex_lock(&gate_lock);
    if (limit) *limit = gate_limit < 0 ? 0 : gate_limit;
    if (peak) *peak = gate_peak;
    if (waits) *waits = gate_waits;
    if (tight_waits) *tight_waits = gate_tight_waits;
    if (wait_s) *wait_s = gate_wait_s;
    if (wait_max_s) *wait_max_s = gate_wait_max_s;
    pthread_mutex_unlock(&gate_lock);
}
