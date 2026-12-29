/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The Steam UI's content frame rate, for the HUD. Steam's web helper (Chromium) draws through Zink on X11 (DRI3 Present): no
 * Vulkan swapchain, so the per-process perf line and vkbridge-perf-state.txt never carry it, and the HUD in Big Picture counts
 * gamescope's composites instead (0-97 swings). Per shown frame each helper process exports one sync-fd semaphore
 * (vkGetSemaphoreFdKHR): X826B Big Picture, renderer process 53.6/s = the screen's rate, browser process about twice that.
 * Every synchronous request of a process named steamwebhelper comes here (server_conn.c, beside the round-trip split); its
 * semaphore exports are counted per process (a relaxed add). Once a second, on the next helper request, the counts become rates
 * and <session folder>/vkbridge-ui-fps.txt is rewritten (temporary file + rename):
 *   ui_fps=53.6 helpers=2
 *   pid=12882 fps=53.6
 *   pid=12741 fps=105.4
 * ui_fps = the slowest helper with frames (the renderer's rate; the browser exports more than one a frame). A helper with no
 * request at all (a game in front) writes nothing more: the app takes the file as stale after ~2.5 s (its mtime).
 * VKBRIDGE_UIFPS=0 turns it off. Nothing else on any path; other programs return at the name check.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "gen/vkb_gen.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define UF_SLOTS 8
#define UF_WINDOW_NS 1000000000ull

#ifndef VKB_UIFPS_NOW
static uint64_t uf_clock(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#define VKB_UIFPS_NOW() uf_clock()
#endif

static struct {
    int pid;
    uint64_t n, n_prev;
} uf_slot[UF_SLOTS];
static uint64_t uf_win_ns; /* the window's start, 0 = none yet */
static int uf_off = -1;

static int uf_is_helper(const char *comm)
{
    return comm && !strncmp(comm, "steamwebhelper", 14);
}

static void uf_write(uint64_t now)
{
    char dir[600];
    if (!vkb_report_dir(dir, sizeof(dir)) || !dir[0]) return;
    uint64_t start = __atomic_load_n(&uf_win_ns, __ATOMIC_RELAXED);
    double secs = start && now > start ? (now - start) / 1e9 : 1.0;
    char lines[UF_SLOTS * 48] = "";
    size_t o = 0;
    double low = 0;
    int helpers = 0;
    for (int i = 0; i < UF_SLOTS; i++) {
        int pid = __atomic_load_n(&uf_slot[i].pid, __ATOMIC_RELAXED);
        if (!pid) continue;
        uint64_t n = __atomic_load_n(&uf_slot[i].n, __ATOMIC_RELAXED), d = n - uf_slot[i].n_prev;
        uf_slot[i].n_prev = n;
        if (!d) continue;
        double fps = d / secs;
        helpers++;
        if (!low || fps < low) low = fps;
        o += (size_t)snprintf(lines + o, sizeof(lines) - o, "pid=%d fps=%.1f\n", pid, fps);
        if (o >= sizeof(lines)) o = sizeof(lines) - 1;
    }
    char path[700], tmp[720], buf[sizeof(lines) + 64];
    int n = snprintf(buf, sizeof(buf), "ui_fps=%.1f helpers=%d\n%s", low, helpers, lines);
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    snprintf(path, sizeof(path), "%s/vkbridge-ui-fps.txt", dir);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    int ok = write(fd, buf, (size_t)n) == n;
    close(fd);
    if (ok) rename(tmp, path);
    else unlink(tmp);
}

void vkb_uifps_note(int pid, const char *comm, uint32_t cmd)
{
    if (!uf_is_helper(comm)) return;
    if (uf_off < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_UIFPS");
        uf_off = e && *e == '0';
        if (!uf_off)
            VKB_INFO("UI content rate: the web helper's frames counted from its per-frame sync exports -> vkbridge-ui-fps.txt "
                     "(VKBRIDGE_UIFPS=0 off)");
    }
    if (uf_off) return;
    if (cmd == VKB_CMD_vkGetSemaphoreFdKHR) {
        int i, free_i = -1;
        for (i = 0; i < UF_SLOTS; i++) {
            int have = __atomic_load_n(&uf_slot[i].pid, __ATOMIC_RELAXED);
            if (have == pid) break;
            if (!have && free_i < 0) free_i = i;
        }
        if (i == UF_SLOTS && free_i >= 0) {
            int z = 0;
            if (__atomic_compare_exchange_n(&uf_slot[free_i].pid, &z, pid, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) || z == pid) i = free_i;
        }
        if (i < UF_SLOTS) __atomic_add_fetch(&uf_slot[i].n, 1, __ATOMIC_RELAXED);
    }
    uint64_t now = VKB_UIFPS_NOW(), start = __atomic_load_n(&uf_win_ns, __ATOMIC_RELAXED);
    if (!start) {
        __atomic_compare_exchange_n(&uf_win_ns, &start, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return;
    }
    if (now - start < UF_WINDOW_NS) return;
    /* one writer per window: the request that moves the window's start */
    if (!__atomic_compare_exchange_n(&uf_win_ns, &start, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&uf_win_ns, start, __ATOMIC_RELAXED);
    uf_write(now);
    __atomic_store_n(&uf_win_ns, now, __ATOMIC_RELAXED);
}

#ifdef VKB_UIFPS_TEST
static void uf_reset_for_test(void)
{
    memset(uf_slot, 0, sizeof(uf_slot));
    uf_win_ns = 0;
    uf_off = -1;
}
#endif
