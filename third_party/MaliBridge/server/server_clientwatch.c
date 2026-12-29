/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Client watch (log only): a client of the bridge that is NOT a game (Steam's web helper, Xwayland, gamescope, the Steam client)
 * and holds a lot of GPU memory through the bridge gets a line naming it, its memory now and how fast it grew.
 *
 * Why: a player's 12 GB tablet sat in Steam's Big Picture with no game; the web helper's GPU process grew to 4.7 GB of
 * window-size images (BGRA 1281x722, one after another, never released) in this server at ~2.5 MB/s, until Android killed the
 * whole session. GPU memory can't be swapped; nothing in the log said who grew or how fast. The library had seen web helper
 * growth of 500 MB or more on 122 installs without a trigger. This names it, as it happens, in the server log a player uploads.
 *
 * How: the report thread's sample (server_report.c, every few seconds) hands each live process's GPU memory through the bridge
 * (the same numbers as <session folder>/vkbridge-gpu-mem.txt). A watched name (below) holding VKBRIDGE_CLIENT_WATCH_MB or more
 * (default 1024; 0 = off) gets one line; then one more each time it passes another VKBRIDGE_CLIENT_WATCH_STEP_MB (default 256)
 * above the last line, never while it holds still. Nothing is refused or freed here (a refusal step waits for the trigger).
 * Both switches are server-wide (vkb_srv_env_global: <cache dir>/env or the server's environment).
 */
#include "vkb_server.h"
#include "server_webhelper_cap.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CW_MAX 64

typedef struct {
    int pid;
    int64_t logged_mb;  /* level of the last line (0 = none yet) */
    int64_t first_mb;   /* memory when first seen */
    double first_s;     /* when first seen */
    int seen;           /* seen in the current sample */
} cw_proc;

static cw_proc g_cw[CW_MAX];
static int g_ncw;
static int g_mb = -1, g_step_mb = 256;
static pthread_mutex_t g_cw_lock = PTHREAD_MUTEX_INITIALIZER;

/* Web helper cap: Steam's web helper (the native steamwebhelper; Social Club's CEF is SocialClubHelper.exe and never matches) holding too
 * much GPU memory is ended ONCE in this server's life; Steam starts a new one in ~2 s (a tablet, 12-14) and the old one's GPU memory goes
 * with it. When: server_webhelper_cap.h. Why: its GPU memory growth is the first low-memory cause with a name in player logs (12-11: 121
 * of 1,811 sessions >= 1 GB; 12-17: up to 8.5 GB, also on 12 and 16 GB phones and with no game running).
 * Below 11,000 MB of RAM: 700 MB while a game runs, as before (a helper idles at ~355-373 MB). VKBRIDGE_WEBHELPER_CAP_MB=0: off, both
 * rules; =<MB>: that limit while a game runs, on any phone, and no other rule. 'A game' = another client that is not one of the watched
 * programs and holds VKBRIDGE_WEBHELPER_CAP_GAME_MB (default 64) or more. Server-wide switches (vkb_srv_env_global).
 * Without a game Steam's own screen may be in front: the server cannot know whether the player is using it (no input reaches it). */
static int is_watched(const char *comm);
static whcap g_cap;
static int g_cap_init, g_cap_game_mb = 64;
static double mono_now(void);
static double g_cap_from; /* tests: no rule before this time (0: at once) */

static void cap_init(void)
{
    if (g_cap_init) return;
    g_cap_init = 1;
    const char *v = vkb_srv_env_global("VKBRIDGE_WEBHELPER_CAP_MB"), *gm = vkb_srv_env_global("VKBRIDGE_WEBHELPER_CAP_GAME_MB");
    const char *div = vkb_srv_env_global("VKBRIDGE_TEST_WEBHELPER_CAP_DIV"); /* tests (host, and a tablet's env file): every limit of a program's memory divided */
    const uint64_t ram = vkb_memtotal_mb();
    g_cap.div = div && atoi(div) > 1 ? atoi(div) : 1;
    g_cap.ram_mb = (int64_t)ram;
    if (g_cap.div > 1) {
        g_cap_game_mb = 1;
        const char *as = vkb_srv_env_global("VKBRIDGE_TEST_WEBHELPER_CAP_AFTER_S"); /* only with the divisor: time to start a download first */
        const int after = as && atoi(as) > 0 ? atoi(as) : 0;
        if (after) g_cap_from = mono_now() + after;
        VKB_INFO("web helper cap: every limit of a program's memory divided by %d, from %d s on (VKBRIDGE_TEST_WEBHELPER_CAP_DIV, a test)", g_cap.div,
                 after);
    }
    if (gm && atoi(gm) > 0) g_cap_game_mb = atoi(gm);
    if (v && *v) {
        g_cap.cap_mb = atoi(v) > 0 ? atoi(v) : 0, g_cap.set = 1;
        VKB_INFO("web helper cap %s%d MB (VKBRIDGE_WEBHELPER_CAP_MB)", g_cap.cap_mb ? "" : "off: ", g_cap.cap_mb);
    } else if (!ram) {
        VKB_INFO("web helper cap off (RAM unknown; VKBRIDGE_WEBHELPER_CAP_MB=<MB> turns it on)");
    } else if (ram < WHCAP_SMALL_RAM_MB) {
        g_cap.cap_mb = WHCAP_MB / g_cap.div;
        VKB_INFO("web helper cap 700 MB (%llu MB of RAM: while a game runs, Steam's web helper past it is ended once; "
                 "VKBRIDGE_WEBHELPER_CAP_MB=0 turns it off)", (unsigned long long)ram);
    } else {
        g_cap.cap_mb = WHCAP_MB / g_cap.div;
        VKB_INFO("web helper cap (%llu MB of RAM): Steam's web helper is ended once at %d MB with a game and under %d MB free, "
                 "or at %d MB in %d samples in a row; VKBRIDGE_WEBHELPER_CAP_MB=0 turns it off", (unsigned long long)ram, WHCAP_MB,
                 WHCAP_GAME_FREE_MB, WHCAP_HUGE_MB, WHCAP_HUGE_SAMPLES);
    }
}

/* 1 when /proc/<pid>/comm still names the web helper (the pid was not reused) */
static int still_webhelper(int pid)
{
    char path[64], comm[32] = {0};
    snprintf(path, sizeof(path), "/proc/%d/comm", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int ok = fgets(comm, sizeof(comm), f) != NULL;
    fclose(f);
    if (!ok) return 0;
    comm[strcspn(comm, "\n")] = 0;
    return !strcmp(comm, "steamwebhelper");
}

static void cap_sample(const int *pids, char (*comms)[32], const int64_t *mem, int n)
{
    cap_init();
    if (!g_cap.cap_mb || g_cap.done || (g_cap_from > 0 && mono_now() < g_cap_from)) return;
    int game = -1;
    int64_t game_mb = 0;
    for (int i = 0; i < n; i++) {
        if (is_watched(comms[i])) continue;
        int64_t mb = (mem[i] > 0 ? mem[i] : 0) >> 20;
        if (mb >= g_cap_game_mb && mb > game_mb) game = i, game_mb = mb;
    }
    const uint64_t kb = vkb_memavail_kb();
    const int64_t free_mb = kb ? (int64_t)(kb >> 10) : -1;
    for (int i = 0; i < n; i++) {
        int64_t mb = (mem[i] > 0 ? mem[i] : 0) >> 20;
        if (strcmp(comms[i], "steamwebhelper") || pids[i] <= 1) continue;
        const int rule = whcap_judge(&g_cap, pids[i], mb, game >= 0, free_mb);
        if (rule == WHCAP_NO || !still_webhelper(pids[i])) continue;
        int rc = kill(pids[i], SIGKILL);
        g_cap.done = 1;
        char why[200];
        if (rule == WHCAP_GAME)
            snprintf(why, sizeof(why), "rule GAME: cap %d MB while %s (pid %d) holds %lld MB", g_cap.cap_mb, comms[game], pids[game], (long long)game_mb);
        else snprintf(why, sizeof(why), "rule HUGE: %d MB or more in %d samples in a row", WHCAP_HUGE_MB, WHCAP_HUGE_SAMPLES);
        VKB_WARN("web helper cap: ended steamwebhelper (pid %d) holding %lld MB of GPU memory, %lld MB free (%s)%s; "
                 "Steam starts a new one; once per session (VKBRIDGE_WEBHELPER_CAP_MB=0 turns it off)",
                 pids[i], (long long)mb, (long long)free_mb, why, rc ? ": the signal failed" : "");
        return;
    }
}

static const char *const watched[] = {"steamwebhelper", "Xwayland", "gamescope", "steam", "xdg-desktop-por", "kwin_wayland",
                                      "plasmashell", "Xvfb"};

static int is_watched(const char *comm)
{
    for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); i++)
        if (!strcmp(comm, watched[i])) return 1;
    return 0;
}

static double mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void cw_init(void)
{
    if (g_mb >= 0) return;
    const char *v = vkb_srv_env_global("VKBRIDGE_CLIENT_WATCH_MB");
    g_mb = v && *v ? atoi(v) : 1024;
    if (g_mb < 0) g_mb = 0;
    const char *s = vkb_srv_env_global("VKBRIDGE_CLIENT_WATCH_STEP_MB");
    if (s && atoi(s) > 0) g_step_mb = atoi(s);
}

void vkb_clientwatch_sample(const int *pids, char (*comms)[32], const int64_t *mem, int n)
{
    pthread_mutex_lock(&g_cw_lock);
    cap_sample(pids, comms, mem, n);
    cw_init();
    if (!g_mb) {
        pthread_mutex_unlock(&g_cw_lock);
        return;
    }
    double now = mono_now();
    for (int k = 0; k < g_ncw; k++) g_cw[k].seen = 0;
    for (int i = 0; i < n; i++) {
        if (!is_watched(comms[i])) continue;
        int64_t mb = (mem[i] > 0 ? mem[i] : 0) >> 20;
        cw_proc *p = NULL;
        for (int k = 0; k < g_ncw; k++)
            if (g_cw[k].pid == pids[i]) p = &g_cw[k];
        if (!p && g_ncw < CW_MAX) {
            p = &g_cw[g_ncw++];
            memset(p, 0, sizeof(*p));
            p->pid = pids[i];
            p->first_mb = mb;
            p->first_s = now;
        }
        if (!p) continue;
        p->seen = 1;
        if (mb < g_mb) continue;
        if (p->logged_mb && mb < p->logged_mb + g_step_mb) continue;
        double dt = now - p->first_s;
        VKB_WARN("client watch: %s (pid %d) holds %lld MB of GPU memory through the bridge (%+lld MB in %.0f s since first seen, "
                 "%.1f MB/min); not a game: logged only (VKBRIDGE_CLIENT_WATCH_MB=%d, =0 off)",
                 comms[i], pids[i], (long long)mb, (long long)(mb - p->first_mb), dt, dt > 0 ? (double)(mb - p->first_mb) * 60.0 / dt : 0.0,
                 g_mb);
        p->logged_mb = mb;
    }
    /* processes gone: drop them (keep the table small) */
    int w = 0;
    for (int k = 0; k < g_ncw; k++)
        if (g_cw[k].seen) g_cw[w++] = g_cw[k];
    g_ncw = w;
    pthread_mutex_unlock(&g_cw_lock);
}
