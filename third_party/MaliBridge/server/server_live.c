/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * Live switches: a whitelisted set of server switches re-read from <cache dir>/live while the server runs, so one game
 * launch can A/B arms (ABAB) with no restart: same save spot, same thermal state, same caches between arms. Each change
 * is logged with the time ("live switch: KEY old -> new at HH:MM:SS.mmm"), so a log is cut into arms at those lines.
 *
 * The file: KEY=VALUE lines, # comments. A thread stat()s it every 250 ms and re-reads it when its mtime or size changes.
 * Only keys on the whitelist below are taken; any other key is said once as "not live" and ignored. A key is whitelisted
 * only when its code reads it at each use (not once at device creation) and a flip between two uses is valid whatever
 * the timing (each use stands alone). While a key is in the file its value beats every other source; a line removed
 * gives the key back to them (logged as "-> (unset)"). Cost unused: one stat() every 250 ms on its own thread; per use
 * one atomic load.. VKBRIDGE_LIVE=0 (environment): no thread, no file read.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *const live_names[VKB_LIVE_COUNT] = {
    [VKB_LIVE_PVSUSP_BARRIER] = "VKBRIDGE_PVSUSP_BARRIER",
    [VKB_LIVE_PVSUSP_STORE_NONE] = "VKBRIDGE_PVSUSP_STORE_NONE",
    /* arm B (server_conn.c): taken once at each recording's replay start, so a command buffer is wholly one arm; any value between two
     * recordings is valid (a global barrier outside any pass, or none: what builds without arm B do) */
    [VKB_LIVE_DISPATCH_BARRIER] = "VKBRIDGE_DISPATCH_BARRIER",
    /* WIDEN_CC (server_conn.c): taken at each recording's replay start, like arm B */
    [VKB_LIVE_WIDEN_CC] = "VKBRIDGE_WIDEN_CC",
    /* noattach (server_noattach.c): taken at each secondary-contents vkCmdBeginRendering, kept by that rendering to its end, so a
     * rendering is wholly one arm; either value is valid for any rendering */
    [VKB_LIVE_NOATTACH_SECONDARY] = "VKBRIDGE_NOATTACH_SECONDARY",
};
static const char *const lives_names[VKB_LIVES_COUNT] = {
    /* arm B mode 3's hash list (server_dishash.c): taken with the mode, at each recording's start */
    [VKB_LIVES_DISPATCH_BARRIER_HASHES] = "VKBRIDGE_DISPATCH_BARRIER_HASHES",
};
static const char *lives_val[VKB_LIVES_COUNT]; /* the file's text (never freed: readers keep the pointer), NULL: not in it */
/* -1: not in the file; else the value (integers; anything else counts as 1, "0" as 0) */
static int live_val[VKB_LIVE_COUNT] = {[0 ... VKB_LIVE_COUNT - 1] = -1};
static uint64_t flips;

int vkb_live_get(int key, int dflt)
{
    if (key < 0 || key >= VKB_LIVE_COUNT) return dflt;
    int v = __atomic_load_n(&live_val[key], __ATOMIC_RELAXED);
    return v < 0 ? dflt : v;
}

const char *vkb_live_str(int key)
{
    if (key < 0 || key >= VKB_LIVES_COUNT) return NULL;
    return __atomic_load_n(&lives_val[key], __ATOMIC_ACQUIRE);
}

uint64_t vkb_live_flips(void) { return __atomic_load_n(&flips, __ATOMIC_RELAXED); }

static void stamp(char *out, size_t cap)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    snprintf(out, cap, "%02d:%02d:%02d.%03ld", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000);
}

static int parse_val(const char *s)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (end != s && !*end) return v < 0 ? 0 : v > 1000000 ? 1000000 : (int)v;
    return strcmp(s, "0") != 0;
}

/* refused keys said once each (a small set: names hashed into 64 bits) */
static uint64_t refused_seen;

static void apply_file(const char *path)
{
    int seen[VKB_LIVE_COUNT] = {0}, nv[VKB_LIVE_COUNT];
    char *sv[VKB_LIVES_COUNT] = {0};
    FILE *f = fopen(path, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '#' || !*p || *p == '\n') continue;
            p[strcspn(p, "\r\n")] = 0;
            char *eq = strchr(p, '=');
            if (!eq) continue;
            *eq = 0;
            const char *k = p, *v = eq + 1;
            int i = 0;
            while (i < VKB_LIVE_COUNT && strcmp(live_names[i], k)) i++;
            int si = 0;
            while (i == VKB_LIVE_COUNT && si < VKB_LIVES_COUNT && strcmp(lives_names[si], k)) si++;
            if (i == VKB_LIVE_COUNT && si < VKB_LIVES_COUNT) {
                free(sv[si]);
                sv[si] = strdup(v);
                continue;
            }
            if (i == VKB_LIVE_COUNT) {
                uint64_t h = 1469598103934665603ull;
                for (const char *c = k; *c; c++) h = (h ^ (unsigned char)*c) * 1099511628211ull;
                uint64_t bit = 1ull << (h & 63);
                if (!(__atomic_fetch_or(&refused_seen, bit, __ATOMIC_RELAXED) & bit))
                    VKB_WARN("live switch: %s is not live (only keys read at each use are; see server_live.c); ignored, it takes effect "
                             "only from <cache dir>/env at the next start", k);
                continue;
            }
            seen[i] = 1;
            nv[i] = parse_val(v);
        }
        fclose(f);
    }
    for (int i = 0; i < VKB_LIVE_COUNT; i++) {
        int want = seen[i] ? nv[i] : -1, old = __atomic_load_n(&live_val[i], __ATOMIC_RELAXED);
        if (want == old) continue;
        __atomic_store_n(&live_val[i], want, __ATOMIC_RELAXED);
        __atomic_add_fetch(&flips, 1, __ATOMIC_RELAXED);
        char ts[32], a[16], b[16];
        stamp(ts, sizeof(ts));
        snprintf(a, sizeof(a), "%d", old);
        snprintf(b, sizeof(b), "%d", want);
        VKB_INFO("live switch: %s %s -> %s at %s (file %s)", live_names[i], old < 0 ? "(unset)" : a, want < 0 ? "(unset)" : b, ts, path);
    }
    for (int i = 0; i < VKB_LIVES_COUNT; i++) {
        const char *old = __atomic_load_n(&lives_val[i], __ATOMIC_ACQUIRE);
        if ((!old && !sv[i]) || (old && sv[i] && !strcmp(old, sv[i]))) {
            free(sv[i]);
            continue;
        }
        __atomic_store_n(&lives_val[i], sv[i], __ATOMIC_RELEASE); /* the old text stays allocated: a reader may hold it */
        __atomic_add_fetch(&flips, 1, __ATOMIC_RELAXED);
        char ts[32];
        stamp(ts, sizeof(ts));
        VKB_INFO("live switch: %s %.300s -> %.300s at %s (file %s)", lives_names[i], old ? old : "(unset)", sv[i] ? sv[i] : "(unset)", ts, path);
    }
}

static void *watch(void *arg)
{
    (void)arg;
    char path[600];
    time_t mt = 0;
    long mns = -1;
    off_t sz = -1;
    int had = 0;
    for (;;) {
        const char *dir = vkb_pcache_dir();
        if (dir && *dir) {
            snprintf(path, sizeof(path), "%s/live", dir);
            struct stat st;
            if (stat(path, &st) == 0) {
                if (!had || st.st_mtim.tv_sec != mt || st.st_mtim.tv_nsec != mns || st.st_size != sz) {
                    mt = st.st_mtim.tv_sec, mns = st.st_mtim.tv_nsec, sz = st.st_size;
                    had = 1;
                    apply_file(path);
                }
            } else if (had) {
                had = 0;
                apply_file(path); /* gone: every key back to its other sources */
            }
        }
        usleep(250 * 1000);
    }
    return NULL;
}

void vkb_live_start(void)
{
    static int started;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_RELAXED)) return;
    const char *e = vkb_srv_env_global("VKBRIDGE_LIVE");
    if (e && !strcmp(e, "0")) {
        VKB_INFO("live switches off (VKBRIDGE_LIVE=0): <cache dir>/live not read");
        return;
    }
    /* the file as it is now, before the first device's first command (the thread's first look would be up to 250 ms late) */
    const char *dir = vkb_pcache_dir();
    if (dir && *dir) {
        char path[600];
        snprintf(path, sizeof(path), "%s/live", dir);
        if (access(path, R_OK) == 0) apply_file(path);
    }
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    /* 256 KiB: 64 KiB made pthread_create fail with EINVAL on an x86_64 host (fix/t81-flk 64cfbb53: the thread never ran, so no flip
     * after the start was seen there); if it still fails, retry with the defaults, and say so: a missing watcher must show in the log */
    pthread_attr_setstacksize(&a, 256 * 1024);
    int pr = pthread_create(&t, &a, watch, NULL);
    if (pr) pr = pthread_create(&t, NULL, watch, NULL);
    if (pr) VKB_WARN("live switches: no watcher thread (%d); <cache dir>/live read only at the start", pr);
    if (pr == 0) {
#ifdef __linux__
        pthread_setname_np(t, "vkb-live");
#endif
    }
    pthread_attr_destroy(&a);
}
