/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Limit pacing: Steam's frame limit held in the app's presents (a player: RE5 under Steam's quick-menu limit on a
 * Poco X8 Pro Max, Mali-G925, 60 Hz: "app presents every 30.8 ms ... shown every 33.2 ms on a refresh of 33.33 ms" at
 * limit 30, 15.8 vs 16.6 ms at limit 60, a player's vkbridge-client.log). gamescope's WSI layer always gives the
 * driver MAILBOX (layer/VkLayer_FROG_gamescope_wsi.cpp) and paces in gamescope; where that pacing lets the app run ahead,
 * every frame past the limit is rendered and then replaced on screen: GPU work and heat for nothing, uneven pacing, and a
 * HUD (ours, Steam's) that counts presents reads above the limit.
 *
 * When. Only all of these, per swapchain (else nothing here acts, not even a clock read past the first test):
 *   (a) Steam's frame limit is on: gamescope says so itself, on the swapchain's own Wayland connection (its
 *       gamescope_limiter global, state 1 = "the frame limiter is engaged"; sent at the bind and at each change), or,
 *       for a gamescope without it, in GAMESCOPE_LIMITER_FILE (the same value, a u32 at offset 0; read at most once a
 *       second). Both are gamescope's g_nSteamCompMgrTargetFPS != 0: the target framerate Steam set;
 *   (b) the swapchain is MAILBOX on Wayland with dma-buf images (the presenting thread) and wp_presentation;
 *   (c) the app presents faster than gamescope shows it: over two one-second windows in a row its present interval
 *       (p50) < 0.97 x T, T the refresh gamescope gives in wp_presentation (for a limited window its limited cycle:
 *       33.33 ms at 30 fps; steamcompmgr.cpp handle_presented_for_window).
 * FIFO, IMMEDIATE, a MAILBOX swapchain without a Steam limit, and an app at or under the limit are not touched. Not the
 * rejected ideas (present_wait by default, maxFrameLatency, DXVK's latencySleep): nothing changes in what the app is
 * offered or how its waits are answered; and VKBRIDGE_PACER (pacer.c, the GPU-bound DXVK pacer on present waits) is a
 * different lever, left as it is.
 *
 * How. The frame goes on at once (no hold before it: what the screen shows is never older for it); the app's
 * vkQueuePresentKHR RETURNS late instead, at most T later, so its next frame starts just in time for its own vblank:
 *   slot(k)  the grid point frame k can make: the first G on gamescope's grid (phase from the shown times, wp_presentation,
 *            asked for every frame while (a) and (b) hold) with G - d - (largest lead that missed + 0.5 ms, at least 1 ms)
 *            >= its arrival, one frame per slot;
 *   lead     m + d: d the arrival -> commit time (the rest of its GPU work, the presenting thread; p90 of the last
 *            window), m gamescope's margin before its vblank: from 5 ms; a frame that missed its slot's vblank (shown a
 *            cycle late, or replaced by the next: a repeat on screen) raises it at once to its own lead + 1 ms; a window
 *            without a miss takes 0.5 ms back, never below the largest lead that missed + 0.5 ms (so it finds gamescope's
 *            margin with about one miss a swapchain);
 *   return   slot(k) + T - lead - W, W the app's own work from a return to its next present (p90 of the last window)
 *            plus a margin w (from 1 ms; a skipped slot adds 1 ms, three clean windows take 0.5 ms back).
 * So the app makes one frame per shown cycle, each finished just before it is shown: input age ~ W + lead, where an
 * unheld MAILBOX app's shown frame waits up to a frame of its own for the vblank and a hold before the frame (a plain
 * frame limiter) ages it by T - W. Timing against the grid, not a plain "T apart", keeps it even: our clock and
 * gamescope's vblanks drift, and a cadence that drifts through the latch edge alternates made and missed vblanks
 * (repeats, drops) every few seconds. For DXVK the call is its queue thread, which today waits in acquires instead
 * (a player: 19.23 ms a frame): the frames in line do not grow.
 * Lets go at once when (a) or (b) stops, and when the app's own frame time (from its last release to its next present)
 * is >= 0.99 x T for two windows (it is the limit itself: nothing to pace). T follows the refresh (a limit changed from
 * 30 to 60 paces at 60 from the next shown frame).
 *
 * Lines: 'limit pacing: engaged ...' and 'let go ...' once each time; every 10 s while frames were held:
 * 'limit pacing: fired N frames held, mean hold X ms, target T ms (L fps), app interval before Y ms, ...'; at the
 * swapchain's end, when the limit was on at any point: a summary with 'fired N' (0 when the app never ran ahead). All at
 * any log level (vkb_log_info_always), so a player's game log has them. Off by default (said once); VKBRIDGE_LIMIT_PACE=1: on.
 * Cost while (a) is off: one atomic load per present (+ a pread a second with the file). While on: a clock read, a
 * wp_presentation feedback object per frame, a sort of <= 256 numbers a second.
 */
#define _GNU_SOURCE
#include "wsi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WIN_NS 1000000000ull
#define NS 256u
#define LINE_NS 10000000000ull
#define M0_NS 5000000ull
#define W0_NS 1000000ull
#define STEP_UP 1000000ull
#define STEP_DOWN 250000ull
#define M_DOWN 500000ull
#define M_MIN_NS 1000000ull
#define D0_MS 3.0

struct vkb_limitpace {
    vkb_swapchain *sc;
    pthread_mutex_t lock;
    int proto_state; /* (a): gamescope_limiter's state (atomic; -1 nothing said yet) */
    int file_state;  /* (atomic) GAMESCOPE_LIMITER_FILE's, -1 none */
    int mailbox;
    /* the app's thread from here on */
    int engaged, streak, slow_streak, on, said_idle, ever_on, m_clean, w_clean, eng_windows;
    uint64_t file_read_at;
    uint64_t prev_arrive, prev_return; /* the last present's arrival and its return (CLOCK_MONOTONIC) */
    uint64_t slot_prev;                /* the grid point the last frame was given, 0 none */
    uint64_t w_start;
    uint32_t w_k, w_kw, w_skip;
    float w_iv[NS];   /* arrival intervals (ms) */
    float w_work[NS]; /* the app's own work: its last return -> this arrival (ms) */
    double d_p90_ms, work_p90_ms, work_p50_ms;
    uint64_t m_ns, m_bad_ns; /* (with lock) the margin before the vblank, and the largest lead that missed one (0: none yet) */
    uint64_t wm_ns;
    /* with lock: from the presenting thread and the shown times */
    float w_d[NS];
    uint32_t w_nd;
    uint64_t t_ns;   /* T: the refresh gamescope gives (atomic reads) */
    uint64_t anchor; /* a shown time on the grid */
    uint32_t nshown;
    uint32_t w_late, w_double;
    /* counts */
    uint64_t frames_on, held, held_ns_sum, late_total, double_total, skip_total;
    uint64_t l_at, l_held, l_held_ns, l_late, l_double, l_skip;
    double iv_before_ms;
};

static int lp_wanted = -1;

static int wanted(void)
{
    int w = __atomic_load_n(&lp_wanted, __ATOMIC_RELAXED);
    if (w >= 0) return w;
    const char *e = getenv("VKBRIDGE_LIMIT_PACE");
    /* Off unless asked for (12-03): on a real gamescope a Steam-limited app is already held in its acquire, so holding its
     * presents only moved the wait after rendering (Portal, G925, limit 30, A B B A: no work saved, frames on screen equal
     * or less even). VKBRIDGE_LIMIT_PACE=1 turns it on. */
    w = e && !strcmp(e, "1");
    if (!w && e) vkb_log_info_always("limit pacing: off (VKBRIDGE_LIMIT_PACE=%s)", e);
    else if (!w) vkb_log_info_always("limit pacing: off (default; VKBRIDGE_LIMIT_PACE=1 turns it on)");
    __atomic_store_n(&lp_wanted, w, __ATOMIC_RELAXED);
    return w;
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_until(uint64_t t)
{
    struct timespec ts = {(time_t)(t / 1000000000ull), (long)(t % 1000000000ull)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) { }
}

static int cmp_f(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

static double pct(float *v, uint32_t n, double q)
{
    if (!n) return 0;
    qsort(v, n, sizeof(float), cmp_f);
    uint32_t i = (uint32_t)(q * n);
    return v[i >= n ? n - 1 : i];
}

vkb_limitpace *vkb_lp_create(vkb_swapchain *sc)
{
    if (!wanted()) return NULL;
    vkb_limitpace *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->sc = sc;
    pthread_mutex_init(&p->lock, NULL);
    p->proto_state = -1;
    p->file_state = -1;
    p->m_ns = M0_NS;
    p->wm_ns = W0_NS;
    p->d_p90_ms = D0_MS;
    p->mailbox = sc->info.presentMode == VK_PRESENT_MODE_MAILBOX_KHR;
    return p;
}

/* GAMESCOPE_LIMITER_FILE (gamescope's legacy copy of the state), one descriptor a process */
static int file_state_read(void)
{
    static int fd = -2;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (fd == -2) {
        const char *path = getenv("GAMESCOPE_LIMITER_FILE");
        fd = path && *path ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    }
    int f = fd;
    pthread_mutex_unlock(&m);
    if (f < 0) return -1;
    uint32_t v = 0;
    if (pread(f, &v, sizeof(v), 0) != (ssize_t)sizeof(v)) return 0;
    return v == 1;
}

static int limit_on(vkb_limitpace *p, uint64_t now)
{
    int s = __atomic_load_n(&p->proto_state, __ATOMIC_ACQUIRE);
    if (s >= 0) return s == 1;
    if (!p->file_read_at || now - p->file_read_at >= WIN_NS) {
        p->file_read_at = now;
        __atomic_store_n(&p->file_state, file_state_read(), __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&p->file_state, __ATOMIC_RELAXED) == 1;
}

void vkb_lp_limiter_state(vkb_limitpace *p, uint32_t state)
{
    if (p) __atomic_store_n(&p->proto_state, state == 1 ? 1 : 0, __ATOMIC_RELEASE);
}

int vkb_lp_wants_feedback(vkb_limitpace *p)
{
    if (!p || !p->mailbox) return 0;
    int s = __atomic_load_n(&p->proto_state, __ATOMIC_ACQUIRE);
    return s >= 0 ? s == 1 : __atomic_load_n(&p->file_state, __ATOMIC_RELAXED) == 1;
}

static void say_fired(vkb_limitpace *p, uint64_t now, const char *when)
{
    uint64_t n = p->held - p->l_held;
    uint64_t t = __atomic_load_n(&p->t_ns, __ATOMIC_RELAXED);
    vkb_log_info_always("limit pacing: fired %llu frames held%s, mean hold %.1f ms, target %.2f ms (%.1f fps), app interval before %.1f ms, "
                        "app's own work %.1f ms (p90), margins %.1f ms before the vblank and %.1f ms for the work, commit %.1f ms after "
                        "the present (p90), late %llu, two in a cycle %llu, slots skipped %llu",
                        (unsigned long long)n, when, n ? (p->held_ns_sum - p->l_held_ns) / 1e6 / (double)n : 0.0, t / 1e6,
                        t ? 1e9 / (double)t : 0.0, p->iv_before_ms, p->work_p90_ms, p->m_ns / 1e6, p->wm_ns / 1e6, p->d_p90_ms,
                        (unsigned long long)(p->late_total - p->l_late), (unsigned long long)(p->double_total - p->l_double),
                        (unsigned long long)(p->skip_total - p->l_skip));
    p->l_at = now;
    p->l_held = p->held;
    p->l_held_ns = p->held_ns_sum;
    p->l_late = p->late_total;
    p->l_double = p->double_total;
    p->l_skip = p->skip_total;
}

static void let_go(vkb_limitpace *p, uint64_t now, const char *why)
{
    if (p->engaged) {
        if (p->held != p->l_held) say_fired(p, now, " (until it let go)");
        vkb_log_info_always("limit pacing: let go (%s)", why);
    }
    p->engaged = 0;
    p->streak = p->slow_streak = 0;
    p->slot_prev = 0;
}

static void window_end(vkb_limitpace *p, uint64_t now)
{
    float tmp[NS];
    memcpy(tmp, p->w_iv, p->w_k * sizeof(float));
    double iv = pct(tmp, p->w_k, 0.5);
    uint32_t kiv = p->w_k;
    if (p->w_kw >= 4) {
        memcpy(tmp, p->w_work, p->w_kw * sizeof(float));
        p->work_p50_ms = pct(tmp, p->w_kw, 0.5);
        p->work_p90_ms = pct(tmp, p->w_kw, 0.9);
    }
    uint32_t kw = p->w_kw;
    pthread_mutex_lock(&p->lock);
    uint32_t nd = p->w_nd < NS ? p->w_nd : NS;
    memcpy(tmp, p->w_d, nd * sizeof(float));
    p->w_nd = 0;
    uint32_t late = p->w_late, dbl = p->w_double, nshown = p->nshown;
    p->w_late = p->w_double = 0;
    uint64_t t = p->t_ns;
    pthread_mutex_unlock(&p->lock);
    if (nd >= 4) p->d_p90_ms = pct(tmp, nd, 0.9);
    double t_ms = t / 1e6;
    if (!p->engaged) {
        if (t && nshown >= 8 && kiv >= 8 && iv < 0.97 * t_ms) {
            if (++p->streak >= 2) {
                p->engaged = 1;
                p->slow_streak = 0;
                p->iv_before_ms = iv;
                p->slot_prev = 0;
                p->m_clean = p->w_clean = p->eng_windows = 0;
                if (!p->l_at) p->l_at = now;
                vkb_log_info_always("limit pacing: engaged: Steam's frame limit is on and the app presents every %.1f ms while gamescope "
                                    "shows one frame every %.2f ms (%.1f fps): frames past it would be rendered and replaced; "
                                    "each present now returns when the next frame is due", iv, t_ms, 1000.0 / t_ms);
            }
        } else {
            p->streak = 0;
            if (t && nshown >= 8 && kiv >= 8 && !p->said_idle) {
                p->said_idle = 1;
                vkb_log_info_always("limit pacing: Steam's frame limit is on, gamescope shows one frame every %.2f ms; the app presents "
                                    "every %.1f ms: nothing to pace", t_ms, iv);
            }
        }
    } else {
        /* gamescope's margin: a frame that missed its vblank widened it at once (vkb_lp_shown/discarded); a window
         * without a miss narrows it by 0.5 ms, never below the largest lead that missed + 1 ms */
        if (late || dbl) {
            p->m_clean = 0;
        } else {
            pthread_mutex_lock(&p->lock);
            uint64_t floor = p->m_bad_ns + M_DOWN > M_MIN_NS ? p->m_bad_ns + M_DOWN : M_MIN_NS;
            if (p->m_ns >= floor + M_DOWN) p->m_ns -= M_DOWN;
            else if (p->m_ns > floor) p->m_ns = floor;
            pthread_mutex_unlock(&p->lock);
        }
        /* the work margin: a frame that arrived after its planned slot (not in the first two windows: the first returns
         * were timed with the estimates from before it engaged) widens it; three clean windows narrow it */
        if (p->w_skip && ++p->eng_windows > 2) {
            p->wm_ns = p->wm_ns + STEP_UP > t / 2 ? t / 2 : p->wm_ns + STEP_UP;
            p->w_clean = 0;
        } else if (!p->w_skip && ++p->eng_windows && ++p->w_clean >= 3) {
            p->w_clean = 0;
            p->wm_ns = p->wm_ns >= W0_NS + M_DOWN ? p->wm_ns - M_DOWN : W0_NS;
        }
        if (kw >= 8 && p->work_p50_ms + p->d_p90_ms >= 0.99 * t_ms) {
            if (++p->slow_streak >= 2) {
                char why[160];
                snprintf(why, sizeof(why), "the app's own frame takes %.1f ms + %.1f ms to the screen, gamescope's cycle %.2f ms: it is at "
                         "the limit itself", p->work_p50_ms, p->d_p90_ms, t_ms);
                let_go(p, now, why);
                p->said_idle = 0;
            }
        } else {
            p->slow_streak = 0;
        }
        if (p->engaged && p->held != p->l_held && now - p->l_at >= LINE_NS) say_fired(p, now, "");
    }
    p->w_start = now;
    p->w_k = p->w_kw = p->w_skip = 0;
}

static uint64_t lead_ns(vkb_limitpace *p, uint64_t t)
{
    pthread_mutex_lock(&p->lock);
    uint64_t m = p->m_ns;
    pthread_mutex_unlock(&p->lock);
    uint64_t lead = m + (uint64_t)(p->d_p90_ms * 1e6);
    return lead > t ? t : lead;
}

uint64_t vkb_lp_present(vkb_limitpace *p)
{
    if (!p) return 0;
    uint64_t now = mono_ns();
    int on = p->mailbox && limit_on(p, now);
    if (!on) {
        if (p->engaged) let_go(p, now, "Steam's frame limit is off");
        if (p->on) {
            pthread_mutex_lock(&p->lock);
            p->nshown = 0;
            p->anchor = 0;
            pthread_mutex_unlock(&p->lock);
        }
        p->on = 0;
        p->streak = 0;
        p->prev_arrive = p->prev_return = 0;
        return 0;
    }
    if (!p->on) {
        p->on = p->ever_on = 1;
        p->said_idle = 0;
        p->w_start = now;
        p->w_k = p->w_kw = p->w_skip = 0;
    }
    p->frames_on++;
    if (p->prev_arrive && p->w_k < NS) p->w_iv[p->w_k++] = (float)((now - p->prev_arrive) / 1e6);
    if (p->prev_return && p->w_kw < NS) p->w_work[p->w_kw++] = (float)((now - p->prev_return) / 1e6);
    p->prev_arrive = now;
    if (now - p->w_start >= WIN_NS) window_end(p, now);
    if (!p->engaged) return now;
    pthread_mutex_lock(&p->lock);
    uint64_t t = p->t_ns, a = p->anchor;
    pthread_mutex_unlock(&p->lock);
    if (!t || !a) return now;
    /* its slot: the first grid point it can still make (its commit before it; the margin is what the return aims for, a
     * frame that comes inside it still tries this slot rather than repeat the last one on screen) */
    pthread_mutex_lock(&p->lock);
    uint64_t bad = p->m_bad_ns;
    pthread_mutex_unlock(&p->lock);
    uint64_t need = (uint64_t)(p->d_p90_ms * 1e6) + (bad + M_DOWN > M_MIN_NS ? bad + M_DOWN : M_MIN_NS);
    uint64_t base = now + need > a ? now + need : a;
    uint64_t slot = a + (base - a + t - 1) / t * t;
    if (p->slot_prev && slot <= p->slot_prev) slot = p->slot_prev + t; /* one frame per slot */
    else if (p->slot_prev && slot > p->slot_prev + t + t / 2) {
        p->w_skip++; /* it came after the slot it was given its start for */
        p->skip_total++;
    }
    p->slot_prev = slot;
    return now;
}

uint64_t vkb_lp_slot(const vkb_limitpace *p) { return p && p->engaged ? p->slot_prev : 0; }

void vkb_lp_returning(vkb_limitpace *p)
{
    if (!p || !p->on) return;
    uint64_t now = mono_ns();
    if (p->engaged && p->slot_prev) {
        uint64_t t = __atomic_load_n(&p->t_ns, __ATOMIC_RELAXED);
        uint64_t lead = lead_ns(p, t);
        uint64_t work = (uint64_t)(p->work_p90_ms * 1e6) + p->wm_ns;
        uint64_t next = p->slot_prev + t;
        uint64_t ret = next > lead + work ? next - lead - work : 0;
        if (ret > now + t) ret = now + t;                                    /* never more than a cycle */
        if (ret > now) {
            sleep_until(ret);
            uint64_t after = mono_ns();
            p->held++;
            p->held_ns_sum += after - now;
            now = after;
        }
    }
    p->prev_return = now;
}

void vkb_lp_committed(vkb_limitpace *p, uint64_t arrive_ns, uint64_t commit_ns)
{
    if (!p || !arrive_ns || commit_ns < arrive_ns) return;
    pthread_mutex_lock(&p->lock);
    if (p->w_nd < NS) p->w_d[p->w_nd] = (float)((commit_ns - arrive_ns) / 1e6);
    p->w_nd++;
    pthread_mutex_unlock(&p->lock);
}

/* lock held: a paced frame committed at `commit` missed the vblank of its slot: its lead was not enough */
static void missed_locked(vkb_limitpace *p, uint64_t slot, uint64_t commit)
{
    uint64_t lead = commit && commit < slot ? slot - commit : 0;
    if (lead > p->t_ns / 2) return; /* half a cycle early and still missed: not the margin (a compositor stall) */
    if (lead > p->m_bad_ns) p->m_bad_ns = lead;
    uint64_t want = p->m_bad_ns + STEP_UP, mx = p->t_ns / 2;
    if (want > mx) want = mx;
    if (p->m_ns < want) p->m_ns = want;
}

void vkb_lp_shown(vkb_limitpace *p, uint64_t shown_ns, uint32_t refresh_ns, uint64_t slot, uint64_t commit)
{
    if (!p || !shown_ns) return;
    pthread_mutex_lock(&p->lock);
    if (refresh_ns && refresh_ns != p->t_ns) {
        /* a new cycle (the limit changed): a new grid from this frame on */
        __atomic_store_n(&p->t_ns, (uint64_t)refresh_ns, __ATOMIC_RELAXED);
        p->nshown = 0;
        slot = 0;
    }
    p->anchor = shown_ns;
    p->nshown++;
    if (slot && p->t_ns && shown_ns > slot + p->t_ns / 4) {
        p->w_late++;
        p->late_total++;
        missed_locked(p, slot, commit);
    }
    pthread_mutex_unlock(&p->lock);
}

void vkb_lp_discarded(vkb_limitpace *p, uint64_t slot, uint64_t commit)
{
    if (!p || !slot) return; /* only a paced frame replaced by the next one counts (two in one cycle) */
    pthread_mutex_lock(&p->lock);
    p->w_double++;
    p->double_total++;
    missed_locked(p, slot, commit);
    pthread_mutex_unlock(&p->lock);
}

void vkb_lp_describe(const vkb_limitpace *p, char *buf, size_t n)
{
    if (!p) {
        snprintf(buf, n, "%s", wanted() ? "limit pacing: not on this swapchain" : "limit pacing off");
        return;
    }
    if (!p->ever_on) snprintf(buf, n, "limit pacing: no Steam limit seen");
    else
        snprintf(buf, n, "limit pacing: %s, %llu of %llu frames under the limit held", p->engaged ? "engaged" : "not engaged",
                 (unsigned long long)p->held, (unsigned long long)p->frames_on);
}

void vkb_lp_destroy(vkb_limitpace *p)
{
    if (!p) return;
    if (p->ever_on) {
        uint64_t t = p->t_ns;
        vkb_log_info_always("limit pacing: at the swapchain's end: fired %llu frames held of %llu presented under Steam's frame limit "
                            "(%s), mean hold %.1f ms, gamescope's cycle %.2f ms, late %llu, two in a cycle %llu, slots skipped %llu",
                            (unsigned long long)p->held, (unsigned long long)p->frames_on, p->mailbox ? "MAILBOX" : "not MAILBOX",
                            p->held ? p->held_ns_sum / 1e6 / (double)p->held : 0.0, t / 1e6, (unsigned long long)p->late_total,
                            (unsigned long long)p->double_total, (unsigned long long)p->skip_total);
    }
    pthread_mutex_destroy(&p->lock);
    free(p);
}
