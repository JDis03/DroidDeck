/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * What a lost device was given: written to the log at its first loss, with no setting (ledger row 225).
 *
 * Why: a player log (POCO X6 Pro, Mali-G615 r44p1, Resident Evil Village): the device was lost 25-30 s
 * into play, and the log said only "device 17 LOST: vkWaitForFences returned VK_ERROR_DEVICE_LOST", the
 * suspicion and the latch (server_lost.c). Nothing on what the GPU was running or what the driver saw.
 * The hang detector (server_hang.c, VKBRIDGE_HANG_DETECT=1) names the job, but costs a fence and an empty
 * submission per submit and a hook on every command: not for every game. This is the part that is cheap
 * enough to be on always:
 *
 *   On the submit path (server_lost.c's wrappers, beneath every layer), per device: a ring of the last
 *   VKB_LL_RING submissions (when, which queue, how many batches, command buffers, waits and signals,
 *   the fence, the first signal semaphore and its value, the first VKB_LL_CBS command buffers, the
 *   driver's answer); per wait or fence status that answered VK_SUCCESS: what it said finished. Plain
 *   and relaxed atomic stores, a clock read (vDSO), one atomic add: no lock, no wait, no driver call.
 *   At vkEndCommandBuffer (server_conn.c, the client's stream): one entry of a server-wide table by
 *   command buffer (commands, bytes, draws, dispatches, copies to images, the last pipelines bound). At a
 *   pipeline's creation (server_guard.c, which hashes its stages anyway): one entry of a server-wide table
 *   by pipeline (its stages' SPIR-V hashes, the names of the dumps and of the errata lines).
 *
 *   At a device's first loss (the latch), once per device and at most LL_MAX_RECORDS times per server
 *   run, on a NEW thread (the game's thread never waits): the record (the submissions, newest last, each
 *   "finished" when a wait said so or a later one on its queue finished, else "NOT seen finished"; the
 *   command buffers of the newest; the oldest not seen finished), bounded in lines (the details at info level: the
 *   session report's list of errors gets the head lines and the one summary line, not each submission). Then, when the
 *   driver itself said lost and offers VK_EXT_device_fault (enabled at vkCreateDevice where the driver
 *   lists it and its deviceFault feature says yes; a create that fails with it is made again without it),
 *   the driver's own fault report (vkGetDeviceFaultInfoEXT: description, fault addresses, vendor
 *   records) - armed like a compile (vkb_guard_run): a fault inside it (a player log's r54p3 driver faulted
 *   inside its own fault recording) or a call past LL_QUERY_S jumps back; the device is then stopped
 *   (never touched or destroyed again: a lock the driver held stays held) and the memory fault watchdog
 *   covers a call that blocks behind it. One line in the session report (malibridge-report.md).
 *   A device that answered lost but was never latched (a program that ends at its first lost answer)
 *   has its record written when it goes, without the driver query.
 *
 * A GPU wait of 5 s or more with the device not lost (server_wait.c's retries and grace, server_report.c's timed waits): the
 * same lines as a "hang record", once per device per hang episode, from a copy of the ring taken on the waiting thread (vkb_ll_hang;
 * a MediaTek driver hides the loss of a hung GPU and rebuilds its queues, so the latch never fires there).
 *
 * A GPU fault the driver logs and hides (Mali-G925 'GROUP_ERROR_FATAL', MediaTek 'MTK_SUPPRESS_DEVICE_LOST'): the same lines as a
 * "fault record" on the first driver line of each burst, with the app's own timeline signals read back so "running" is read, not
 * guessed (see "the fault record" below). Every record also names, per command buffer, up to VKB_LL_PIPES distinct pipelines, the
 * bridge's own BC converter dispatches in it and the images it writes (render targets, BC destinations).
 *
 * The client answers finished fences itself (server_lost.c), so the server knows "finished" only where
 * a wait reached it: "NOT seen finished" is no proof a job ran long. The record is evidence for a reader,
 * not a verdict.
 *
 * VKBRIDGE_LOST_REPORT=0: off (the emergency switch: no ring, no tables, VK_EXT_device_fault not asked
 * for unless the hang detector wants it).
 * Imitation (host tests: lavapipe has no VK_EXT_device_fault), VKBRIDGE_TEST_DEVICE_FAULT=<mode>: the
 * driver offers it (it is not passed to lavapipe); va: its report has a page fault's address and a vendor
 * record; crash: the query faults inside the driver; hang: it never comes back; refuse: vkCreateDevice
 * refuses it once. VKBRIDGE_TEST_LOSTLOG_BENCH=<n>: at each device's creation, n recorded submissions
 * timed (the per-submit cost, logged).
 */
#define _GNU_SOURCE
#include "vkb_lostlog.h"

#include <pthread.h>
#include <signal.h>
#ifdef __ANDROID__
#include <dlfcn.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LL_MAX_RECORDS 4   /* records per server run */
#define LL_QUERY_S 2.0     /* the driver's fault report: its time limit */
#define LL_SHOW 12         /* submissions shown */
#define LL_SHOW_CB 6       /* ... of which the newest have their command buffers shown */
#define LL_NEAR_NS 1000000000ull /* ... and any made this close to the loss, or not seen finished */
#define LL_CB_LINES 64     /* command-buffer lines a record at most (a loss storm cannot flood the log: LL_MAX_RECORDS records) */
#define LL_SAID_S 30       /* an unconfirmed lost answer: recorded when its device goes within this */
#define LL_FAULT_MAX 8     /* fault addresses and vendor records shown */
#define CB_SLOTS 4096      /* server-wide tables (powers of two) */
#define PIPE_SLOTS 4096

/* ------------------------------------------------------------------ switches */

static int ll_off = -1;
static int test_mode; /* VKBRIDGE_TEST_DEVICE_FAULT: 1 va, 2 crash, 3 hang, 4 refuse */
static int records;   /* written this run */
/* the fault record's (below): the host tests' imitated driver line, the burst gap */
static uint64_t test_log_mask;
static char test_log_tag[48], test_log_text[320];
static int test_log_other; /* VKBRIDGE_TEST_DRIVER_LOG_OTHER=1: the line comes from a thread of its own (no device's call on it) */
static uint64_t fault_burst_ns = 2000000000ull;
static uint64_t fault_count_ns = 10000000000ull; /* past the record cap: at most one count line a device in this time */
static char test_helper_comm[32]; /* VKBRIDGE_TEST_FAULT_HELPER: a comm the fault records take as a helper (host tests) */
#ifdef __ANDROID__
static void logger_install(void);
#endif

static void env_once(void)
{
    if (__atomic_load_n(&ll_off, __ATOMIC_ACQUIRE) >= 0) return;
    const char *s = vkb_srv_env_global("VKBRIDGE_LOST_REPORT");
    int off = s && *s == '0';
    const char *m = getenv("VKBRIDGE_TEST_DEVICE_FAULT");
    test_mode = !m || !*m ? 0 : !strcmp(m, "crash") ? 2 : !strcmp(m, "hang") ? 3 : !strcmp(m, "refuse") ? 4 : 1;
    if (test_mode) VKB_WARN("VKBRIDGE_TEST_DEVICE_FAULT=%s: the driver offers VK_EXT_device_fault (imitated)", m);
    if (off) VKB_INFO("loss records off (VKBRIDGE_LOST_REPORT=0)");
    const char *dl = getenv("VKBRIDGE_TEST_DRIVER_LOG"), *c1 = dl ? strchr(dl, ':') : NULL, *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
    if (!off && c2) {
        /* <list>:<tag>:<text>; list = n, n,m,... or a-b (1..64) */
        for (const char *p = dl; p < c1;) {
            char *e;
            long a = strtol(p, &e, 10), b = a;
            if (e == p) break;
            if (*e == '-') b = strtol(e + 1, &e, 10);
            for (long k = a; k <= b && k <= 64; k++)
                if (k >= 1) test_log_mask |= 1ull << (k - 1);
            p = *e == ',' ? e + 1 : e;
            if (p != c1 && *e != ',') break;
        }
        snprintf(test_log_tag, sizeof(test_log_tag), "%.*s", (int)(c2 - c1 - 1), c1 + 1);
        snprintf(test_log_text, sizeof(test_log_text), "%s", c2 + 1);
        const char *ot = getenv("VKBRIDGE_TEST_DRIVER_LOG_OTHER");
        test_log_other = ot && *ot == '1';
        const char *hc = getenv("VKBRIDGE_TEST_FAULT_HELPER");
        if (hc && *hc) snprintf(test_helper_comm, sizeof(test_helper_comm), "%s", hc);
        const char *bm = getenv("VKBRIDGE_TEST_FAULT_BURST_MS");
        if (bm && *bm) fault_burst_ns = (uint64_t)atoll(bm) * 1000000ull;
        const char *cm = getenv("VKBRIDGE_TEST_FAULT_COUNT_MS");
        if (cm && *cm) fault_count_ns = (uint64_t)atoll(cm) * 1000000ull;
        VKB_WARN("VKBRIDGE_TEST_DRIVER_LOG: the driver's log gets a line (tag %s) after the submissions %#llx of each device (imitated)",
                 test_log_tag, (unsigned long long)test_log_mask);
    }
#ifdef __ANDROID__
    if (!off) logger_install();
#endif
    __atomic_store_n(&ll_off, off, __ATOMIC_RELEASE);
}

int vkb_ll_wanted(void)
{
    env_once();
    return !ll_off;
}

int vkb_ll_test_mode(void)
{
    env_once();
    return ll_off ? 0 : test_mode;
}

/* CLOCK_MONOTONIC (vDSO): a command buffer recorded again after its submission is told from one recorded before it,
 * which the coarse clock's 4 ms ticks could not */
static inline uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ server-wide tables */

typedef struct cb_rec {
    uint64_t cb;   /* 0 while written */
    uint64_t t_ns;
    uint32_t cmds, bytes, draws, disp, copies, npipes;
    uint32_t bridge, nw; /* the bridge's own dispatches in it (BC converters); images it writes, named in w */
    uint64_t pipes[VKB_LL_PIPES];
    uint64_t w[VKB_LL_WRITES];
    uint8_t wk[VKB_LL_WRITES]; /* 1 colour target, 2 depth/stencil target, 3 BC destination */
} cb_rec;

/* what an image is (vkCreateImage beneath every layer: the driver's own), what a view and a framebuffer name */
typedef struct img_rec {
    uint64_t h; /* 0 while written */
    uint32_t w, ht, d, fmt, usage, mips, layers;
} img_rec;
typedef struct view_rec {
    uint64_t h, image;
    uint32_t fmt;
} view_rec;
#define FB_VIEWS 6
typedef struct fb_rec {
    uint64_t h;
    uint32_t n;
    uint64_t v[FB_VIEWS];
} fb_rec;
#define IMG_SLOTS 4096
#define VIEW_SLOTS 4096
#define FB_SLOTS 1024
static img_rec imgs[IMG_SLOTS];
static view_rec views[VIEW_SLOTS];
static fb_rec fbs[FB_SLOTS];

/* the command buffer this thread replays (server_conn.c): what it did beyond its own commands */
static __thread struct {
    uint32_t bridge, nw;
    uint64_t w[VKB_LL_WRITES];
    uint8_t wk[VKB_LL_WRITES];
} acc;

typedef struct pipe_rec {
    uint64_t p; /* 0 while written */
    uint64_t h[3];
    uint32_t stg[3];
    uint32_t nh, compute;
    int32_t writes; /* 1: a stage's SPIR-V stores to buffer/image memory (server_guard.c, once per code); 0 no; -1 not known */
} pipe_rec;

static cb_rec cbs[CB_SLOTS];
static pipe_rec pipes[PIPE_SLOTS];

static inline uint32_t slot_of(uint64_t h, uint32_t n)
{
    h ^= h >> 17;
    h *= 0x9e3779b97f4a7c15ull;
    return (uint32_t)(h >> 40) & (n - 1);
}

void vkb_ll_cb_recorded(VkCommandBuffer cb, uint32_t cmds, size_t bytes, uint32_t draws, uint32_t disp, uint32_t copies,
                        const uint64_t *pl, uint32_t np)
{
    if (__builtin_expect(__atomic_load_n(&ll_off, __ATOMIC_RELAXED) != 0, 0) || !cb) return; /* off, or before the first device (nothing to lose yet) */
    cb_rec *r = &cbs[slot_of((uint64_t)(uintptr_t)cb, CB_SLOTS)];
    __atomic_store_n(&r->cb, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->t_ns = now_ns();
    r->cmds = cmds, r->bytes = bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)bytes, r->draws = draws, r->disp = disp, r->copies = copies;
    r->npipes = np > VKB_LL_PIPES ? VKB_LL_PIPES : np;
    for (uint32_t i = 0; i < r->npipes; i++) r->pipes[i] = pl[i];
    r->bridge = acc.bridge, r->nw = acc.nw;
    for (uint32_t i = 0; i < acc.nw && i < VKB_LL_WRITES; i++) r->w[i] = acc.w[i], r->wk[i] = acc.wk[i];
    __atomic_store_n(&r->cb, (uint64_t)(uintptr_t)cb, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------ what a command buffer writes */

void vkb_ll_cb_begin(void)
{
    acc.bridge = acc.nw = 0;
}

void vkb_ll_note_bridge_dispatch(VkCommandBuffer cb, uint32_t n)
{
    if (cb && cb == vkb_srv_replay_cb) acc.bridge += n;
}

void vkb_ll_note_write_image(VkCommandBuffer cb, uint64_t image, int kind)
{
    if (!image || !cb || cb != vkb_srv_replay_cb) return;
    for (uint32_t i = 0; i < acc.nw && i < VKB_LL_WRITES; i++)
        if (acc.w[i] == image) return;
    if (acc.nw < VKB_LL_WRITES) acc.w[acc.nw] = image, acc.wk[acc.nw] = (uint8_t)kind;
    acc.nw++; /* counted past the cap: "and n more" */
}

void vkb_ll_image_made(VkImage im, const VkImageCreateInfo *ci)
{
    if (__builtin_expect(__atomic_load_n(&ll_off, __ATOMIC_RELAXED) != 0, 0) || !im || !ci) return;
    img_rec *r = &imgs[slot_of((uint64_t)(uintptr_t)im, IMG_SLOTS)];
    __atomic_store_n(&r->h, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->w = ci->extent.width, r->ht = ci->extent.height, r->d = ci->extent.depth, r->fmt = (uint32_t)ci->format;
    r->usage = (uint32_t)ci->usage, r->mips = ci->mipLevels, r->layers = ci->arrayLayers;
    __atomic_store_n(&r->h, (uint64_t)(uintptr_t)im, __ATOMIC_RELEASE);
}

void vkb_ll_view_made(VkImageView v, VkImage im, VkFormat f)
{
    if (__builtin_expect(__atomic_load_n(&ll_off, __ATOMIC_RELAXED) != 0, 0) || !v) return;
    view_rec *r = &views[slot_of((uint64_t)(uintptr_t)v, VIEW_SLOTS)];
    __atomic_store_n(&r->h, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->image = (uint64_t)(uintptr_t)im, r->fmt = (uint32_t)f;
    __atomic_store_n(&r->h, (uint64_t)(uintptr_t)v, __ATOMIC_RELEASE);
}

void vkb_ll_fb_made(VkFramebuffer fb, const VkFramebufferCreateInfo *ci)
{
    if (__builtin_expect(__atomic_load_n(&ll_off, __ATOMIC_RELAXED) != 0, 0) || !fb || !ci) return;
    fb_rec *r = &fbs[slot_of((uint64_t)(uintptr_t)fb, FB_SLOTS)];
    __atomic_store_n(&r->h, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    /* an imageless framebuffer names its views at each begin (VkRenderPassAttachmentBeginInfo) */
    r->n = (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) || !ci->pAttachments ? 0 : ci->attachmentCount;
    if (r->n > FB_VIEWS) r->n = FB_VIEWS;
    for (uint32_t i = 0; i < r->n; i++) r->v[i] = (uint64_t)(uintptr_t)ci->pAttachments[i];
    __atomic_store_n(&r->h, (uint64_t)(uintptr_t)fb, __ATOMIC_RELEASE);
}

static int is_depth_format(uint32_t f)
{
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_S8_UINT ||
           f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

/* a view written as an attachment: its image noted (a view the table does not have: not named) */
static void note_view(VkCommandBuffer cb, uint64_t v, int depth)
{
    view_rec *r = &views[slot_of(v, VIEW_SLOTS)];
    if (!v || __atomic_load_n(&r->h, __ATOMIC_ACQUIRE) != v) return;
    uint64_t im = r->image;
    uint32_t f = r->fmt;
    if (__atomic_load_n(&r->h, __ATOMIC_ACQUIRE) != v) return;
    vkb_ll_note_write_image(cb, im, depth || is_depth_format(f) ? 2 : 1);
}

void vkb_ll_render_pass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi)
{
    if (!bi || !cb || cb != vkb_srv_replay_cb) return;
    for (const VkBaseInStructure *b = bi->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
            const VkRenderPassAttachmentBeginInfo *a = (const VkRenderPassAttachmentBeginInfo *)b;
            for (uint32_t i = 0; a->pAttachments && i < a->attachmentCount && i < FB_VIEWS; i++) note_view(cb, (uint64_t)(uintptr_t)a->pAttachments[i], 0);
            return;
        }
    uint64_t h = (uint64_t)(uintptr_t)bi->framebuffer;
    fb_rec *r = &fbs[slot_of(h, FB_SLOTS)];
    if (!h || __atomic_load_n(&r->h, __ATOMIC_ACQUIRE) != h) return;
    fb_rec c = *r;
    if (__atomic_load_n(&r->h, __ATOMIC_ACQUIRE) != h) return;
    for (uint32_t i = 0; i < c.n && i < FB_VIEWS; i++) note_view(cb, c.v[i], 0);
}

void vkb_ll_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    if (!ri || !cb || cb != vkb_srv_replay_cb) return;
    for (uint32_t i = 0; ri->pColorAttachments && i < ri->colorAttachmentCount; i++) note_view(cb, (uint64_t)(uintptr_t)ri->pColorAttachments[i].imageView, 0);
    if (ri->pDepthAttachment) note_view(cb, (uint64_t)(uintptr_t)ri->pDepthAttachment->imageView, 1);
    if (ri->pStencilAttachment) note_view(cb, (uint64_t)(uintptr_t)ri->pStencilAttachment->imageView, 1);
}

static int img_find(uint64_t h, img_rec *out)
{
    img_rec *r = &imgs[slot_of(h, IMG_SLOTS)];
    if (!h || __atomic_load_n(&r->h, __ATOMIC_ACQUIRE) != h) return 0;
    *out = *r;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&r->h, __ATOMIC_RELAXED) == h;
}

void vkb_ll_pipeline(VkPipeline p, const uint64_t *h, const uint32_t *stg, uint32_t nh, int compute, int writes)
{
    if (__builtin_expect(__atomic_load_n(&ll_off, __ATOMIC_RELAXED) != 0, 0) || !p) return;
    pipe_rec *r = &pipes[slot_of((uint64_t)(uintptr_t)p, PIPE_SLOTS)];
    __atomic_store_n(&r->p, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->nh = nh > 3 ? 3 : nh;
    for (uint32_t i = 0; i < r->nh; i++) r->h[i] = h[i], r->stg[i] = stg ? stg[i] : 0;
    r->compute = (uint32_t)compute;
    r->writes = writes;
    __atomic_store_n(&r->p, (uint64_t)(uintptr_t)p, __ATOMIC_RELEASE);
    if (__builtin_expect(__atomic_load_n(&vkb_rwho_on, __ATOMIC_RELAXED), 0)) vkb_rwho_pipeline((uint64_t)(uintptr_t)p, h, stg, nh); /* rwho's own table */
}

/* A copy of the table's entry for h: 1 if found (and not rewritten while read). */
static int cb_find(uint64_t h, cb_rec *out)
{
    cb_rec *r = &cbs[slot_of(h, CB_SLOTS)];
    if (!h || __atomic_load_n(&r->cb, __ATOMIC_ACQUIRE) != h) return 0;
    *out = *r;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&r->cb, __ATOMIC_RELAXED) == h;
}

/* The last recording of cb that ended well (server_conn.c's line for a failed vkEndCommandBuffer): 1 if the table has it */
int vkb_ll_cb_last(VkCommandBuffer cb, uint32_t *cmds, uint32_t *bytes, uint32_t *draws, uint32_t *disp, double *age_s)
{
    cb_rec c;
    if (!cb_find((uint64_t)(uintptr_t)cb, &c)) return 0;
    *cmds = c.cmds, *bytes = c.bytes, *draws = c.draws, *disp = c.disp;
    uint64_t now = now_ns();
    *age_s = now > c.t_ns ? (now - c.t_ns) / 1e9 : 0;
    return 1;
}

static int pipe_find(uint64_t h, pipe_rec *out)
{
    pipe_rec *r = &pipes[slot_of(h, PIPE_SLOTS)];
    if (!h || __atomic_load_n(&r->p, __ATOMIC_ACQUIRE) != h) return 0;
    *out = *r;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&r->p, __ATOMIC_RELAXED) == h;
}

/* ------------------------------------------------------------------ the submit path */

vkb_ll_sub *vkb_ll_submit(vkb_ll *l, int kind, VkQueue q, uint32_t n, const void *infos, VkFence f)
{
    uint32_t seq = __atomic_add_fetch(&l->n, 1, __ATOMIC_RELAXED);
    vkb_ll_sub *e = &l->ring[(seq - 1) & (VKB_LL_RING - 1)];
    __atomic_store_n(&e->seq, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    e->kind = (uint8_t)kind;
    e->r = VKB_LL_IN_DRIVER; /* the answer is stored when the call returns (vkb_ll_answer) */
    e->t_ns = now_ns();
    e->queue = (uint64_t)(uintptr_t)q;
    e->fence = (uint64_t)(uintptr_t)f;
    e->nbatch = (uint16_t)(n > 0xffff ? 0xffff : n);
    uint32_t ncb = 0, nw = 0, ns = 0, k = 0, kw = 0, ks = 0;
    uint64_t sem = 0, val = 0;
#define LL_W(s_, v_) do { if (kw < VKB_LL_SEMS) e->wsem[kw] = (uint64_t)(uintptr_t)(s_), e->wval[kw] = (v_), kw++; } while (0)
#define LL_S(s_, v_) do { if (ks < VKB_LL_SEMS) e->ssem[ks] = (uint64_t)(uintptr_t)(s_), e->sval[ks] = (v_), ks++; } while (0)
    if (kind == 0 || kind == 2) {
        /* VkSubmitInfo and VkBindSparseInfo: the semaphores' values (timelines) in a VkTimelineSemaphoreSubmitInfo */
        for (uint32_t i = 0; infos && i < n; i++) {
            const VkSubmitInfo *si = kind == 0 ? (const VkSubmitInfo *)infos + i : NULL;
            const VkBindSparseInfo *bi = kind == 2 ? (const VkBindSparseInfo *)infos + i : NULL;
            const void *next = si ? si->pNext : bi->pNext;
            uint32_t wc = si ? si->waitSemaphoreCount : bi->waitSemaphoreCount, sc = si ? si->signalSemaphoreCount : bi->signalSemaphoreCount;
            const VkSemaphore *ws = si ? si->pWaitSemaphores : bi->pWaitSemaphores, *ss = si ? si->pSignalSemaphores : bi->pSignalSemaphores;
            const VkTimelineSemaphoreSubmitInfo *ti = NULL;
            for (const VkBaseInStructure *b = next; b; b = b->pNext)
                if (b->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                    ti = (const VkTimelineSemaphoreSubmitInfo *)b;
                    break;
                }
            if (si) {
                ncb += si->commandBufferCount;
                for (uint32_t c = 0; c < si->commandBufferCount && k < VKB_LL_CBS; c++) e->cb[k++] = (uint64_t)(uintptr_t)si->pCommandBuffers[c];
            }
            nw += wc, ns += sc;
            for (uint32_t c = 0; ws && c < wc && kw < VKB_LL_SEMS; c++)
                LL_W(ws[c], ti && ti->pWaitSemaphoreValues && c < ti->waitSemaphoreValueCount ? ti->pWaitSemaphoreValues[c] : 0);
            for (uint32_t c = 0; ss && c < sc && ks < VKB_LL_SEMS; c++)
                LL_S(ss[c], ti && ti->pSignalSemaphoreValues && c < ti->signalSemaphoreValueCount ? ti->pSignalSemaphoreValues[c] : 0);
            if (!sem && sc && ss) {
                sem = (uint64_t)(uintptr_t)ss[0];
                if (ti && ti->signalSemaphoreValueCount && ti->pSignalSemaphoreValues) val = ti->pSignalSemaphoreValues[0];
            }
        }
    } else if (kind == 1) {
        const VkSubmitInfo2 *si = infos;
        for (uint32_t i = 0; si && i < n; i++) {
            ncb += si[i].commandBufferInfoCount, nw += si[i].waitSemaphoreInfoCount, ns += si[i].signalSemaphoreInfoCount;
            for (uint32_t c = 0; c < si[i].commandBufferInfoCount && k < VKB_LL_CBS; c++)
                e->cb[k++] = (uint64_t)(uintptr_t)si[i].pCommandBufferInfos[c].commandBuffer;
            for (uint32_t c = 0; si[i].pWaitSemaphoreInfos && c < si[i].waitSemaphoreInfoCount && kw < VKB_LL_SEMS; c++)
                LL_W(si[i].pWaitSemaphoreInfos[c].semaphore, si[i].pWaitSemaphoreInfos[c].value);
            for (uint32_t c = 0; si[i].pSignalSemaphoreInfos && c < si[i].signalSemaphoreInfoCount && ks < VKB_LL_SEMS; c++)
                LL_S(si[i].pSignalSemaphoreInfos[c].semaphore, si[i].pSignalSemaphoreInfos[c].value);
            if (!sem && si[i].signalSemaphoreInfoCount)
                sem = (uint64_t)(uintptr_t)si[i].pSignalSemaphoreInfos[0].semaphore, val = si[i].pSignalSemaphoreInfos[0].value;
        }
    }
#undef LL_W
#undef LL_S
    e->nw = (uint8_t)kw, e->ns = (uint8_t)ks;
    for (uint32_t c = k; c < VKB_LL_CBS; c++) e->cb[c] = 0;
    e->ncb = (uint16_t)(ncb > 0xffff ? 0xffff : ncb), e->nwait = (uint16_t)(nw > 0xffff ? 0xffff : nw), e->nsig = (uint16_t)(ns > 0xffff ? 0xffff : ns);
    e->sig_sem = sem, e->sig_val = val;
    __atomic_store_n(&e->seq, seq, __ATOMIC_RELEASE);
    return e;
}

/* A command buffer's last recording held work (draws, dispatches or copies): the cb table's entry read in place (no copy). */
static int cb_has_work(uint64_t h)
{
    cb_rec *r = &cbs[slot_of(h, CB_SLOTS)];
    if (!h || __atomic_load_n(&r->cb, __ATOMIC_ACQUIRE) != h) return 0;
    uint32_t w = __atomic_load_n(&r->draws, __ATOMIC_RELAXED) + __atomic_load_n(&r->disp, __ATOMIC_RELAXED) + __atomic_load_n(&r->copies, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return w && __atomic_load_n(&r->cb, __ATOMIC_RELAXED) == h;
}

static void keep_copy(vkb_ll_sub *dst, const vkb_ll_sub *e)
{
    uint32_t seq = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
    __atomic_store_n(&dst->seq, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    vkb_ll_sub c = *e;
    c.seq = 0;
    c.r = __atomic_load_n(&e->r, __ATOMIC_RELAXED);
    *dst = c;
    __atomic_store_n(&dst->seq, seq, __ATOMIC_RELEASE);
}

/* After the driver's answer (vkb_ll_answer, VKBRIDGE_LL_KEEP): the submission copied past the ring as its queue's newest, and among
 * the device's last VKB_LL_WORK with work. Plain stores and two atomics; the cb lookups read the table in place. A queue's slot is
 * claimed once (a device's queues are few); a queue is submitted to by one thread at a time (the app's external sync), so each slot
 * has one writer. */
void vkb_ll_keep(vkb_ll *l, const vkb_ll_sub *e)
{
    for (int i = 0; i < VKB_LL_QUEUES; i++) {
        uint64_t q = __atomic_load_n(&l->qh[i], __ATOMIC_ACQUIRE), z = 0;
        if (q == e->queue || (!q && __atomic_compare_exchange_n(&l->qh[i], &z, e->queue, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) ||
            z == e->queue) {
            keep_copy(&l->qlast[i], e);
            break;
        }
    }
    int work = 0;
    for (uint32_t c = 0; c < VKB_LL_CBS && c < e->ncb && !work; c++) work = cb_has_work(e->cb[c]);
    if (work) keep_copy(&l->work[__atomic_fetch_add(&l->wn, 1, __ATOMIC_RELAXED) & (VKB_LL_WORK - 1)], e);
}

static inline void done_add(vkb_ll *l, uint64_t h, uint64_t v, uint32_t after)
{
    vkb_ll_done *d = &l->done[__atomic_fetch_add(&l->dn, 1, __ATOMIC_RELAXED) & (VKB_LL_DONE - 1)];
    __atomic_store_n(&d->h, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    d->v = v, d->after = after;
    __atomic_store_n(&d->h, h, __ATOMIC_RELEASE);
}

/* A fence wait or status that answered VK_SUCCESS: each fence of a wait for all of them (or the only one) finished. */
void vkb_ll_fences_done(vkb_ll *l, uint32_t n, const VkFence *f, VkBool32 all)
{
    if (!f || !n || (!all && n > 1)) return;
    uint32_t after = __atomic_load_n(&l->n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n && i < 4; i++)
        if (f[i]) done_add(l, (uint64_t)(uintptr_t)f[i], 0, after);
}

void vkb_ll_sems_done(vkb_ll *l, const VkSemaphoreWaitInfo *wi)
{
    if (!wi || !wi->pSemaphores || !wi->pValues || (wi->semaphoreCount > 1 && (wi->flags & VK_SEMAPHORE_WAIT_ANY_BIT))) return;
    uint32_t after = __atomic_load_n(&l->n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < wi->semaphoreCount && i < 4; i++)
        if (wi->pSemaphores[i]) done_add(l, (uint64_t)(uintptr_t)wi->pSemaphores[i], wi->pValues[i], after);
}

/* ------------------------------------------------------------------ the record */

static const char *const kind_names[3] = {"vkQueueSubmit", "vkQueueSubmit2", "vkQueueBindSparse"};

static const char *stage_name(uint32_t s)
{
    switch (s) {
    case VK_SHADER_STAGE_VERTEX_BIT: return "vs";
    case VK_SHADER_STAGE_FRAGMENT_BIT: return "fs";
    case VK_SHADER_STAGE_COMPUTE_BIT: return "cs";
    case VK_SHADER_STAGE_GEOMETRY_BIT: return "gs";
    case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: return "tcs";
    case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: return "tes";
    default: return "stage";
    }
}

#define ADD(buf, n, ...)                                                                                       \
    do {                                                                                                       \
        if ((n) >= 0 && (size_t)(n) < sizeof(buf)) (n) += snprintf((buf) + (n), sizeof(buf) - (size_t)(n), __VA_ARGS__); \
    } while (0)

static int finished(const vkb_ll *l, const vkb_ll_sub *s)
{
    uint32_t dn = __atomic_load_n(&l->dn, __ATOMIC_ACQUIRE);
    for (uint32_t k = 0; k < VKB_LL_DONE && k < dn; k++) {
        const vkb_ll_done *d = &l->done[(dn - 1 - k) & (VKB_LL_DONE - 1)];
        uint64_t h = __atomic_load_n(&d->h, __ATOMIC_ACQUIRE);
        if (!h || d->after < s->seq) continue; /* said before this submission was recorded: of an earlier one */
        if (s->fence && h == s->fence && !d->v) return 1;
        if (s->sig_sem && h == s->sig_sem && s->sig_val && d->v >= s->sig_val) return 1;
        for (uint32_t j = 0; j < s->ns && j < VKB_LL_SEMS; j++)
            if (h == s->ssem[j] && s->sval[j] && d->v >= s->sval[j]) return 1;
    }
    return 0;
}

/* RWHO (server_rwho.c): a pipeline's stage hashes, "cs h-..." */
int vkb_ll_pipe_hashes(uint64_t p, char *out, size_t cap)
{
    pipe_rec r;
    int n = 0;
    out[0] = 0;
    if (!pipe_find(p, &r)) return 0;
    for (uint32_t k = 0; k < r.nh && n >= 0 && (size_t)n < cap; k++)
        n += snprintf(out + n, cap - (size_t)n, "%s%s h-%016llx", k ? " " : "", stage_name(r.stg[k]), (unsigned long long)r.h[k]);
    if (!r.nh) snprintf(out, cap, "stages not hashed");
    return 1;
}

#define LL_SNAP (VKB_LL_RING + VKB_LL_WORK + VKB_LL_QUEUES)
typedef struct snap {
    vkb_ll_sub s[LL_SNAP];
    int fin[LL_SNAP]; /* 1 a wait said so, 2 a later one on its queue finished */
    uint32_t n, first, total, kept; /* kept: of n, the older ones kept past the ring (first in s: oldest first) */
    uint8_t extra[LL_SNAP];         /* 1 kept for its work, 2 its queue's newest */
    /* a fault record's reads of the app's own timeline signals (0 not read; 1 reached, -1 not: the first signal short) */
    int8_t prog[LL_SNAP];
    uint64_t psem[LL_SNAP], pnow[LL_SNAP], pwant[LL_SNAP];
} snap;

/* A kept copy read whole (seq unchanged while read): 1 and *out, else 0 */
static int kept_read(const vkb_ll_sub *e, vkb_ll_sub *out)
{
    uint32_t seq = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
    if (!seq) return 0;
    *out = *e;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&e->seq, __ATOMIC_RELAXED) != seq) return 0;
    out->seq = seq;
    return 1;
}

/* The ring as it is now, oldest first. */
static void take(const vkb_ll *l, snap *sn)
{
    uint32_t total = __atomic_load_n(&l->n, __ATOMIC_ACQUIRE);
    uint32_t first = total > VKB_LL_RING ? total - VKB_LL_RING : 0;
    sn->n = 0;
    sn->total = total;
    for (uint32_t i = first; i < total; i++) {
        const vkb_ll_sub *e = &l->ring[i & (VKB_LL_RING - 1)];
        if (__atomic_load_n(&e->seq, __ATOMIC_ACQUIRE) != i + 1) continue;
        vkb_ll_sub c = *e;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&e->seq, __ATOMIC_RELAXED) != i + 1) continue; /* rewritten while read */
        sn->s[sn->n] = c;
        sn->fin[sn->n] = finished(l, &c);
        sn->prog[sn->n] = 0;
        sn->extra[sn->n] = 0;
        sn->n++;
    }
    /* the kept ones older than the ring's (VKBRIDGE_LL_KEEP), oldest first, before them */
    sn->kept = 0;
    if (l->keep) {
        vkb_ll_sub k[VKB_LL_WORK + VKB_LL_QUEUES];
        uint8_t kx[VKB_LL_WORK + VKB_LL_QUEUES];
        uint32_t nk = 0;
        for (int i = 0; i < VKB_LL_WORK + VKB_LL_QUEUES; i++) {
            vkb_ll_sub c;
            if (!kept_read(i < VKB_LL_WORK ? &l->work[i] : &l->qlast[i - VKB_LL_WORK], &c) || c.seq > first) continue; /* in the ring's */
            int dup = 0;
            for (uint32_t j = 0; j < nk && !dup; j++) dup = k[j].seq == c.seq;
            if (dup) continue;
            uint32_t at = nk; /* by seq, oldest first */
            while (at > 0 && k[at - 1].seq > c.seq) k[at] = k[at - 1], kx[at] = kx[at - 1], at--;
            k[at] = c, kx[at] = i < VKB_LL_WORK ? 1 : 2, nk++;
        }
        if (nk) {
            memmove(&sn->s[nk], &sn->s[0], sn->n * sizeof(sn->s[0]));
            memmove(&sn->fin[nk], &sn->fin[0], sn->n * sizeof(sn->fin[0]));
            memmove(&sn->prog[nk], &sn->prog[0], sn->n * sizeof(sn->prog[0]));
            memmove(&sn->extra[nk], &sn->extra[0], sn->n * sizeof(sn->extra[0]));
            for (uint32_t j = 0; j < nk; j++) sn->s[j] = k[j], sn->fin[j] = finished(l, &k[j]), sn->prog[j] = 0, sn->extra[j] = kx[j];
            sn->n += nk, sn->kept = nk;
        }
    }
    /* a submission on a queue finished: every earlier one on that queue did (a fence's signal covers them) */
    for (int i = (int)sn->n - 1; i >= 0; i--)
        if (sn->fin[i])
            for (int k = i - 1; k >= 0; k--)
                if (!sn->fin[k] && sn->s[k].queue == sn->s[i].queue) sn->fin[k] = 2;
}

/* A command buffer's table entry as text (its pipelines' stage hashes); 0 if the table has none for it. */
static int cb_text(uint64_t h, uint64_t sub_ns, char *line, size_t cap, int compact)
{
    int n = 0;
    cb_rec c;
    line[0] = 0;
    if (!cb_find(h, &c)) return 0;
#define ADDC(...)                                                                                        \
    do {                                                                                                 \
        if (n >= 0 && (size_t)n < cap) n += snprintf(line + n, cap - (size_t)n, __VA_ARGS__);           \
    } while (0)
    if (compact)
        ADDC("%u commands, %u draws, %u dispatches, %u copies to images", c.cmds, c.draws, c.disp, c.copies);
    else
        ADDC("command buffer %#llx: %u commands (%u bytes), %u draws, %u dispatches, %u copies to images", (unsigned long long)h, c.cmds,
             c.bytes, c.draws, c.disp, c.copies);
    if (c.t_ns > sub_ns) ADDC(" (recorded again after this submission: what it holds now)");
    for (uint32_t i = 0; i < c.npipes; i++) {
        pipe_rec p;
        ADDC("%s", i ? ", " : "; pipelines bound, last first: ");
        if (!pipe_find(c.pipes[i], &p)) {
            ADDC("%#llx", (unsigned long long)c.pipes[i]);
            continue;
        }
        ADDC("%s %#llx (", p.compute ? "compute" : "graphics", (unsigned long long)c.pipes[i]);
        for (uint32_t k = 0; k < p.nh; k++) ADDC("%s%s h-%016llx", k ? " " : "", stage_name(p.stg[k]), (unsigned long long)p.h[k]);
        if (!p.nh) ADDC("stages not hashed");
        ADDC(")");
        if (p.writes == 1) ADDC(" writes memory");
    }
    if (c.bridge) ADDC("; bridge: %u BC converter dispatch(es) of its own", c.bridge);
    static const char *const wkind[4] = {"image", "render target image", "depth/stencil target image", "BC destination image"};
    for (uint32_t i = 0; i < c.nw && i < VKB_LL_WRITES; i++) {
        img_rec im;
        ADDC("%s%s %#llx", i ? ", " : "; writes: ", wkind[c.wk[i] < 4 ? c.wk[i] : 0], (unsigned long long)c.w[i]);
        if (img_find(c.w[i], &im))
        {
            ADDC(" (%ux%u", im.w, im.ht);
            if (im.d > 1) ADDC("x%u", im.d);
            ADDC(", format %u, usage %#x, %u mip(s), %u layer(s))", im.fmt, im.usage, im.mips, im.layers);
        }
    }
    if (c.nw > VKB_LL_WRITES) ADDC(" and %u more", c.nw - VKB_LL_WRITES);
#undef ADDC
    return 1;
}

/* pfx: "loss record" or "hang record" */
static void say_cb(const char *pfx, uint32_t id, uint64_t h, uint64_t sub_ns)
{
    char line[1600];
    if (!cb_text(h, sub_ns, line, sizeof(line), 0)) {
        VKB_INFO("%s, device %u:     command buffer %#llx: no record (not a stream of the client's, or recorded long before)", pfx, id,
                 (unsigned long long)h);
        return;
    }
    VKB_INFO("%s, device %u:     %s", pfx, id, line);
}

/* The submissions of sn, newest last (the last LL_SHOW; the command buffers of the newest LL_SHOW_CB); when: "before the loss" */
static void say_subs(const char *pfx, uint32_t id, const snap *sn, uint64_t ref_ns, const char *when)
{
    uint32_t budget = LL_CB_LINES;
    uint32_t from = sn->n - sn->kept > LL_SHOW ? sn->n - LL_SHOW : sn->kept;
    if (sn->kept)
        VKB_INFO("%s, device %u:   older submissions kept (%u: the last ones with work - draws, dispatches, copies - and each queue's newest, "
                 "past the ring's %u; VKBRIDGE_LL_KEEP=0 off), oldest first:", pfx, id, sn->kept, VKB_LL_RING);
    for (uint32_t i = 0; i < sn->n; i++) {
        if (i >= sn->kept && i < from) continue;
        if (i == sn->kept && sn->kept) VKB_INFO("%s, device %u:   the newest, as the ring holds them:", pfx, id);
        const vkb_ll_sub *s = &sn->s[i];
        char sig[96] = "";
        if (s->sig_sem && s->sig_val) snprintf(sig, sizeof(sig), " (semaphore %#llx to %llu)", (unsigned long long)s->sig_sem, (unsigned long long)s->sig_val);
        char st[160];
        if (s->r == VKB_LL_IN_DRIVER) snprintf(st, sizeof(st), "still in the driver's vkQueueSubmit when this was written");
        else if (s->r) snprintf(st, sizeof(st), "the driver answered %d", s->r);
        else if (sn->prog[i])
            snprintf(st, sizeof(st), "%s: its timeline %#llx read at %llu, its signal to %llu %s", sn->prog[i] > 0 ? "finished" : "NOT finished",
                     (unsigned long long)sn->psem[i], (unsigned long long)sn->pnow[i], (unsigned long long)sn->pwant[i],
                     sn->prog[i] > 0 ? "reached" : "not reached");
        else snprintf(st, sizeof(st), "%s", sn->fin[i] == 1 ? "finished" : sn->fin[i] == 2 ? "finished (a later one on its queue did)" : "NOT seen finished");
        double before = ref_ns > s->t_ns ? (ref_ns - s->t_ns) / 1e9 : 0;
        VKB_INFO("%s, device %u:   submission %u of %u, %.3f s %s: %s, queue %#llx, %u batch(es), %u command buffer(s), "
                 "%u wait(s), %u signal(s)%s, fence %#llx: %s",
                 pfx, id, s->seq, sn->total, before, when, kind_names[s->kind < 3 ? s->kind : 0], (unsigned long long)s->queue, s->nbatch, s->ncb,
                 s->nwait, s->nsig, sig, (unsigned long long)s->fence, st);
        /* command buffers: of the newest LL_SHOW_CB, and of any submission not seen finished or made within LL_NEAR_NS of the
         * loss (a player log: the write fault's submission was 0.047 s old, 'finished', 12 command buffers, and got no lines);
         * at most LL_CB_LINES lines a record */
        int detail = i + LL_SHOW_CB >= sn->n || sn->extra[i] == 1 || !sn->fin[i] || sn->prog[i] < 0 || (ref_ns > s->t_ns && ref_ns - s->t_ns <= LL_NEAR_NS);
        uint32_t shown = 0;
        for (uint32_t c = 0; detail && c < VKB_LL_CBS && c < s->ncb; c++)
            if (s->cb[c]) {
                if (budget == 0) break;
                say_cb(pfx, id, s->cb[c], s->t_ns);
                budget--, shown++;
            }
        if (detail && s->ncb > shown)
            VKB_INFO("%s, device %u:     (%u more command buffer(s) not named%s)", pfx, id, s->ncb - shown,
                     budget == 0 ? ": the record's line budget is used" : "");
    }
}

/* The oldest submission of sn neither seen finished nor refused by the driver; -1 if none */
static int oldest_open(const snap *sn)
{
    for (uint32_t i = 0; i < sn->n; i++)
        if (!sn->fin[i] && (!sn->s[i].r || sn->s[i].r == VKB_LL_IN_DRIVER)) return (int)i;
    return -1;
}

/* The submissions, newest last; into sum (the report's line) the oldest not seen finished. */
static void say_record(vkb_ll *l, uint64_t ref_ns, const char *head, char *sum, size_t sum_cap)
{
    static snap sn; /* under say_lock */
    vkb_srv_table *t = l->t;
    uint32_t id = t->id;
    take(l, &sn);
    VKB_ERR("loss record, device %u (pid %d, %s): %s; what it was given, newest last: the last %u of %u submission(s) "
            "(\"finished\": a wait or fence status said so, or a later one on its queue did; the client answers finished fences "
            "itself, so NOT seen finished is no proof a job ran long)",
            id, t->proc ? t->proc->pid : 0, t->proc && t->proc->comm[0] ? t->proc->comm : "?", head, sn.n < LL_SHOW ? sn.n : LL_SHOW, sn.total);
    say_subs("loss record", id, &sn, ref_ns, "before the loss");
    int oldest = oldest_open(&sn);
    int n = 0;
    sum[0] = 0;
    if (oldest >= 0) {
        const vkb_ll_sub *s = &sn.s[oldest];
        double before = ref_ns > s->t_ns ? (ref_ns - s->t_ns) / 1e9 : 0;
        VKB_ERR("loss record, device %u:   the oldest submission not seen finished: %u of %u, %.3f s before the loss", id, s->seq, sn.total, before);
        if (n >= 0 && (size_t)n < sum_cap)
            n += snprintf(sum + n, sum_cap - (size_t)n, "submission %u of %u not seen finished (%.3f s before the loss, %u command buffer(s))", s->seq,
                          sn.total, before, s->ncb);
        cb_rec c;
        if (s->ncb && cb_find(s->cb[0], &c) && n >= 0 && (size_t)n < sum_cap)
            n += snprintf(sum + n, sum_cap - (size_t)n, ", its first: %u commands, %u draws, %u dispatches", c.cmds, c.draws, c.disp);
    } else {
        VKB_ERR("loss record, device %u:   every submission recorded was seen finished (or refused by the driver)", id);
        snprintf(sum, sum_cap, "%u submission(s), every one seen finished", sn.total);
    }
}

/* ------------------------------------------------------------------ the driver's fault report */

typedef struct query {
    vkb_ll *l;
    VkResult r;
    VkDeviceFaultCountsEXT counts;
    VkDeviceFaultInfoEXT info;
    VkDeviceFaultAddressInfoEXT addr[LL_FAULT_MAX];
    VkDeviceFaultVendorInfoEXT vend[LL_FAULT_MAX];
    uint64_t binary;
} query;

static void imitate(query *q)
{
    vkb_srv_table *t = q->l->t;
    if (test_mode == 2) {
        /* a player log: the driver faults inside its fault report (a driver query writing through 0x101) */
        PFN_vkGetPhysicalDeviceQueueFamilyProperties f = t->parent ? t->parent->real.vkGetPhysicalDeviceQueueFamilyProperties : NULL;
        if (f) f(t->physical, (uint32_t *)(uintptr_t)0x101, NULL);
        *(volatile int *)(uintptr_t)0x101 = 1; /* no query: fault here */
    }
    if (test_mode == 3)
        for (;;) {
            struct timespec ts = {0, 50000000};
            nanosleep(&ts, NULL);
        }
    q->r = VK_SUCCESS;
    q->counts.addressInfoCount = 1, q->counts.vendorInfoCount = 1, q->binary = 0;
    snprintf(q->info.description, sizeof(q->info.description), "imitated: a GPU page fault");
    q->addr[0].addressType = VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT;
    q->addr[0].reportedAddress = 0x7f1234560000ull;
    q->addr[0].addressPrecision = 4096;
    snprintf(q->vend[0].description, sizeof(q->vend[0].description), "imitated: job timeout");
    q->vend[0].vendorFaultCode = 4;
    q->vend[0].vendorFaultData = 0x58;
}

static void run_query(void *arg)
{
    query *q = arg;
    if (q->l->t->device_fault == 2) {
        imitate(q);
        return;
    }
    VkDevice dev = q->l->t->device;
    VkDeviceFaultCountsEXT c = {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    q->r = q->l->fault_info(dev, &c, NULL);
    if (q->r != VK_SUCCESS && q->r != VK_INCOMPLETE) return;
    q->binary = c.vendorBinarySize;
    if (c.addressInfoCount > LL_FAULT_MAX) c.addressInfoCount = LL_FAULT_MAX;
    if (c.vendorInfoCount > LL_FAULT_MAX) c.vendorInfoCount = LL_FAULT_MAX;
    c.vendorBinarySize = 0; /* its size only */
    q->info.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
    q->info.pAddressInfos = c.addressInfoCount ? q->addr : NULL;
    q->info.pVendorInfos = c.vendorInfoCount ? q->vend : NULL;
    q->info.pVendorBinaryData = NULL;
    q->r = q->l->fault_info(dev, &c, &q->info);
    q->counts = c;
}

static void printable(char *s, size_t cap)
{
    s[cap - 1] = 0;
    for (; *s; s++)
        if ((unsigned char)*s < 0x20 || (unsigned char)*s >= 0x7f || *s == '"') *s = '?';
}

static const char *addr_kind(VkDeviceFaultAddressTypeEXT k)
{
    static const char *const names[] = {"none", "read", "write", "execute", "pc unknown", "pc invalid", "pc fault"};
    return (unsigned)k < 7 ? names[k] : "?";
}

static void rw_loss(vkb_ll *l, uint64_t va, const char *what); /* RWHO (below) */

/* The driver's report (or why none), its lines; into sum the report's part. */
static void say_fault(vkb_ll *l, char *sum, size_t cap)
{
    vkb_srv_table *t = l->t;
    uint32_t id = t->id;
    const char *none = NULL;
    if (!l->driver_said) none = "no fault report asked for: the bridge took the device as lost, the driver did not say so";
    else if (t->device_fault == -1) none = "no fault report from the driver (VK_EXT_device_fault refused at vkCreateDevice)";
    else if (t->device_fault == -2) none = "no fault report from the driver (it lists VK_EXT_device_fault without its deviceFault feature)";
    else if (t->device_fault <= 0 || (t->device_fault == 1 && !l->fault_info))
        none = "no fault report from the driver (it does not offer VK_EXT_device_fault)";
    else if (!vkb_guard_armable()) none = "no fault report asked for: driver crash containment is off or used up";
    if (none) {
        VKB_ERR("loss record, device %u: %s", id, none);
        snprintf(sum, cap, "%s", none);
        return;
    }
    static query q; /* under say_lock */
    memset(&q, 0, sizeof(q));
    q.l = l;
    int sig = 0;
    int g = vkb_guard_run("vkGetDeviceFaultInfoEXT (the loss record)", LL_QUERY_S, run_query, &q, &sig);
    if (g != VKB_GUARD_DONE) {
        char why[200];
        if (g == VKB_GUARD_CRASHED)
            snprintf(why, sizeof(why), "the driver's fault report faulted (signal %d) and was stopped there", sig);
        else
            snprintf(why, sizeof(why), "the driver's fault report did not come back within %.0f s and was interrupted", LL_QUERY_S);
        VKB_ERR("loss record, device %u: %s: the device is left as it is (a lock the driver held stays held), its program's further "
                "calls are refused, the server goes on",
                id, why);
        snprintf(sum, cap, "%s", why);
        vkb_guard_contained_elsewhere("vkGetDeviceFaultInfoEXT", id);
        vkb_lost_stop(t, g == VKB_GUARD_CRASHED ? "its driver's fault report faulted" : "its driver's fault report did not come back");
        return;
    }
    if (q.r != VK_SUCCESS && q.r != VK_INCOMPLETE) {
        VKB_ERR("loss record, device %u: the driver's fault report: vkGetDeviceFaultInfoEXT answered %d", id, q.r);
        snprintf(sum, cap, "the driver's fault report: vkGetDeviceFaultInfoEXT answered %d", q.r);
        return;
    }
    printable(q.info.description, sizeof(q.info.description));
    VKB_ERR("loss record, device %u: the driver's fault report (VK_EXT_device_fault, %s): \"%s\", %u address(es), %u vendor record(s)%s", id,
            q.r == VK_SUCCESS ? "VK_SUCCESS" : "VK_INCOMPLETE", q.info.description, q.counts.addressInfoCount, q.counts.vendorInfoCount,
            "");
    if (q.binary) VKB_INFO("loss record, device %u:   and %llu bytes of vendor binary data (not read)", id, (unsigned long long)q.binary);
    int n = snprintf(sum, cap, "driver: \"%s\"", q.info.description);
    for (uint32_t i = 0; i < q.counts.addressInfoCount && i < LL_FAULT_MAX; i++) {
        VKB_INFO("loss record, device %u:   fault address %#llx (%s, precision %llu)", id, (unsigned long long)q.addr[i].reportedAddress,
                addr_kind(q.addr[i].addressType), (unsigned long long)q.addr[i].addressPrecision);
        vkb_hang_fault_addr(t, q.addr[i].reportedAddress); /* with the hang detector on: the buffer it falls in */
        if (i == 0 && n >= 0 && (size_t)n < cap)
            n += snprintf(sum + n, cap - (size_t)n, ", fault address %#llx (%s)", (unsigned long long)q.addr[i].reportedAddress,
                          addr_kind(q.addr[i].addressType));
    }
    for (uint32_t i = 0; i < q.counts.vendorInfoCount && i < LL_FAULT_MAX; i++) {
        printable(q.vend[i].description, sizeof(q.vend[i].description));
        VKB_INFO("loss record, device %u:   vendor: \"%s\" code %#llx data %#llx", id, q.vend[i].description,
                (unsigned long long)q.vend[i].vendorFaultCode, (unsigned long long)q.vend[i].vendorFaultData);
        if (i == 0 && n >= 0 && (size_t)n < cap)
            n += snprintf(sum + n, cap - (size_t)n, ", vendor \"%s\" code %#llx", q.vend[i].description, (unsigned long long)q.vend[i].vendorFaultCode);
    }
    /* RWHO (VKBRIDGE_RWHO=1): a read address, the pushes and pipelines of what the device was given */
    if (__atomic_load_n(&vkb_rwho_on, __ATOMIC_RELAXED) && vkb_rwho_installed(t)) {
        for (uint32_t i = 0; i < q.counts.addressInfoCount && i < LL_FAULT_MAX; i++)
            if (q.addr[i].addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT)
                rw_loss(l, q.addr[i].reportedAddress, "a read address in the driver's fault report (VK_EXT_device_fault)");
        for (uint32_t i = 0; i < q.counts.vendorInfoCount && i < LL_FAULT_MAX; i++) {
            const char *v = strstr(q.vend[i].description, "VA: 0x");
            if (v && strstr(q.vend[i].description, "Access type 0x2"))
                rw_loss(l, strtoull(v + 4, NULL, 16), "the driver's vendor record ('Access type 0x2: Read')");
        }
    }
    /* A GPU fault at an address: the next launch of this game gets the hang detector, which names the writer
     * (server_hang.c; God of War, a player log: the record alone could not). */
    if (q.counts.addressInfoCount) vkb_hang_arm_next(t, q.info.description);
}

static pthread_mutex_t say_lock = PTHREAD_MUTEX_INITIALIZER; /* one record at a time (the static buffers) */

/* 1: this one may be written (LL_MAX_RECORDS a run) */
static int record_take(void)
{
    int k = __atomic_add_fetch(&records, 1, __ATOMIC_RELAXED);
    if (k == LL_MAX_RECORDS + 1) VKB_WARN("loss records: %d written this run, no more", LL_MAX_RECORDS);
    return k <= LL_MAX_RECORDS;
}

static void write_record(vkb_ll *l, int query_driver)
{
    char rec_sum[300], fault_sum[400], line[760];
    pthread_mutex_lock(&say_lock);
    if (query_driver) {
        say_record(l, l->lost_ns, l->why, rec_sum, sizeof(rec_sum));
        say_fault(l, fault_sum, sizeof(fault_sum));
    } else {
        char head[300];
        snprintf(head, sizeof(head), "said lost (%s) and not confirmed before the device went (no fault report asked for)", l->said ? l->said : "?");
        say_record(l, l->said_ns, head, rec_sum, sizeof(rec_sum));
        snprintf(fault_sum, sizeof(fault_sum), "said lost, not confirmed");
    }
    pthread_mutex_unlock(&say_lock);
    snprintf(line, sizeof(line), "loss record: device %u, %s; %s", l->t->id, rec_sum, fault_sum);
    vkb_report_lost_cause(l->t->proc ? l->t->proc->pid : 0, line);
}

static void *helper_main(void *arg)
{
    vkb_ll *l = arg;
    /* the guard's time-out signal and the faults reach this thread whatever its creator blocked */
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGSEGV), sigaddset(&s, SIGBUS), sigaddset(&s, SIGILL), sigaddset(&s, SIGFPE);
    for (int k = SIGRTMIN; k <= SIGRTMAX; k++) sigaddset(&s, k);
    pthread_sigmask(SIG_UNBLOCK, &s, NULL);
    write_record(l, 1);
    __atomic_store_n(&l->helper, 2, __ATOMIC_RELEASE);
    return NULL;
}

/* ------------------------------------------------------------------ the hang record */

/* A GPU wait of VKB_HANG_REC_MS or more with the device not lost (vkb_lost_hang): the record's lines as a "hang record". A player
 * log (Cyberpunk 2077, Mali-G720 r49p1 on a MediaTek phone): 6-9 GPU hangs of 7-14 s per launch, each killed by the driver
 * (GROUP_ERROR_FATAL status 0x72), the driver failing vkd3d's timeline wait with -3 at 5.0 s; MediaTek's driver hides the loss and
 * rebuilds its queues, so the latch never fired and nothing named the job. Once per device per hang episode (waits of 5 s or more
 * less than HANG_EPISODE_S apart), at most HANG_PER_DEV episodes per device and HANG_MAX_RECORDS per server run (its own budget:
 * the loss records keep theirs). The ring is copied on the waiting thread (memory only, no driver call, no lock); the lines are
 * written on a new thread, which uses only that copy and the server-wide tables (the device may go meanwhile). Off with the loss
 * records (VKBRIDGE_LOST_REPORT=0). */
#define HANG_EPISODE_S 60
#define HANG_PER_DEV 2
#define HANG_MAX_RECORDS 6

static int hang_records; /* written this run */

/* A wait of a submission the record names, read on the waiting thread (the device is alive there): a timeline's value now,
 * and what has been submitted to signal it (server_wait.c's notes) */
typedef struct hang_wait {
    int read;          /* 1 the value was read; 0 not known as a timeline (binary, or made before the record noted types): not read;
                          < 0 the driver's answer to the read */
    uint64_t now;
    int sub_known;     /* server_wait.c notes submitted signals (wait_retry on) */
    uint64_t sub_v;    /* the highest value submitted to signal it (0: none) */
    double sub_age_s;
} hang_wait;

typedef struct hang_rec {
    snap sn;
    uint32_t id;
    int pid, by;
    char comm[32];
    char what[200];
    uint64_t t_ns, h, v;
    int w, o;                              /* the waited-for submission and the oldest one not seen finished (-1: none) */
    hang_wait ws[2][VKB_LL_SEMS];          /* their waits: [0] w's, [1] o's */
} hang_rec;

/* semaphores made as timelines, by handle (vkb_ll_sem_made); a slot another one took leaves the first not known (never read) */
#define SEM_SLOTS 4096
static uint64_t sem_tl[SEM_SLOTS];

void vkb_ll_sem_made(VkSemaphore s, int timeline)
{
    if (__builtin_expect(__atomic_load_n(&ll_off, __ATOMIC_RELAXED) != 0, 0) || !s) return;
    uint64_t h = (uint64_t)(uintptr_t)s;
    uint64_t *slot = &sem_tl[slot_of(h, SEM_SLOTS)];
    if (timeline) __atomic_store_n(slot, h, __ATOMIC_RELEASE);
    else if (__atomic_load_n(slot, __ATOMIC_ACQUIRE) == h) __atomic_store_n(slot, 0, __ATOMIC_RELEASE); /* a handle used again */
}

static int sem_is_timeline(uint64_t h)
{
    return h && __atomic_load_n(&sem_tl[slot_of(h, SEM_SLOTS)], __ATOMIC_ACQUIRE) == h;
}

/* server_wait.c's stuck-timeline lines: only a semaphore made as a timeline is read */
int vkb_ll_sem_timeline(uint64_t h)
{
    return sem_is_timeline(h);
}

static const char *sub_state(const snap *sn, int i)
{
    const vkb_ll_sub *s = &sn->s[i];
    if (s->r == VKB_LL_IN_DRIVER) return "still in the driver's vkQueueSubmit";
    if (s->r) return "refused by the driver";
    return sn->fin[i] == 1 ? "finished" : sn->fin[i] == 2 ? "finished (a later one on its queue did)" : "NOT seen finished";
}

/* What submission i waits for, one line a semaphore: a queue that waits on a signal nothing will send is told from a job that runs
 * (a timeline wait not reached, with nothing submitted to signal it: a wait-before-signal the app or the bridge never ends). */
static void say_waits(const hang_rec *r, int i, const hang_wait *hw, const char *whose)
{
    const snap *sn = &r->sn;
    const vkb_ll_sub *s = &sn->s[i];
    uint32_t id = r->id;
    if (!s->nwait) {
        VKB_INFO("hang record, device %u:     %s waits for no semaphore", id, whose);
        return;
    }
    for (uint32_t k = 0; k < s->nw && k < VKB_LL_SEMS; k++) {
        char line[700];
        int n = 0;
        uint64_t h = s->wsem[k], want = s->wval[k];
        ADD(line, n, "%s wait %u of %u: semaphore %#llx", whose, k + 1, s->nwait, (unsigned long long)h);
        /* in the ring: the submission that signals it (a timeline: the first to the value or past it; else the newest before this one) */
        int by = -1;
        for (uint32_t j = 0; j < sn->n; j++) {
            const vkb_ll_sub *x = &sn->s[j];
            for (uint32_t q = 0; q < x->ns && q < VKB_LL_SEMS; q++)
                if (x->ssem[q] == h) {
                    if (hw[k].read == 1 ? x->sval[q] >= want && by < 0 : x->seq < s->seq) by = (int)j;
                }
        }
        if (hw[k].read == 1) {
            ADD(line, n, " to %llu: a timeline now at %llu (%s)", (unsigned long long)want, (unsigned long long)hw[k].now,
                hw[k].now >= want ? "reached" : "NOT reached");
            if (hw[k].now < want) {
                if (!hw[k].sub_known)
                    ADD(line, n, "; what was submitted to signal it is not noted on this GPU (wait_retry off)");
                else if (hw[k].sub_v >= want)
                    ADD(line, n, "; a signal to %llu was submitted %.3f s before this record (its work not done)", (unsigned long long)hw[k].sub_v,
                        hw[k].sub_age_s);
                else if (hw[k].sub_v)
                    ADD(line, n, "; NOTHING submitted signals it to %llu (the highest submitted: %llu): the queue waits for a host signal "
                        "(vkSignalSemaphore) or a submission not made yet", (unsigned long long)want, (unsigned long long)hw[k].sub_v);
                else
                    ADD(line, n, "; NOTHING submitted signals it: the queue waits for a host signal (vkSignalSemaphore) or a submission "
                        "not made yet");
            }
        } else if (hw[k].read < 0)
            ADD(line, n, " to %llu: its value could not be read (the driver answered %d)", (unsigned long long)want, hw[k].read);
        else
            ADD(line, n, ": binary, or not known as a timeline (its value not read)");
        if (by >= 0)
            ADD(line, n, "; in the ring: submission %u of %u signals it%s (%s)", sn->s[by].seq, sn->total, by == i ? " (itself)" : "",
                sub_state(sn, by));
        else
            ADD(line, n, "; none of the last %u submission(s) signals it", sn->n);
        VKB_INFO("hang record, device %u:     %s", id, line);
    }
    if (s->nwait > VKB_LL_SEMS) VKB_INFO("hang record, device %u:     (%u more wait(s) not named)", id, s->nwait - VKB_LL_SEMS);
}

static void say_signals(const hang_rec *r, int i, char *out, size_t cap)
{
    const vkb_ll_sub *s = &r->sn.s[i];
    int n = 0;
    out[0] = 0;
#define ADDO(...)                                                                                        \
    do {                                                                                                 \
        if (n >= 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, __VA_ARGS__);            \
    } while (0)
    for (uint32_t k = 0; k < s->ns && k < VKB_LL_SEMS; k++) {
        if (s->sval[k]) ADDO("%s%#llx to %llu", k ? ", " : "; it signals ", (unsigned long long)s->ssem[k], (unsigned long long)s->sval[k]);
        else ADDO("%s%#llx", k ? ", " : "; it signals ", (unsigned long long)s->ssem[k]);
    }
    if (s->nsig > VKB_LL_SEMS) ADDO(" and %u more", s->nsig - VKB_LL_SEMS);
#undef ADDO
}

static void say_hang(hang_rec *r)
{
    const snap *sn = &r->sn;
    uint32_t id = r->id;
    VKB_ERR("hang record, device %u (pid %d, %s): %s; what the device was given, newest last: the last %u of %u submission(s) "
            "(\"finished\": a wait or fence status said so, or a later one on its queue did; written once per hang episode, "
            "the device not lost)",
            id, r->pid, r->comm[0] ? r->comm : "?", r->what, sn->n < LL_SHOW ? sn->n : LL_SHOW, sn->total);
    say_subs("hang record", id, sn, r->t_ns, "before this record");
    int w = r->w;
    char by[96] = "";
    if (r->by == 1) snprintf(by, sizeof(by), "by its fence %#llx", (unsigned long long)r->h);
    else if (r->by == 2) snprintf(by, sizeof(by), "by semaphore %#llx to %llu", (unsigned long long)r->h, (unsigned long long)r->v);
    if (w >= 0) {
        const vkb_ll_sub *s = &sn->s[w];
        char cbt[600] = "", sg[200];
        int has = s->ncb && s->cb[0] && cb_text(s->cb[0], s->t_ns, cbt, sizeof(cbt), 1);
        say_signals(r, w, sg, sizeof(sg));
        VKB_ERR("hang record, device %u:   the waited-for submission: %u of %u (%s), %.3f s before this record, %s; %u command buffer(s)%s%s; "
                "%u wait(s)%s", id, s->seq, sn->total, by, r->t_ns > s->t_ns ? (r->t_ns - s->t_ns) / 1e9 : 0,
                s->r == VKB_LL_IN_DRIVER ? "still in the driver's vkQueueSubmit" : sn->fin[w] ? "finished" : "NOT seen finished", s->ncb,
                has ? ", its first: " : "", cbt, s->nwait, sg);
        say_waits(r, w, r->ws[0], "its");
    } else if (r->by)
        VKB_ERR("hang record, device %u:   the waited-for work (%s) is not among the last %u submission(s): submitted earlier, or not "
                "submitted yet",
                id, by, sn->n);
    int o = r->o;
    if (o >= 0) {
        const vkb_ll_sub *s = &sn->s[o];
        char cbt[600] = "";
        int has = s->ncb && s->cb[0] && cb_text(s->cb[0], s->t_ns, cbt, sizeof(cbt), 1);
        VKB_INFO("hang record, device %u:   the oldest submission not seen finished: %u of %u, %.3f s before this record, %u command buffer(s)%s%s",
                 id, s->seq, sn->total, r->t_ns > s->t_ns ? (r->t_ns - s->t_ns) / 1e9 : 0, s->ncb, has ? ", its first: " : "", cbt);
        if (o != w) say_waits(r, o, r->ws[1], "the oldest's");
    } else
        VKB_INFO("hang record, device %u:   every submission recorded was seen finished (or refused by the driver)", id);
    char nl[320];
    if (vkb_descrec_nulls_line(id, nl, sizeof(nl)) > 0) VKB_INFO("hang record, device %u:   %s", id, nl);
}

/* On the waiting thread: the waits of submission i read (only timelines; a read is what the wait's own loop does anyway) */
static void read_waits(const vkb_ll_sub *s, hang_wait *hw, VkDevice d, PFN_vkGetSemaphoreCounterValue gv)
{
    for (uint32_t k = 0; k < s->nw && k < VKB_LL_SEMS; k++) {
        memset(&hw[k], 0, sizeof(hw[k]));
        uint64_t h = s->wsem[k];
        if (!sem_is_timeline(h) || !gv || !d) continue;
        uint64_t v = 0;
        VkResult rr = gv(d, (VkSemaphore)(uintptr_t)h, &v);
        hw[k].read = rr == VK_SUCCESS ? 1 : (rr < 0 ? (int)rr : -1);
        hw[k].now = v;
        hw[k].sub_known = vkb_wait_sig_submitted(h, &hw[k].sub_v, &hw[k].sub_age_s);
    }
}

static void *hang_main(void *arg)
{
    hang_rec *r = arg;
    pthread_mutex_lock(&say_lock); /* not mixed with a loss record's lines */
    say_hang(r);
    pthread_mutex_unlock(&say_lock);
    free(r);
    return NULL;
}

void vkb_ll_hang(vkb_ll *l, const char *what, uint64_t h, uint64_t v, int by, VkDevice d, PFN_vkGetSemaphoreCounterValue gv)
{
    if (!l || __atomic_load_n(&l->reported, __ATOMIC_ACQUIRE)) return; /* lost: the loss record's */
    uint64_t now = now_ns(), prev = __atomic_exchange_n(&l->hang_last_ns, now, __ATOMIC_ACQ_REL);
    if (prev && now - prev < (uint64_t)HANG_EPISODE_S * 1000000000ull) return; /* the same episode */
    if (__atomic_add_fetch(&l->hang_n, 1, __ATOMIC_RELAXED) > HANG_PER_DEV) return;
    int k = __atomic_add_fetch(&hang_records, 1, __ATOMIC_RELAXED);
    if (k == HANG_MAX_RECORDS + 1) VKB_WARN("hang records: %d written this run, no more", HANG_MAX_RECORDS);
    if (k > HANG_MAX_RECORDS) return;
    hang_rec *r = calloc(1, sizeof(*r));
    if (!r) return;
    take(l, &r->sn);
    vkb_srv_table *t = l->t;
    r->id = t->id;
    r->pid = t->proc ? t->proc->pid : 0;
    snprintf(r->comm, sizeof(r->comm), "%s", t->proc ? t->proc->comm : "");
    snprintf(r->what, sizeof(r->what), "%s", what ? what : "a GPU wait");
    r->t_ns = now, r->h = h, r->v = v, r->by = by;
    /* the submission the wait was for: the newest with its fence (a fence is reset before it is submitted again), or the first
     * with a signal that takes the timeline to the value waited for (any of its signals: DXVK's may not be the first) */
    r->w = -1;
    for (uint32_t i = 0; i < r->sn.n && by; i++) {
        const vkb_ll_sub *s = &r->sn.s[i];
        if (by == 1 && s->fence == h) r->w = (int)i;
        if (by == 2 && r->w < 0) {
            int hit = s->sig_sem == h && s->sig_val >= v;
            for (uint32_t j = 0; !hit && j < s->ns && j < VKB_LL_SEMS; j++) hit = s->ssem[j] == h && s->sval[j] >= v;
            if (hit) r->w = (int)i;
        }
    }
    r->o = oldest_open(&r->sn);
    if (r->w >= 0) read_waits(&r->sn.s[r->w], r->ws[0], d, gv);
    if (r->o >= 0 && r->o != r->w) read_waits(&r->sn.s[r->o], r->ws[1], d, gv);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &a, hang_main, r) != 0) {
        VKB_WARN("hang record, device %u: no thread for it", r->id);
        free(r);
    }
    pthread_attr_destroy(&a);
}

/* ------------------------------------------------------------------ the fault record */

/* A GPU fault the driver logs and then hides (it keeps the device): the same RE8 write faults on a tablet (Mali-G925
 * r49p1: 'W mali ... GROUP_ERROR_FATAL', 'sideband(0xa0a00), status(0x270003c1)'; 1096 in one session, then a stale picture) and our
 * Tab S10+ (Mali-G720 r44p1, MediaTek: '[MTK_SUPPRESS_DEVICE_LOST] broadcast_queues_reinitialize by vkQueueSubmit2KHR ... tag as
 * needs_reinitialization', logged inside this server; 102 in one RE8 run) as on a player's POCO X6 Pro (Mali-G615 r44p1, a loss
 * the loss record caught but could not name). Where the driver hides the loss, the latch never fires: the driver's own log line
 * is the event. Read in this process (Android 11+: liblog's process logger, every library's lines, the driver's included, pass
 * through it and go on to logcat unchanged; the cost is a tag compare and three substring searches per line of anyone's log,
 * nothing on the submit path).
 * Per device a burst is lines less than FAULT_BURST_NS apart; a record on its first line, at most FAULT_MAX_RECORDS a server run; past
 * those a count line at most every 10 s (fault_count).
 * On the line's thread (the driver's, maybe inside its own call): memory only (the ring copied, the line copied) and a new thread.
 * That thread reads the timelines the app's submissions signal (vkd3d-proton signals its queue's timeline on every submission;
 * DXVK 2 too), beneath every layer and under the crash guard: a submission whose signal is not reached was RUNNING (or waiting) at
 * the line, not guessed from a later one. The device: the line thread's own (a driver line inside a call on our request thread),
 * else every device with a submission less than FAULT_NEAR_NS old. Off with the loss records (VKBRIDGE_LOST_REPORT=0).
 * Host tests: VKBRIDGE_TEST_DRIVER_LOG=<n>[,<m>...|<a>-<b>]:<tag>:<text> hands <text> to the reader after the device's n-th
 * submission (on the submitting thread); VKBRIDGE_TEST_FAULT_BURST_MS: the burst gap. */
#define FAULT_MAX_RECORDS 8
#define FAULT_NEAR_NS 1000000000ull
#define FAULT_DEVS 4
#define FAULT_LINE 240
#define REG_MAX 64

static int fault_records; /* written this run */
#define FAULT_HELPER_RECORDS 2
static int fault_helper_records; /* a helper's records this run (asked for, kept or not) */

/* A helper beside the game (overlay, compositor, Steam and its web helper, X): a process-wide driver line is given to every device
 * with recent work, and on a Mali-G925 tablet (Elden Ring, 12-04) the overlay's device (mangoapp) took half of the 8 records while
 * the driver's own report named the game's. Helpers get at most FAULT_HELPER_RECORDS a run, on top of the game's FAULT_MAX_RECORDS. */
static int fault_helper(const vkb_srv_table *t)
{
    static const char *const exact[] = {"mangoapp", "mangohud", "steam", "steamwebhelper", "Xwayland", "plasmashell", "wineserver",
                                        "FEXServer", "vulkaninfo"};
    static const char *const prefix[] = {"gamescope", "kwin", "mangoapp", "steamwebhelpe"};
    const char *comm = t && t->proc ? t->proc->comm : NULL;
    if (!comm || !comm[0]) return 0;
    if (test_helper_comm[0] && !strcmp(comm, test_helper_comm)) return 1;
    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++)
        if (!strcmp(comm, exact[i])) return 1;
    for (size_t i = 0; i < sizeof(prefix) / sizeof(prefix[0]); i++)
        if (!strncmp(comm, prefix[i], strlen(prefix[i]))) return 1;
    return 0;
}
static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;
static vkb_ll *reg[REG_MAX]; /* the live devices' records (a device past REG_MAX is not looked at) */

typedef struct fault_rec {
    snap sn;
    vkb_ll *l;
    uint32_t id, burst;
    int pid;
    char comm[32], tag[48], line[FAULT_LINE];
    uint64_t t_ns;
    int shared; /* the line came on a thread of no device: process-wide, given to every device with recent work */
} fault_rec;

typedef struct sem_read {
    PFN_vkGetSemaphoreCounterValue gv;
    VkDevice d;
    uint64_t h, v;
    VkResult r;
} sem_read;

static void run_read(void *arg)
{
    sem_read *q = arg;
    q->r = q->gv(q->d, (VkSemaphore)(uintptr_t)q->h, &q->v);
}

/* The submission's command buffer that says most about writing memory (a pipeline that writes, the bridge's own dispatches, an
 * image written), else its first: index into s->cb, -1 none */
static int telling_cb(const vkb_ll_sub *s)
{
    int first = -1;
    for (uint32_t c = 0; c < VKB_LL_CBS && c < s->ncb; c++) {
        cb_rec r;
        if (!s->cb[c]) continue;
        if (first < 0) first = (int)c;
        if (!cb_find(s->cb[c], &r)) continue;
        if (r.bridge || r.nw) return (int)c;
        for (uint32_t i = 0; i < r.npipes; i++) {
            pipe_rec p;
            if (pipe_find(r.pipes[i], &p) && p.writes == 1) return (int)c;
        }
    }
    return first;
}

static void say_fault_rec(fault_rec *r, double read_ms, int reads, int unread, const char *why)
{
    snap *sn = &r->sn;
    uint32_t id = r->id;
    VKB_ERR("fault record, device %u (pid %d, %s): the driver logged a GPU fault (tag %s) and did not give the device up: \"%s\"; "
            "burst %u on this device (a record on its first line, at most %d a run); what it was given, newest last: the last %u of %u "
            "submission(s) (\"finished\" / \"NOT finished: its timeline ... read at\": the app's own timeline signal read %.1f ms after the "
            "line; otherwise as in a loss record: a wait said so, or a later one on its queue did)",
            id, r->pid, r->comm[0] ? r->comm : "?", r->tag[0] ? r->tag : "?", r->line, r->burst, FAULT_MAX_RECORDS,
            sn->n < LL_SHOW ? sn->n : LL_SHOW, sn->total, read_ms);
    if (r->shared)
        VKB_ERR("fault record, device %u (pid %d, %s): a process-wide driver line: this device may not be the one that faulted (see the "
                "'fault line' line before it for every device it was given to)", id, r->pid, r->comm[0] ? r->comm : "?");
    say_subs("fault record", id, sn, r->t_ns, "before the line");
    uint64_t qs[8];
    int nq = 0, any = 0;
    for (uint32_t i = 0; i < sn->n; i++) {
        const vkb_ll_sub *s = &sn->s[i];
        if (sn->prog[i] >= 0) continue;
        int seen = 0;
        for (int k = 0; k < nq; k++) seen |= qs[k] == s->queue;
        if (seen) continue; /* the oldest not reached on each queue is the one running; the later ones wait behind it */
        if (nq < 8) qs[nq++] = s->queue;
        any = 1;
        char cbt[1200] = "";
        int c = telling_cb(s), has = c >= 0 && cb_text(s->cb[c], s->t_ns, cbt, sizeof(cbt), 1);
        VKB_ERR("fault record, device %u:   running at the event: submission %u of %u (queue %#llx, %.3f s before the line, %u command "
                "buffer(s), %u wait(s)): its timeline %#llx read at %llu, its signal to %llu not reached%s%s%s",
                id, s->seq, sn->total, (unsigned long long)s->queue, r->t_ns > s->t_ns ? (r->t_ns - s->t_ns) / 1e9 : 0, s->ncb, s->nwait,
                (unsigned long long)sn->psem[i], (unsigned long long)sn->pnow[i], (unsigned long long)sn->pwant[i],
                has ? (c == 0 ? "; its first: " : "; its command buffer that writes: ") : "", cbt, s->nwait ? " (it may be waiting, not running: see its waits)" : "");
    }
    if (!any)
        VKB_ERR("fault record, device %u:   no submission read as running (%d timeline read(s); %d submission(s) with no timeline signal, judged "
                "as in a loss record)%s%s", id, reads, unread, why[0] ? ": " : "", why);
}

/* The app's own timeline signals of sn's submissions read back (beneath every layer, under the crash guard): prog[i] 1 reached,
 * -1 not (RUNNING or waiting at the read); a submission read finished makes the earlier ones on its queue finished. The fault
 * record's and RWHO's. */
static void read_progress(vkb_ll *l, uint32_t id, snap *sn, int *reads_out, int *unread_out, char *why, size_t whycap)
{
    vkb_srv_set_current_table(l->t); /* a driver call off a request thread: its device's table (server_async.c) */
    int reads = 0, unread = 0, stop = 0;
    why[0] = 0;
    uint64_t seen_h[16], seen_v[16];
    int nseen = 0;
    for (uint32_t i = 0; i < sn->n && !stop; i++) {
        const vkb_ll_sub *s = &sn->s[i];
        if (s->r) continue; /* refused, or still in the driver's call */
        int tl = 0;
        for (uint32_t k = 0; k < s->ns && k < VKB_LL_SEMS && !stop; k++) {
            uint64_t h = s->ssem[k], want = s->sval[k], v = 0;
            if (!want || !sem_is_timeline(h)) continue;
            tl = 1;
            int known = 0;
            for (int j = 0; j < nseen && !known; j++)
                if (seen_h[j] == h) v = seen_v[j], known = 1;
            if (!known) {
                if (!l->sem_value || !l->t || !l->t->device) {
                    snprintf(why, whycap, "the timelines' values cannot be read here");
                    stop = 1;
                    break;
                }
                sem_read q = {l->sem_value, l->t->device, h, 0, VK_ERROR_UNKNOWN};
                int sig = 0, g = VKB_GUARD_DONE;
                if (vkb_guard_armable()) g = vkb_guard_run("vkGetSemaphoreCounterValue (the fault record)", LL_QUERY_S, run_read, &q, &sig);
                else run_read(&q);
                if (g != VKB_GUARD_DONE) {
                    snprintf(why, whycap, "a timeline read %s", g == VKB_GUARD_CRASHED ? "faulted in the driver" : "did not come back");
                    vkb_guard_contained_elsewhere("vkGetSemaphoreCounterValue", id);
                    vkb_lost_stop(l->t, g == VKB_GUARD_CRASHED ? "its fault record's timeline read faulted" : "its fault record's timeline read did not come back");
                    stop = 1;
                    break;
                }
                if (q.r != VK_SUCCESS) {
                    snprintf(why, whycap, "a timeline read answered %d", q.r);
                    stop = 1;
                    break;
                }
                reads++;
                v = q.v;
                if (nseen < 16) seen_h[nseen] = h, seen_v[nseen] = v, nseen++;
            }
            if (!sn->prog[i] || v < want) sn->psem[i] = h, sn->pnow[i] = v, sn->pwant[i] = want;
            if (v < want) {
                sn->prog[i] = -1;
                break;
            }
            sn->prog[i] = 1;
        }
        if (!tl) unread++;
    }
    vkb_srv_set_current_table(NULL);
    *reads_out = reads, *unread_out = unread;
    /* a submission read finished: the earlier ones on its queue, with no read of their own, did too */
    for (int i = (int)sn->n - 1; i >= 0; i--)
        if (sn->prog[i] > 0)
            for (int k = i - 1; k >= 0; k--)
                if (!sn->prog[k] && !sn->fin[k] && sn->s[k].queue == sn->s[i].queue) sn->fin[k] = 2;
}

/* The driver's own fault report at a fault record (VK_EXT_device_fault): the GPU fault line's 'sideband' is a 32-bit value
 * whose meaning is not settled (a Mali-G925 tablet, Elden Ring 12-04: the same data-like values in every start, 0x7f7f800 most),
 * so each record asks the driver once, as the loss record does at a loss, under the same crash guard and time limit. One line:
 * the description, each address with its kind and precision, each vendor record; with the hang detector on, the buffer the
 * address falls in (vkb_hang_fault_addr). Off-cost: nothing until a fault line, at most FAULT_MAX_RECORDS asks a run; none after
 * a report faulted or did not come back. Called under say_lock. */
static int report_off; /* a report faulted or hung: no more asks this run */

static void fault_report(vkb_ll *l, uint32_t id)
{
    vkb_srv_table *t = l->t;
    if (!t || t->device_fault <= 0 || (t->device_fault == 1 && !l->fault_info)) return; /* the driver does not offer it: nothing to say */
    if (__atomic_load_n(&report_off, __ATOMIC_RELAXED)) return;
    if (!vkb_guard_armable()) {
        VKB_ERR("fault record, device %u: the driver's fault report not asked for: driver crash containment is off or used up", id);
        return;
    }
    static query q; /* under say_lock */
    memset(&q, 0, sizeof(q));
    q.l = l;
    int sig = 0;
    vkb_srv_set_current_table(t);
    int g = vkb_guard_run("vkGetDeviceFaultInfoEXT (the fault record)", LL_QUERY_S, run_query, &q, &sig);
    vkb_srv_set_current_table(NULL);
    if (g != VKB_GUARD_DONE) {
        __atomic_store_n(&report_off, 1, __ATOMIC_RELAXED);
        if (g == VKB_GUARD_CRASHED)
            VKB_ERR("fault record, device %u: the driver's fault report faulted (signal %d) and was stopped there; no more reports asked "
                    "for this run", id, sig);
        else
            VKB_ERR("fault record, device %u: the driver's fault report did not come back within %.0f s and was interrupted; no more "
                    "reports asked for this run", id, LL_QUERY_S);
        vkb_guard_contained_elsewhere("vkGetDeviceFaultInfoEXT", id);
        return;
    }
    if (q.r != VK_SUCCESS && q.r != VK_INCOMPLETE) {
        VKB_ERR("fault record, device %u: the driver's fault report: vkGetDeviceFaultInfoEXT answered %d", id, q.r);
        return;
    }
    char line[1400];
    printable(q.info.description, sizeof(q.info.description));
    int n = snprintf(line, sizeof(line), "\"%s\", %u address(es), %u vendor record(s), %llu bytes of vendor binary data", q.info.description,
                     q.counts.addressInfoCount, q.counts.vendorInfoCount, (unsigned long long)q.binary);
    for (uint32_t i = 0; i < q.counts.addressInfoCount && i < LL_FAULT_MAX && n >= 0 && (size_t)n < sizeof(line); i++)
        n += snprintf(line + n, sizeof(line) - (size_t)n, "; address %#llx (%s, precision %llu)", (unsigned long long)q.addr[i].reportedAddress,
                      addr_kind(q.addr[i].addressType), (unsigned long long)q.addr[i].addressPrecision);
    for (uint32_t i = 0; i < q.counts.vendorInfoCount && i < LL_FAULT_MAX && n >= 0 && (size_t)n < sizeof(line); i++) {
        printable(q.vend[i].description, sizeof(q.vend[i].description));
        n += snprintf(line + n, sizeof(line) - (size_t)n, "; vendor \"%s\" code %#llx data %#llx", q.vend[i].description,
                      (unsigned long long)q.vend[i].vendorFaultCode, (unsigned long long)q.vend[i].vendorFaultData);
    }
    VKB_ERR("fault record, device %u: the driver's fault report (VK_EXT_device_fault, %s): %s", id, q.r == VK_SUCCESS ? "VK_SUCCESS" : "VK_INCOMPLETE",
            line);
    for (uint32_t i = 0; i < q.counts.addressInfoCount && i < LL_FAULT_MAX; i++) vkb_hang_fault_addr(t, q.addr[i].reportedAddress);
}

static void *fault_main(void *arg)
{
    fault_rec *r = arg;
    vkb_ll *l = r->l;
    snap *sn = &r->sn;
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGSEGV), sigaddset(&ss, SIGBUS), sigaddset(&ss, SIGILL), sigaddset(&ss, SIGFPE);
    for (int k = SIGRTMIN; k <= SIGRTMAX; k++) sigaddset(&ss, k);
    pthread_sigmask(SIG_UNBLOCK, &ss, NULL);
    uint64_t t0 = now_ns();
    int reads = 0, unread = 0;
    char why[200];
    read_progress(l, r->id, sn, &reads, &unread, why, sizeof(why));
    double read_ms = (t0 - r->t_ns) / 1e6;
    pthread_mutex_lock(&say_lock);
    say_fault_rec(r, read_ms, reads, unread, why);
    fault_report(l, r->id);
    pthread_mutex_unlock(&say_lock);
    __atomic_sub_fetch(&l->fhelper, 1, __ATOMIC_RELEASE);
    free(r);
    return NULL;
}

/* Past the record cap the game's fault lines stay visible while it runs: the totals, at most once every 10 s (the line at the device's
 * end never comes when the session is stopped or killed). Under reg_lock. */
static void fault_count(vkb_ll *l, uint64_t now)
{
    if (__atomic_load_n(&fault_records, __ATOMIC_RELAXED) <= FAULT_MAX_RECORDS || fault_helper(l->t)) return;
    if (l->fe_count_ns && now - l->fe_count_ns < fault_count_ns) return;
    VKB_WARN("fault lines on device %u so far: %u in %u burst(s), %u line(s) and %u burst(s) since the last count", l->t->id, l->fe_lines,
             l->fe_bursts, l->fe_lines - l->fe_count_lines, l->fe_bursts - l->fe_count_bursts);
    l->fe_count_ns = now;
    l->fe_count_lines = l->fe_lines;
    l->fe_count_bursts = l->fe_bursts;
}

/* under reg_lock; 1 when it starts a record */
static int fault_dev(vkb_ll *l, const char *tag, const char *msg, uint64_t now, int shared)
{
    uint64_t prev = l->fe_last_ns;
    l->fe_last_ns = now;
    l->fe_lines++;
    if (prev && now - prev < fault_burst_ns) { /* the same burst */
        fault_count(l, now);
        return 0;
    }
    l->fe_bursts++;
    if (__atomic_load_n(&l->reported, __ATOMIC_ACQUIRE)) return 0; /* lost: the loss record's */
    if (fault_helper(l->t)) { /* a helper's records come out of its own 2, never the game's */
        int hk = __atomic_add_fetch(&fault_helper_records, 1, __ATOMIC_RELAXED);
        if (hk == FAULT_HELPER_RECORDS + 1)
            VKB_WARN("fault records: helper processes had their %d this run (overlay, compositor, Steam; their fault lines are still "
                     "counted): the rest is the game's", FAULT_HELPER_RECORDS);
        if (hk > FAULT_HELPER_RECORDS) return 0;
    } else { /* the game's 8 are the game's: a helper's records do not count against them (12-04 Elden Ring: mangoapp's 2 left the
              * game 6, and its next fault burst, a cutscene, had no record) */
        int k = __atomic_add_fetch(&fault_records, 1, __ATOMIC_RELAXED);
        if (k == FAULT_MAX_RECORDS + 1)
            VKB_WARN("fault records: %d written this run, no more (the driver's fault lines are still counted)", FAULT_MAX_RECORDS);
        if (k > FAULT_MAX_RECORDS) {
            fault_count(l, now);
            return 0;
        }
    }
    fault_rec *r = calloc(1, sizeof(*r));
    if (!r) return 0;
    take(l, &r->sn);
    vkb_srv_table *t = l->t;
    r->l = l;
    r->id = t->id;
    r->pid = t->proc ? t->proc->pid : 0;
    snprintf(r->comm, sizeof(r->comm), "%s", t->proc ? t->proc->comm : "");
    snprintf(r->tag, sizeof(r->tag), "%s", tag ? tag : "");
    snprintf(r->line, sizeof(r->line), "%s", msg);
    printable(r->tag, sizeof(r->tag));
    printable(r->line, sizeof(r->line));
    r->t_ns = now;
    r->burst = l->fe_bursts;
    r->shared = shared;
    l->fe_records++;
    __atomic_add_fetch(&l->fhelper, 1, __ATOMIC_ACQ_REL);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &a, fault_main, r) != 0) {
        __atomic_sub_fetch(&l->fhelper, 1, __ATOMIC_RELEASE);
        free(r);
        pthread_attr_destroy(&a);
        return 0;
    }
    pthread_attr_destroy(&a);
    return 1;
}

/* ------------------------------------------------------------------ RWHO (server_rwho.c; VKBRIDGE_RWHO=1, off by default) */

/* A GPU READ fault the driver logs: 'sideband(<VA>), status(<S>)' (Mali r49p1, its own log message right after the
 * 'GROUP_ERROR_FATAL' one; S: bits 0-7 the exception, 0xc1 TRANSLATION_FAULT; bits 8-9 the access, 2 read, 3 write), or a loss
 * record's VK_EXT_device_fault read address. Per device a record names, for the submissions in flight (the app's timelines read
 * back as for the fault record), the pipelines bound and the pushed values equal to the VA (server_rwho.c). The same 64-byte line
 * on the same device again within the burst gap is counted, not recorded; at most VKBRIDGE_RWHO_MAX records a run. */
#define RW_SUBS 6
static int rw_records; /* written this run */

typedef struct rw_job {
    snap sn;
    vkb_ll *l;
    uint32_t id;
    int pid;
    char comm[32], tag[48], line[FAULT_LINE];
    uint64_t va, t_ns;
    uint32_t status;
} rw_job;

static int rw_take(void)
{
    int k = __atomic_add_fetch(&rw_records, 1, __ATOMIC_RELAXED);
    if (k == vkb_rwho_max() + 1) VKB_WARN("rwho: %d records written this run, no more (READ fault lines still counted)", vkb_rwho_max());
    return k <= vkb_rwho_max();
}

/* The submissions to look at, oldest first: those whose timeline signal was read not reached (the oldest on each queue RUNNING,
 * the later ones queued behind it); else those not seen finished; else the newest finished within LL_NEAR_NS of ref_ns. Only
 * those with command buffers. */
static uint32_t rw_pick(const snap *sn, uint64_t ref_ns, vkb_rwho_sub *out, uint32_t cap)
{
    uint32_t n = 0;
    uint64_t qs[8];
    int nq = 0;
    for (uint32_t i = 0; i < sn->n && n < cap; i++) {
        const vkb_ll_sub *s = &sn->s[i];
        if (sn->prog[i] >= 0) continue;
        int seen = 0;
        for (int k = 0; k < nq; k++) seen |= qs[k] == s->queue;
        if (!seen && nq < 8) qs[nq++] = s->queue;
        if (!s->ncb) continue;
        vkb_rwho_sub *o = &out[n++];
        memset(o, 0, sizeof(*o));
        snprintf(o->state, sizeof(o->state), "%s: its timeline %#llx at %llu, its signal %llu not reached", seen ? "queued behind the running one" : "running",
                 (unsigned long long)sn->psem[i], (unsigned long long)sn->pnow[i], (unsigned long long)sn->pwant[i]);
        o->seq = s->seq, o->t_ns = s->t_ns, o->ncb = s->ncb < VKB_LL_CBS ? s->ncb : VKB_LL_CBS;
        memcpy(o->cb, s->cb, sizeof(o->cb));
    }
    if (n) return n;
    for (int i = (int)sn->n - 1; i >= 0 && n < cap; i--) {
        const vkb_ll_sub *s = &sn->s[i];
        if (sn->fin[i] || sn->prog[i] > 0 || (s->r && s->r != VKB_LL_IN_DRIVER) || !s->ncb) continue;
        vkb_rwho_sub *o = &out[n++];
        memset(o, 0, sizeof(*o));
        snprintf(o->state, sizeof(o->state), "not seen finished, %.3f s before the line", ref_ns > s->t_ns ? (ref_ns - s->t_ns) / 1e9 : 0);
        o->seq = s->seq, o->t_ns = s->t_ns, o->ncb = s->ncb < VKB_LL_CBS ? s->ncb : VKB_LL_CBS;
        memcpy(o->cb, s->cb, sizeof(o->cb));
    }
    int unfinished = n > 0;
    for (int i = (int)sn->n - 1; i >= 0 && !unfinished && n < 3; i--) { /* none: the newest finished within LL_NEAR_NS */
        const vkb_ll_sub *s = &sn->s[i];
        if (!s->ncb || s->r || ref_ns < s->t_ns || ref_ns - s->t_ns > LL_NEAR_NS) continue;
        vkb_rwho_sub *o = &out[n++];
        memset(o, 0, sizeof(*o));
        snprintf(o->state, sizeof(o->state), "finished as far as known, %.3f s before the line", (ref_ns - s->t_ns) / 1e9);
        o->seq = s->seq, o->t_ns = s->t_ns, o->ncb = s->ncb < VKB_LL_CBS ? s->ncb : VKB_LL_CBS;
        memcpy(o->cb, s->cb, sizeof(o->cb));
    }
    /* oldest first */
    for (uint32_t a = 0, b = n ? n - 1 : 0; a < b; a++, b--) {
        vkb_rwho_sub x = out[a];
        out[a] = out[b], out[b] = x;
    }
    return n;
}

static void *rw_main(void *arg)
{
    rw_job *j = arg;
    vkb_ll *l = j->l;
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGSEGV), sigaddset(&ss, SIGBUS), sigaddset(&ss, SIGILL), sigaddset(&ss, SIGFPE);
    for (int k = SIGRTMIN; k <= SIGRTMAX; k++) sigaddset(&ss, k);
    pthread_sigmask(SIG_UNBLOCK, &ss, NULL);
    int reads = 0, unread = 0;
    char why[200], src[FAULT_LINE + 520];
    read_progress(l, j->id, &j->sn, &reads, &unread, why, sizeof(why));
    static vkb_rwho_sub subs[RW_SUBS]; /* under say_lock */
    pthread_mutex_lock(&say_lock);
    uint32_t n = rw_pick(&j->sn, j->t_ns, subs, RW_SUBS);
    snprintf(src, sizeof(src), "status %#x, access read; the driver's line (tag %s): \"%s\"; %d timeline read(s)%s%s", j->status, j->tag[0] ? j->tag : "?",
             j->line, reads, why[0] ? ", " : "", why);
    vkb_rwho_explain(j->id, j->pid, j->comm, j->va, src, subs, n, j->t_ns);
    pthread_mutex_unlock(&say_lock);
    __atomic_add_fetch(&l->rw_recs, 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&l->fhelper, 1, __ATOMIC_RELEASE);
    free(j);
    return NULL;
}

/* under reg_lock */
static void rw_dev(vkb_ll *l, const char *tag, const char *msg, uint64_t va, uint32_t status, uint64_t now)
{
    l->rw_lines++;
    if (l->rw_ns && (va & ~63ull) == l->rw_line && now - l->rw_ns < fault_burst_ns) return; /* the same line again in the burst */
    l->rw_line = va & ~63ull, l->rw_ns = now;
    if (__atomic_load_n(&l->reported, __ATOMIC_ACQUIRE) || !rw_take()) return; /* lost: the loss record's */
    rw_job *j = calloc(1, sizeof(*j));
    if (!j) return;
    take(l, &j->sn);
    vkb_srv_table *t = l->t;
    j->l = l, j->id = t->id, j->pid = t->proc ? t->proc->pid : 0;
    snprintf(j->comm, sizeof(j->comm), "%s", t->proc ? t->proc->comm : "");
    snprintf(j->tag, sizeof(j->tag), "%s", tag ? tag : "");
    snprintf(j->line, sizeof(j->line), "%s", msg);
    printable(j->tag, sizeof(j->tag));
    printable(j->line, sizeof(j->line));
    j->va = va, j->status = status, j->t_ns = now;
    __atomic_add_fetch(&l->fhelper, 1, __ATOMIC_ACQ_REL);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &a, rw_main, j) != 0) {
        __atomic_sub_fetch(&l->fhelper, 1, __ATOMIC_RELEASE);
        free(j);
    }
    pthread_attr_destroy(&a);
}

static void rw_line(const char *tag, const char *msg, uint64_t now)
{
    const char *p = strstr(msg, "sideband(0x"), *q = p ? strstr(p, "status(0x") : NULL;
    if (!q) return;
    uint64_t va = strtoull(p + 9, NULL, 16);
    uint32_t st = (uint32_t)strtoul(q + 7, NULL, 16);
    if (((st >> 8) & 3) != 2) return; /* not a read: the write family is not RWHO's */
    vkb_srv_table *cur = vkb_srv_current_table();
    pthread_mutex_lock(&reg_lock);
    vkb_ll *own = NULL;
    for (int i = 0; cur && cur->is_device && i < REG_MAX && !own; i++)
        if (reg[i] && reg[i]->t == cur) own = reg[i];
    if (own) {
        if (vkb_rwho_installed(own->t)) rw_dev(own, tag, msg, va, st, now);
    } else
        for (int i = 0, picked = 0; i < REG_MAX && picked < FAULT_DEVS; i++) {
            vkb_ll *l = reg[i];
            if (!l || !vkb_rwho_installed(l->t)) continue;
            uint32_t n = __atomic_load_n(&l->n, __ATOMIC_ACQUIRE);
            uint64_t t = n ? l->ring[(n - 1) & (VKB_LL_RING - 1)].t_ns : 0;
            if (!t || (now > t && now - t > FAULT_NEAR_NS)) continue;
            rw_dev(l, tag, msg, va, st, now);
            picked++;
        }
    pthread_mutex_unlock(&reg_lock);
}

/* A loss record's read address (VK_EXT_device_fault): the record now, from the ring as the loss left it (no timeline read: the
 * device is lost). Under say_lock (say_fault). */
static void rw_loss(vkb_ll *l, uint64_t va, const char *what)
{
    if (!rw_take()) return;
    snap *sn = malloc(sizeof(*sn));
    vkb_rwho_sub *subs = malloc(sizeof(*subs) * RW_SUBS);
    if (sn && subs) {
        take(l, sn);
        vkb_srv_table *t = l->t;
        uint32_t n = rw_pick(sn, l->lost_ns, subs, RW_SUBS);
        char src[300];
        snprintf(src, sizeof(src), "%s, in the loss record", what);
        vkb_rwho_explain(t->id, t->proc ? t->proc->pid : 0, t->proc ? t->proc->comm : "", va, src, subs, n, l->lost_ns);
        l->rw_recs++;
    }
    free(sn), free(subs);
}

/* The driver's fault address for server_wlsauto.c, with the game processes it may be of: the one whose call this thread is in, else every
 * one that submitted in the last FAULT_NEAR_NS; helpers left out. More than fit: none (it cannot be one game then). */
static void wa_line(const char *msg, uint64_t now)
{
    const char *p = strstr(msg, "sideband(0x"), *q = p ? strstr(p, "status(0x") : NULL;
    if (!q) return;
    uint64_t va = strtoull(p + 9, NULL, 16);
    uint32_t st = (uint32_t)strtoul(q + 7, NULL, 16);
    vkb_srv_table *cur = vkb_srv_current_table();
    int pids[8], n = 0, own = 0, over = 0;
    pthread_mutex_lock(&reg_lock);
    for (int i = 0; cur && cur->is_device && i < REG_MAX && !own; i++)
        if (reg[i] && reg[i]->t == cur) {
            own = 1;
            if (cur->proc && !fault_helper(cur)) pids[n++] = cur->proc->pid;
        }
    for (int i = 0; !own && i < REG_MAX; i++) {
        vkb_ll *l = reg[i];
        if (!l || !l->t->proc || fault_helper(l->t)) continue;
        uint32_t k = __atomic_load_n(&l->n, __ATOMIC_ACQUIRE);
        uint64_t t = k ? l->ring[(k - 1) & (VKB_LL_RING - 1)].t_ns : 0;
        if (!t || (now > t && now - t > FAULT_NEAR_NS)) continue;
        int seen = 0;
        for (int b = 0; b < n; b++) seen |= pids[b] == l->t->proc->pid;
        if (seen) continue;
        if (n == 8) over = 1;
        else pids[n++] = l->t->proc->pid;
    }
    pthread_mutex_unlock(&reg_lock);
    if (n && !over) vkb_wlsauto_fault(pids, n, va, st);
    if (n && !over && __atomic_load_n(&vkb_ssbo_learn_on, __ATOMIC_RELAXED)) vkb_ssbo_fault(pids, n, "a GPU fault");
}

void vkb_ll_driver_log(int prio, const char *tag, const char *msg)
{
    (void)prio;
    if (!msg || __atomic_load_n(&ll_off, __ATOMIC_RELAXED) != 0) return; /* off, or no device yet */
    if (tag && !strcmp(tag, "vkbridge")) return;                          /* our own lines (they may quote a driver line) */
    if (__builtin_expect(__atomic_load_n(&vkb_rwho_on, __ATOMIC_RELAXED), 0) && strstr(msg, "sideband(0x")) rw_line(tag, msg, now_ns());
    if (__builtin_expect(__atomic_load_n(&vkb_wlsauto_on, __ATOMIC_RELAXED) || __atomic_load_n(&vkb_ssbo_learn_on, __ATOMIC_RELAXED), 0) &&
        strstr(msg, "sideband(0x"))
        wa_line(msg, now_ns());
    if (!strstr(msg, "GROUP_ERROR_FATAL") && !strstr(msg, "broadcast_queues_reinitialize") && !strstr(msg, "needs_reinitialization")) return;
    uint64_t now = now_ns();
    vkb_srv_table *cur = vkb_srv_current_table();
    pthread_mutex_lock(&reg_lock);
    vkb_ll *own = NULL;
    for (int i = 0; cur && cur->is_device && i < REG_MAX && !own; i++)
        if (reg[i] && reg[i]->t == cur) own = reg[i];
    if (own) fault_dev(own, tag, msg, now, 0);
    else {
        /* no device's call on this thread (the driver's own): the line is process-wide; every device with work in the last
         * FAULT_NEAR_NS gets it, and one line says so with their list (a Mali-G925 tablet 11-21: one line in five records) */
        char devs[400];
        int o = 0, made = 0, picked = 0;
        devs[0] = 0;
        for (int i = 0; i < REG_MAX && picked < FAULT_DEVS; i++) {
            vkb_ll *l = reg[i];
            if (!l) continue;
            uint32_t n = __atomic_load_n(&l->n, __ATOMIC_ACQUIRE);
            uint64_t t = n ? l->ring[(n - 1) & (VKB_LL_RING - 1)].t_ns : 0;
            if (!t || (now > t && now - t > FAULT_NEAR_NS)) continue;
            made += fault_dev(l, tag, msg, now, 1);
            picked++;
            if (o < (int)sizeof(devs) - 64)
                o += snprintf(devs + o, sizeof(devs) - (size_t)o, "%sdevice %u (pid %d, %s)", o ? ", " : "", l->t->id,
                              l->t->proc ? l->t->proc->pid : 0, l->t->proc && l->t->proc->comm[0] ? l->t->proc->comm : "?");
        }
        if (made) {
            char tg[48], ln[FAULT_LINE];
            snprintf(tg, sizeof(tg), "%s", tag ? tag : "?");
            snprintf(ln, sizeof(ln), "%s", msg);
            printable(tg, sizeof(tg));
            printable(ln, sizeof(ln));
            VKB_ERR("fault line (tag %s) on a thread of no device: process-wide, it names no device; given to the %d with work in the last "
                    "%llu ms: %s (\"%s\")", tg, picked, (unsigned long long)(FAULT_NEAR_NS / 1000000), devs, ln);
        }
    }
    pthread_mutex_unlock(&reg_lock);
}

static void *test_log_thread(void *arg)
{
    (void)arg;
    vkb_ll_driver_log(5, test_log_tag, test_log_text);
    return NULL;
}

void vkb_ll_after_submit(vkb_ll *l)
{
    if (__builtin_expect(!test_log_mask, 1) || !l) return;
    uint32_t n = __atomic_load_n(&l->n, __ATOMIC_ACQUIRE);
    if (n < 1 || n > 64 || !((test_log_mask >> (n - 1)) & 1)) return;
    const char *b = strstr(test_log_text, "{bda}"); /* RWHO's test: the last buffer device address handed out + 0x40 */
    if (!b && test_log_other) { /* from a thread of its own: no device's call on it, as the driver's own threads */
        pthread_t th;
        if (pthread_create(&th, NULL, test_log_thread, NULL) == 0) pthread_join(th, NULL);
        return;
    }
    if (!b) {
        vkb_ll_driver_log(5, test_log_tag, test_log_text);
        return;
    }
    char t[sizeof(test_log_text) + 24];
    snprintf(t, sizeof(t), "%.*s%#llx%s", (int)(b - test_log_text), test_log_text, (unsigned long long)(vkb_rwho_test_last_bda() + 0x40), b + 5);
    vkb_ll_driver_log(5, test_log_tag, t);
}

static void reg_add(vkb_ll *l)
{
    pthread_mutex_lock(&reg_lock);
    int i = 0;
    while (i < REG_MAX && reg[i]) i++;
    if (i < REG_MAX) reg[i] = l;
    pthread_mutex_unlock(&reg_lock);
}

static void reg_drop(vkb_ll *l)
{
    pthread_mutex_lock(&reg_lock);
    for (int i = 0; i < REG_MAX; i++)
        if (reg[i] == l) reg[i] = NULL;
    pthread_mutex_unlock(&reg_lock);
}

#ifdef __ANDROID__
/* liblog's __android_log_message and process logger (API 30; looked up, the server is built for API 26) */
struct ll_log_msg {
    size_t struct_size;
    int32_t buffer_id, priority;
    const char *tag, *file;
    uint32_t line;
    const char *message;
};
typedef void (*ll_logger_fn)(const struct ll_log_msg *);
static ll_logger_fn ll_logd;

static void ll_logger(const struct ll_log_msg *m)
{
    if (m && m->message) vkb_ll_driver_log(m->priority, m->tag, m->message);
    ll_logd(m); /* on to logcat as before */
}

static void logger_install(void)
{
    void (*set)(ll_logger_fn) = (void (*)(ll_logger_fn))dlsym(RTLD_DEFAULT, "__android_log_set_logger");
    ll_logd = (ll_logger_fn)dlsym(RTLD_DEFAULT, "__android_log_logd_logger");
    if (!set || !ll_logd) {
        VKB_INFO("fault records: no process logger in this Android's liblog (Android 11+): the driver's own GPU fault lines are not read");
        return;
    }
    set(ll_logger);
    VKB_INFO("fault records: the driver's own GPU fault lines are read (liblog's process logger; logcat unchanged)");
}
#endif

/* ------------------------------------------------------------------ server_lost.c's events */

void vkb_ll_lost(vkb_ll *l, const char *why, int driver_said)
{
    if (!l || __atomic_exchange_n(&l->reported, 1, __ATOMIC_ACQ_REL)) return;
    if (l->t && l->t->proc && l->t->proc->pid > 0 && __atomic_load_n(&vkb_ssbo_learn_on, __ATOMIC_RELAXED)) {
        int pid = l->t->proc->pid;
        vkb_ssbo_fault(&pid, 1, "a device lost");
    }
    l->lost_ns = now_ns();
    snprintf(l->why, sizeof(l->why), "lost (%s)", why ? why : "?");
    l->driver_said = driver_said;
    if (!record_take()) return;
    __atomic_store_n(&l->helper, 1, __ATOMIC_RELEASE);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &a, helper_main, l) != 0) {
        __atomic_store_n(&l->helper, 0, __ATOMIC_RELEASE);
        VKB_WARN("loss record, device %u: no thread for it", l->t->id);
    }
    pthread_attr_destroy(&a);
}

void vkb_ll_said(vkb_ll *l, const char *what)
{
    if (!l || l->said) return;
    l->said_ns = now_ns();
    __atomic_store_n(&l->said, what, __ATOMIC_RELEASE);
}

void vkb_ll_unsaid(vkb_ll *l)
{
    if (l) __atomic_store_n(&l->said, NULL, __ATOMIC_RELEASE);
}

int vkb_ll_busy(vkb_ll *l, double wait_s)
{
    if (!l) return 0;
    for (int i = 0; __atomic_load_n(&l->helper, __ATOMIC_ACQUIRE) == 1 || __atomic_load_n(&l->fhelper, __ATOMIC_ACQUIRE) > 0; i++) {
        if (i >= (int)(wait_s * 100)) return 1;
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    return 0;
}

static void bench(vkb_srv_table *t, int n)
{
    vkb_ll *b = calloc(1, sizeof(*b));
    if (!b) return;
    b->t = t;
    const char *kp = vkb_srv_env("VKBRIDGE_LL_KEEP");
    b->keep = !(kp && *kp == '0'); /* the copies past the ring timed too */
    VkCommandBuffer cb[2] = {(VkCommandBuffer)(uintptr_t)0x1000, (VkCommandBuffer)(uintptr_t)0x2000};
    VkSemaphore sem = (VkSemaphore)(uintptr_t)0x3000;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 2, cb, 1, &sem};
    VkFence f = (VkFence)(uintptr_t)0x4000;
    struct timespec a, z;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < n; i++) vkb_ll_answer(b, vkb_ll_submit(b, 0, (VkQueue)(uintptr_t)0x5000, 1, &si, f), VK_SUCCESS);
    clock_gettime(CLOCK_MONOTONIC, &z);
    double sub = ((z.tv_sec - a.tv_sec) * 1e9 + (z.tv_nsec - a.tv_nsec)) / n;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < n; i++) vkb_ll_fences_done(b, 1, &f, VK_TRUE);
    clock_gettime(CLOCK_MONOTONIC, &z);
    double fin = ((z.tv_sec - a.tv_sec) * 1e9 + (z.tv_nsec - a.tv_nsec)) / n;
    VKB_WARN("loss record bench (VKBRIDGE_TEST_LOSTLOG_BENCH=%d): %.1f ns per submission recorded (1 batch, 2 command buffers, a signal, "
             "a fence; the copies past the ring %s), %.1f ns per finished fence wait recorded",
             n, sub, b->keep ? "on" : "off", fin);
    free(b);
}

vkb_ll *vkb_ll_device_init(vkb_srv_table *t)
{
    env_once();
    if (ll_off) return NULL;
    vkb_ll *l = calloc(1, sizeof(*l));
    if (!l) return NULL;
    l->t = t;
    const char *kp = vkb_srv_env("VKBRIDGE_LL_KEEP");
    l->keep = !(kp && *kp == '0');
    if (t->device_fault == 1) {
        PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)vkb_gipa(t->instance, "vkGetDeviceProcAddr");
        if (gdpa) l->fault_info = (PFN_vkGetDeviceFaultInfoEXT)gdpa(t->device, "vkGetDeviceFaultInfoEXT");
    }
    const char *b = getenv("VKBRIDGE_TEST_LOSTLOG_BENCH");
    if (b && atoi(b) > 0) bench(t, atoi(b));
    reg_add(l);
    if (vkb_rwho_installed(t)) vkb_rwho_said_on(t);
    return l;
}

void vkb_ll_device_destroy(vkb_ll *l)
{
    if (!l) return;
    reg_drop(l);
    if (l->fe_lines)
        VKB_INFO("fault lines on device %u: %u in %u burst(s), %u fault record(s)", l->t->id, l->fe_lines, l->fe_bursts, l->fe_records);
    if (l->rw_lines || l->rw_recs)
        VKB_INFO("rwho summary, device %u: %u READ fault line(s), %u rwho record(s)", l->t->id, l->rw_lines, l->rw_recs);
    const char *said = __atomic_load_n(&l->said, __ATOMIC_ACQUIRE);
    if (said && !__atomic_exchange_n(&l->reported, 1, __ATOMIC_ACQ_REL) && now_ns() - l->said_ns < (uint64_t)LL_SAID_S * 1000000000ull &&
        record_take())
        write_record(l, 0); /* memory only: no driver call */
    if (__atomic_load_n(&l->helper, __ATOMIC_ACQUIRE) == 1 || __atomic_load_n(&l->fhelper, __ATOMIC_ACQUIRE) > 0) return; /* still running (vkb_lost_settle said so): kept */
    free(l);
}
