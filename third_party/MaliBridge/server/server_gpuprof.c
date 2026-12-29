/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Evidence: where the GPU's time goes. With VKBRIDGE_GPU_PROF=1 (<cache dir>/env, read at device
 * creation) every primary command buffer gets timestamps at its start, around each render pass and
 * at its end; when the command buffer is begun again (so its last run is over) the spans are read
 * back and summed by render pass shape - extent, attachment formats - and every 5 s the shapes
 * costing most GPU time are logged with their draw and primitive counts. Spans between passes
 * are split by what they hold (dispatches, uploads with the BCn decoder's work, copies, clears; see
 * OP_*) and summed by that, with their barrier counts. Passes also show which attachments lack
 * framebuffer compression (AFBC, asked through VK_EXT_image_compression_control, which the profiler
 * turns on) or have STORAGE usage, and a census of images made with and without AFBC by format
 * follows each summary. Bottom-of-pipe stamps
 * serialize the passes: on a tiler with many passes a frame that is NOT a small cost - No Man's Sky's planet (~132 passes a
 * frame, Mali-G720 at ~1300 MHz) ran 18.7 fps with this on and 31.3 fps with =counters-only, same place and clock. So these
 * timestamps say WHICH pass costs most; fps arms use =counters-only (no timestamps, no command hooks).
 * The costliest passes' pipelines are logged with their stages' SPIR-V hashes (with dump-spirv on,
 * saved as dump-spirv/g-<hash>.spv). Subnautica (2026-10-12): GPU 98 % busy at 1300 MHz for 6 fps
 * on 1200 draws in 52 passes at 1280x720, and DXVK's HUD could not say which; this showed a
 * 160x128 pass taking 75 + 37 ms a frame, its draws DXVK's stream output geometry shaders (fixed by
 * the fold in server_emu_shader.c). VKBRIDGE_GPU_PROF=2 also splits passes by their first pipeline,
 * ends a run of dispatches where the compute pipeline changes (otherwise the run shares one span, billed to
 * its first pipeline whatever the others cost; one pipeline's dispatches back to back stay one span, so a
 * command buffer of hundreds of dispatches keeps within its stamps) and saves every module's SPIR-V
 * under dump-spirv/ by that hash. A command buffer gets its stamps in pools of POOL_Q, a new pool when it needs one
 * (reset where it starts using it, outside render passes as every stamp is), up to MAX_Q; one that runs out is measured
 * up to there and still read; the report says how many did ("cut short") and the most stamps one buffer took.
 * The Witcher 3 on a Mali-G925 tablet (11-22): its biggest command buffer a frame (~400 render passes, 20-25 ms of GPU)
 * ran past the 512 stamps a buffer had then inside its passes, which turned the buffer's profiling off before its end, so it
 * was never ended, read nor counted as cut ('N primary begun, M ended' differed by one a frame): the 'unattributed' 59 %.
 * Subnautica paused underwater after the fold (2026-10-12, ~23 ms GPU a frame at ~33 fps): the split
 * spans showed no bridge work of note (no uploads, 0.5 ms of the game's copies; the dispatches are
 * its ocean FFT), every attachment and decoded BC texture kept AFBC, and =2 named the costliest
 * draw a full-screen ray march (2.2 ms, screen-space reflections).
 * Reading and reporting (2026-11-08, after Lies of P's vkd3d-proton frames gave no line in 3.5 minutes): a finished command
 * buffer is read back by a timer thread (every 100 ms, results fetched without waiting: not ready yet is tried again, for 10 s),
 * or when it is begun again or freed, whichever comes first; the summary is printed by that thread every 5 s whether or not
 * anything was read (so silence means the profiler is off, and every way of being off logs one line saying why). vkd3d-proton
 * allocates and frees command buffers, passes its draws through vkCmdDrawIndirectCount / vkCmdDrawMultiEXT and its compute
 * through vkCmdDispatchBase: counted. A primary begun with a pInheritanceInfo is read as primary (the level is noted at
 * allocation). A recording that was never submitted is told from the one read before by its first and last stamps.
 * VKBRIDGE_GPU_PROF=counters adds Mali's hardware counters (server_hwcnt.c: why the GPU is busy -
 * which queue, which shader core unit, external memory), =counters-only reads those alone.
 * Off unless asked for.
 * The summary lists its costliest shapes (14, 24 with =2, 8 in an auto or sampled arm; VKBRIDGE_GPU_PROF_TOP=<1..512> sets
 * the count, read at device creation) and rolls every shape it does not list up in two tail lines: by kind (passes, those
 * without draws, dispatches, uploads, copies, clears, idle/barriers; runs a second and the mean time a run) and by the first
 * pipeline's shader (its fragment stage's hash, a compute pipeline's own). Silent Hill 2 on a Mali-G925 had ~245 shapes past
 * the 24 listed, 17.8 ms a frame no line named.
 *
 * Self-arming ("auto", on by default, VKBRIDGE_GPU_PROF_AUTO=0 turns it off, as does
 * VKBRIDGE_GPU_PROF being set): a player's upload of a slow GPU-bound scene should say which pass costs the GPU without an
 * env file. server_perf.c hands every finished window here (vkb_gprof_auto_window); after AUTO_STREAK windows in a row of
 * one process under AUTO_FPS fps with verdict GPU and gpu_busy >= AUTO_BUSY, or GPU-or-latency (gpu_busy unreadable,
 * the driver's fence wait >= 60 % of the window: at that fps >= 50 ms a frame waiting for the GPU's work or a serialised
 * round trip, which the profile then tells apart), the command hooks below (command buffers, render passes, draws,
 * dispatches: not copies, barriers, binds or any creation; never =2) are written into each of that process's devices'
 * dispatch tables for AUTO_S seconds, then taken out again (the saved pointers put back), and ONE summary is logged (the
 * costliest pass shapes; a later arm in a scene with the same set of pass shapes logs its header only). Disarmed, the
 * dispatch table is what it would be without this file: no wrapper, no branch, no lock on any call (host/autoprof_test.sh
 * compares a fingerprint of the table). Device creation is unchanged (no VK_EXT_image_compression_control), so the AFBC
 * and STORAGE columns and the attachment formats (from views made before the arm, which no Vulkan call can tell) are left
 * out of the auto summary. AUTO_ARMS arms a process, AUTO_COOL_S apart. Query pools are made only while armed, at most
 * AUTO_ARM_POOLS new an arm (AUTO_MAX_POOLS a device); one is destroyed when its command buffer is freed while armed, else at device end (never at
 * disarm: a recorded command buffer can be submitted again without being recorded again, and would write a freed pool).
 *
 * Sampled (VKBRIDGE_GPU_PROF_SAMPLE=<every s>[:<armed s>], default 2 s armed; with VKBRIDGE_GPU_PROF unset or =counters-only):
 * the same arm on a timer instead of the slow-GPU trigger - every process that presents is armed for <armed s> every <every s>
 * whatever its verdict and fps, with no limit on the arms, and every arm logs its full summary (no 'same scene' shortening).
 * The timestamps cost a pass-heavy game on a tiler a lot (No Man's Sky's planet, ~132 passes a frame: 18.7 fps with
 * VKBRIDGE_GPU_PROF=1, 31.3 fps without), so only the armed seconds are distorted (2 of every 30 by default use: ~7 %), the
 * perf windows around them are the game as it runs, and the pass costs come from inside the armed seconds. Meant for finding
 * what is expensive in a view (a spot, a direction) without changing the fps of the rest of the run. An arm starts at the end
 * of a perf window (server_perf.c: 10 s on a device), so the period rounds up to whole windows (30 s stays 30 s, 25 s is 30 s);
 * the armed seconds end on the profiler's 100 ms timer. Every process that presents is armed (overlays excepted, as in auto).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define DROP_S 10.0 /* a finished command buffer whose stamps never come back (never submitted) is let go after this */
#define POLL_BUDGET 256 /* pending command buffers tried per 100 ms */
#define POOL_Q 512 /* stamps a query pool holds */
#define MAX_POOLS 16
#define MAX_Q (POOL_Q * MAX_POOLS) /* the most stamps one command buffer gets */
#define CB_BUCKETS 512
#define VIEW_BUCKETS 4096
#define KEYS 512
#define REPORT_S 5.0
#define AUTO_FPS 12.0
#define AUTO_BUSY 90
#define AUTO_STREAK 2
#define AUTO_S 10.0
#define AUTO_ARMS 3
#define AUTO_COOL_S 60.0
#define AUTO_ARM_POOLS 256 /* new stamp pools an arm may make (512 stamps, ~4 KB each) */
#define AUTO_MAX_POOLS (4 * AUTO_ARM_POOLS) /* a device's ceiling: pools stay with their command buffers to device end */
/* A pool is kept with its command buffer for the buffer's next runs, to device end: a buffer recorded while armed may be
 * submitted again after the disarm, and the hooks that see a buffer freed are out while disarmed. A game that keeps more live
 * buffers than a device-lifetime bound (vkd3d-proton: hundreds) had most of them untimed after the first arm, and the summary
 * did not say so; the bound is now the new pools of one arm (the device's ceiling 4x that), and the summary counts the primaries
 * begun without a pool. */
static uint32_t arm_pools_max = AUTO_ARM_POOLS; /* VKBRIDGE_TEST_GPROF_AUTO_POOLS (host tests) */
#define AUTO_DRAIN_S 1.5
#define AUTO_TOP 8
#define AUTO_DEVS 64
#define AUTO_PIDS 16

enum { SEG_BETWEEN, SEG_PASS };
/* What a span between passes was opened by: each change of kind stamps, so the transfers, the
 * dispatches and the BCn decoder (inside UPLOAD: it runs in the upload's place) get their own
 * spans; consecutive commands of one kind share one. */
enum { OP_NONE, OP_DISPATCH, OP_UPLOAD, OP_IMGCOPY, OP_BUFCOPY, OP_CLEAR, OP_COUNT };
static const char *const op_name[OP_COUNT] = {"idle/barriers", "dispatches", "buffer->image uploads", "image copies/blits",
                                              "buffer copies/fills", "clears"};

typedef struct gp_seg {
    uint8_t kind, ncolor, load, msaa, sub;
    uint8_t nocomp, storage; /* attachments (bit i color i, 0x80 depth) without AFBC / with STORAGE usage */
    uint32_t w, h;
    uint32_t ops, barriers;
    uint32_t fmt[2], dfmt;
    uint32_t draws, dispatches;
    uint32_t icalls;  /* indirect-count draw calls (vkCmdDrawIndirectCount, vkCmdDrawIndexedIndirectCount): not in draws */
    uint64_t imax;    /* the most draws those calls could make (their maxDrawCount) */
    uint64_t prims; /* vertices or indices x instances; indirect draws count 0 */
    VkPipeline bound;
    VkPipeline pipe[4]; /* the first pipelines drawn with, and their draws and prims */
    uint32_t pdraws[4];
    uint64_t pprims[4];
} gp_seg;

typedef struct gp_cb {
    VkCommandBuffer cb;
    VkQueryPool pool[MAX_POOLS]; /* made when first needed, kept for the buffer's next runs */
    uint32_t npools_reset; /* pools reset in this recording (pool k holds stamps k*POOL_Q ...) */
    uint32_t n; /* stamps written */
    int on, secondary;
    int lvl_known, lvl_secondary; /* from vkAllocateCommandBuffers */
    VkCommandPool cmdpool;
    int pending;      /* ended, not yet read */
    double ended_at;
    int have_last;    /* the first and last stamps of the run read last: a read equal to them is that run again (the pool is reset only when the buffer runs) */
    uint64_t last_t0, last_t1;
    struct gp_cb *pnext; /* the pending list */
    int cut; /* ran out of stamps: what came after is in no span */
    VkPipeline bound, cbound; /* graphics, compute */
    gp_seg *seg; /* seg[i]: the span from stamp i to stamp i+1; grown as stamps are written */
    uint32_t segcap;
    gp_seg seg0; /* a secondary's counts */
    struct gp_cb *next;
} gp_cb;

typedef struct gp_view {
    VkImageView v;
    uint32_t fmt, samples;
    uint8_t nocomp, storage; /* the image: made without framebuffer compression (AFBC), with STORAGE usage */
    struct gp_view *next;
} gp_view;

typedef struct gp_img {
    VkImage i;
    uint32_t samples;
    uint8_t nocomp, storage;
    struct gp_img *next;
} gp_img;

typedef struct gp_pipe {
    VkPipeline p;
    char desc[200]; /* stages with their SPIR-V hashes (dump-spirv/g-<hash>.spv), topology, discard */
    uint64_t group; /* the tail's shader group: the fragment stage's hash (else the first stage's), a compute pipeline's own */
    uint32_t group_stage;
    struct gp_pipe *next;
} gp_pipe;

typedef struct gp_mod {
    VkShaderModule m;
    uint64_t hash;
    struct gp_mod *next;
} gp_mod;

typedef struct gp_key {
    gp_seg k; /* shape fields only */
    gp_seg worst; /* the costliest instance, with its pipelines */
    uint64_t worst_ns;
    uint64_t ns, prims, imax;
    uint32_t count, draws, dispatches, ops, barriers, icalls;
} gp_key;

typedef struct vkb_gprof {
    vkb_srv_table *t;
    VkDevice dev;
    pthread_mutex_t lock;
    double period_ns;
    uint64_t mask;
    gp_cb *cbs[CB_BUCKETS];
    gp_view *views[VIEW_BUCKETS];
    gp_img *imgs[VIEW_BUCKETS];
    gp_pipe *pipes[VIEW_BUCKETS];
    gp_mod *mods[VIEW_BUCKETS];
    gp_key keys[KEYS];
    uint32_t nkeys, cbs_read, cbs_dropped, cbs_cut, most_stamps;
    uint64_t *ts; /* MAX_Q results, read under the lock */
    uint32_t cbs_begun, cbs_ended, cbs_freed, cbs_secondary; /* since the last summary */
    uint32_t cbs_pending_n;
    gp_cb *pending;
    double period_s;
    pthread_t thread;
    int thread_on, stop;
    uint32_t fallback; /* hook calls that found no table of the thread and used the last profiled device */
    uint32_t made[256][2], made_new; /* images made by core format: with AFBC, without */
    uint64_t total_ns;
    double since;
    PFN_vkCreateQueryPool create_pool;
    PFN_vkDestroyQueryPool destroy_pool;
    PFN_vkGetQueryPoolResults results;
    PFN_vkCmdResetQueryPool reset;
    PFN_vkCmdWriteTimestamp stamp;
    PFN_vkBeginCommandBuffer begin;
    PFN_vkEndCommandBuffer end;
    PFN_vkCmdBeginRendering begin_rendering;
    PFN_vkCmdEndRendering end_rendering;
    PFN_vkCmdBeginRenderPass begin_pass;
    PFN_vkCmdBeginRenderPass2 begin_pass2;
    PFN_vkCmdEndRenderPass end_pass;
    PFN_vkCmdEndRenderPass2 end_pass2;
    PFN_vkCmdBindPipeline bind;
    PFN_vkCmdExecuteCommands execute;
    PFN_vkCmdDraw draw;
    PFN_vkCmdDrawIndexed draw_indexed;
    PFN_vkCmdDrawIndirect draw_indirect;
    PFN_vkCmdDrawIndexedIndirect draw_indexed_indirect;
    PFN_vkCmdDispatch dispatch;
    PFN_vkCmdDispatchIndirect dispatch_indirect;
    PFN_vkCmdDispatchBase dispatch_base;
    PFN_vkCmdDrawIndirectCount draw_indirect_count;
    PFN_vkCmdDrawIndexedIndirectCount draw_indexed_indirect_count;
    PFN_vkCmdDrawMultiEXT draw_multi;
    PFN_vkCmdDrawMultiIndexedEXT draw_multi_indexed;
    PFN_vkCmdDrawIndirectByteCountEXT draw_bytecount;
    PFN_vkAllocateCommandBuffers alloc_cbs;
    PFN_vkFreeCommandBuffers free_cbs;
    PFN_vkDestroyCommandPool destroy_cmdpool;
    PFN_vkCreateGraphicsPipelines gfx;
    PFN_vkCreateComputePipelines comp;
    PFN_vkCreateShaderModule create_mod;
    /* where a layer beneath already hooked the dispatch table (its saved pointer skips the driver table's): the same on the table */
    PFN_vkCreateShaderModule create_mod_dt;
    PFN_vkCreateGraphicsPipelines gfx_dt;
    PFN_vkCreateComputePipelines comp_dt;
    PFN_vkCreateImageView create_view;
    PFN_vkDestroyImageView destroy_view;
    PFN_vkCreateImage create_img;
    PFN_vkDestroyImage destroy_img;
    PFN_vkGetImageSubresourceLayout2KHR layout2; /* with VK_EXT_image_compression_control: AFBC or not */
    /* auto (self-arming) */
    int auto_mode, armed, drain, arm_no, pid;
    double armed_at, arm_s, drain_until, armed_len;
    uint32_t auto_pools, arm_pools, hooks_in; /* pools alive; made in this arm */
    uint32_t cbs_nopool; /* primaries begun in this arm without a stamp pool (the bound) */
    uint32_t scene[AUTO_ARMS]; /* the scene keys summarized (the set of pass shapes) */
    int nscene;
    char comm[32];
    struct {
        PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage;
        PFN_vkCmdCopyBufferToImage2 vkCmdCopyBufferToImage2;
        PFN_vkCmdCopyImage vkCmdCopyImage;
        PFN_vkCmdCopyImage2 vkCmdCopyImage2;
        PFN_vkCmdBlitImage vkCmdBlitImage;
        PFN_vkCmdBlitImage2 vkCmdBlitImage2;
        PFN_vkCmdResolveImage vkCmdResolveImage;
        PFN_vkCmdResolveImage2 vkCmdResolveImage2;
        PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer;
        PFN_vkCmdCopyImageToBuffer2 vkCmdCopyImageToBuffer2;
        PFN_vkCmdCopyBuffer vkCmdCopyBuffer;
        PFN_vkCmdCopyBuffer2 vkCmdCopyBuffer2;
        PFN_vkCmdFillBuffer vkCmdFillBuffer;
        PFN_vkCmdUpdateBuffer vkCmdUpdateBuffer;
        PFN_vkCmdClearColorImage vkCmdClearColorImage;
        PFN_vkCmdClearDepthStencilImage vkCmdClearDepthStencilImage;
        PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier;
        PFN_vkCmdPipelineBarrier2 vkCmdPipelineBarrier2;
    } o;
} vkb_gprof;

static vkb_gprof *profs[4096];
static void auto_register(vkb_srv_table *t);
static int by_pipe; /* VKBRIDGE_GPU_PROF=2: passes are told apart by their first pipeline too */
static uint32_t top_n; /* VKBRIDGE_GPU_PROF_TOP: shapes a summary lists; 0 = the usual count */
static vkb_gprof *last;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static unsigned hk(uint64_t k, unsigned buckets)
{
    k ^= k >> 31;
    k *= 0x9e3779b97f4a7c15ull;
    return (unsigned)(k >> 40) & (buckets - 1);
}

static vkb_gprof *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    vkb_gprof *g = t && t->id < 4096 ? profs[t->id] : NULL;
    if (g) return g;
    g = __atomic_load_n(&last, __ATOMIC_ACQUIRE);
    if (g) __atomic_fetch_add(&g->fallback, 1, __ATOMIC_RELAXED);
    return g;
}

/* Called with the lock held. */
static gp_cb *cb_get(vkb_gprof *g, VkCommandBuffer cb, int create)
{
    unsigned b = hk((uint64_t)(uintptr_t)cb, CB_BUCKETS);
    for (gp_cb *e = g->cbs[b]; e; e = e->next)
        if (e->cb == cb) return e;
    if (!create) return NULL;
    gp_cb *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->cb = cb;
    e->next = g->cbs[b];
    g->cbs[b] = e;
    return e;
}

static gp_view *view_get(vkb_gprof *g, VkImageView v)
{
    for (gp_view *e = g->views[hk((uint64_t)v, VIEW_BUCKETS)]; e; e = e->next)
        if (e->v == v) return e;
    return NULL;
}

static int same_shape(const gp_seg *a, const gp_seg *b)
{
    return a->kind == b->kind && a->w == b->w && a->h == b->h && a->ncolor == b->ncolor && a->fmt[0] == b->fmt[0] &&
           a->fmt[1] == b->fmt[1] && a->dfmt == b->dfmt && a->load == b->load && a->msaa == b->msaa && a->sub == b->sub &&
           a->nocomp == b->nocomp && a->storage == b->storage && (!by_pipe || a->pipe[0] == b->pipe[0]);
}

static int by_ns(const void *a, const void *b)
{
    uint64_t x = ((const gp_key *)a)->ns, y = ((const gp_key *)b)->ns;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* VKBRIDGE_GPU_PROF_TOP, read at device creation: a whole number 1..KEYS, else the usual count (said once a device). */
static void top_read(uint32_t dev)
{
    const char *v = vkb_srv_env("VKBRIDGE_GPU_PROF_TOP");
    top_n = 0;
    if (!v || !*v) return;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end && !*end && n >= 1 && n <= KEYS) top_n = (uint32_t)n;
    else VKB_INFO("device %u: VKBRIDGE_GPU_PROF_TOP=%s ignored (a whole number 1..%d), the summary lists its usual count", dev, v, KEYS);
}

/* Called with the lock held, the keys sorted: every shape from 'from' on (not listed) rolled up by kind and by shader. */
static void tail_rollup(vkb_gprof *g, uint32_t from, double span)
{
    enum { KPASS = OP_COUNT, KN, GROUPS = 64, GSHOW = 8 };
    uint64_t kept = 0, tns = 0, runs = 0, kns[KN] = {0}, nodraw_ns = 0, nopipe_ns = 0, unseen_ns = 0, other_ns = 0;
    uint32_t tn = 0, kn[KN] = {0}, nodraw_n = 0, nopipe_n = 0, unseen_n = 0, other_n = 0, ng = 0;
    struct { uint64_t h, ns; uint32_t stage, n; } gr[GROUPS];
    for (uint32_t i = 0; i < g->nkeys; i++) {
        const gp_key *k = &g->keys[i];
        kept += k->ns;
        if (i < from) continue;
        tn++;
        tns += k->ns;
        runs += k->count;
        int kd = k->k.kind == SEG_PASS ? KPASS : (k->k.sub < OP_COUNT ? k->k.sub : OP_NONE);
        kn[kd]++;
        kns[kd] += k->ns;
        if (k->k.kind == SEG_PASS && !k->draws && !k->icalls) {
            nodraw_n++;
            nodraw_ns += k->ns;
        }
        VkPipeline p = k->worst.pipe[0];
        if (!p) {
            nopipe_n++;
            nopipe_ns += k->ns;
            continue;
        }
        gp_pipe *pp = g->pipes[hk((uint64_t)p, VIEW_BUCKETS)];
        while (pp && pp->p != p) pp = pp->next;
        if (!pp) {
            unseen_n++;
            unseen_ns += k->ns;
            continue;
        }
        uint32_t j = 0;
        while (j < ng && (gr[j].h != pp->group || gr[j].stage != pp->group_stage)) j++;
        if (j == ng && ng < GROUPS) {
            gr[ng].h = pp->group;
            gr[ng].stage = pp->group_stage;
            gr[ng].ns = 0;
            gr[ng].n = 0;
            ng++;
        }
        if (j < ng) {
            gr[j].ns += k->ns;
            gr[j].n++;
        } else {
            other_n++;
            other_ns += k->ns;
        }
    }
    double ms = 1e6 * span, total = g->total_ns ? (double)g->total_ns : 1.0;
    uint64_t past = g->total_ns > kept ? g->total_ns - kept : 0;
    VKB_INFO("  gpu prof tail: %u of %u shapes not listed (top %u): %.1f ms/s %.1f%% of GPU time, %.0f runs/s at %.1f us a run; by kind: "
             "passes %u shapes %.1f ms/s (%u without draws %.1f ms/s), dispatches %u %.1f, uploads %u %.1f, copies %u %.1f, clears %u %.1f, "
             "idle/barriers %u %.1f; %.1f ms/s in shapes past the %d kept",
             tn, g->nkeys, from, tns / ms, 100.0 * tns / total, runs / span, runs ? tns / 1e3 / runs : 0.0, kn[KPASS], kns[KPASS] / ms,
             nodraw_n, nodraw_ns / ms, kn[OP_DISPATCH], kns[OP_DISPATCH] / ms, kn[OP_UPLOAD], kns[OP_UPLOAD] / ms,
             kn[OP_IMGCOPY] + kn[OP_BUFCOPY], (kns[OP_IMGCOPY] + kns[OP_BUFCOPY]) / ms, kn[OP_CLEAR], kns[OP_CLEAR] / ms, kn[OP_NONE],
             kns[OP_NONE] / ms, past / ms, KEYS);
    for (uint32_t a = 0; a < ng; a++) /* costliest first */
        for (uint32_t b = a + 1; b < ng; b++)
            if (gr[b].ns > gr[a].ns) {
                __typeof__(gr[0]) x = gr[a];
                gr[a] = gr[b];
                gr[b] = x;
            }
    char line[900];
    int len = 0;
    for (uint32_t a = 0; a < ng && a < GSHOW; a++)
        len += snprintf(line + len, sizeof(line) - (size_t)len, " 0x%x:%016llx %u shapes %.1f ms/s,", gr[a].stage, (unsigned long long)gr[a].h,
                        gr[a].n, gr[a].ns / ms);
    for (uint32_t a = GSHOW; a < ng; a++) {
        other_n += gr[a].n;
        other_ns += gr[a].ns;
    }
    VKB_INFO("  gpu prof tail by shader (fragment or compute hash of the first pipeline):%s other %u shapes %.1f ms/s, no pipeline %u shapes "
             "%.1f ms/s, not seen created %u shapes %.1f ms/s",
             line, other_n, other_ns / ms, nopipe_n, nopipe_ns / ms, unseen_n, unseen_ns / ms);
}

static void report(vkb_gprof *g, double now)
{
    double span = now - g->since;
    qsort(g->keys, g->nkeys, sizeof(g->keys[0]), by_ns);
    char cut[64] = "";
    if (g->cbs_cut) snprintf(cut, sizeof(cut), ", %u cut short at %d stamps", g->cbs_cut, MAX_Q);
    VKB_INFO("gpu prof %.1fs: %.1f ms GPU/s in %u command buffers (%u unread%s), %u pass shapes, most stamps in one command buffer %u", span,
             g->total_ns / 1e6 / span, g->cbs_read, g->cbs_dropped, cut, g->nkeys, g->most_stamps);
    VKB_INFO("  gpu prof device %u: %u primary begun, %u ended, %u freed, %u secondary begun, %u waiting to be read, %u calls without a device table",
             g->t->id, g->cbs_begun, g->cbs_ended, g->cbs_freed, g->cbs_secondary, g->cbs_pending_n,
             __atomic_exchange_n(&g->fallback, 0, __ATOMIC_RELAXED));
    uint32_t top = top_n ? top_n : (by_pipe ? 24u : 14u);
    for (uint32_t i = 0; i < g->nkeys && i < top; i++) {
        const gp_key *k = &g->keys[i];
        if (k->k.kind == SEG_BETWEEN)
            VKB_INFO("  %6.1f ms/s %5.1f%% between passes, %s x%u: %.0f us each, %u commands, %u dispatches, %u barriers",
                     k->ns / 1e6 / span, 100.0 * k->ns / (g->total_ns ? g->total_ns : 1), op_name[k->k.sub], k->count,
                     k->ns / 1e3 / k->count, k->ops, k->dispatches, k->barriers);
        else
            VKB_INFO("  %6.1f ms/s %5.1f%% pass %ux%u c%u fmt %u,%u d%u msaa %u load 0x%x nocomp 0x%x storage 0x%x x%u: %.0f us each, "
                     "%u draws, %llu prims",
                     k->ns / 1e6 / span, 100.0 * k->ns / (g->total_ns ? g->total_ns : 1), k->k.w, k->k.h, k->k.ncolor,
                     k->k.fmt[0], k->k.fmt[1], k->k.dfmt, k->k.msaa, k->k.load, k->k.nocomp, k->k.storage, k->count,
                     k->ns / 1e3 / k->count, k->draws, (unsigned long long)k->prims);
        if (k->icalls)
            VKB_INFO("      %u indirect-count draw calls (up to %llu draws, not in the draw count above)", k->icalls, (unsigned long long)k->imax);
        if (k->k.kind == SEG_PASS && k->barriers) VKB_INFO("      %u barriers inside", k->barriers);
        if ((k->k.kind == SEG_PASS || k->dispatches) && i < (by_pipe ? 12u : 4u))
            for (int j = 0; j < (by_pipe ? 1 : 4) && k->worst.pipe[j]; j++)
            {
                gp_pipe *pp = g->pipes[hk((uint64_t)k->worst.pipe[j], VIEW_BUCKETS)];
                while (pp && pp->p != k->worst.pipe[j]) pp = pp->next;
                VKB_INFO("      worst %.0f us: pipeline %p %u draws/dispatches %llu prims/workgroups: %s", k->worst_ns / 1e3, (void *)k->worst.pipe[j],
                         k->worst.pdraws[j], (unsigned long long)k->worst.pprims[j], pp ? pp->desc : "not seen created");
            }
    }
    tail_rollup(g, g->nkeys < top ? g->nkeys : top, span);
    if (g->made_new) {
        char line[600];
        int len = 0;
        for (int f = 0; f < 256 && len < (int)sizeof(line) - 24; f++)
            if (g->made[f][0] || g->made[f][1]) len += snprintf(line + len, sizeof(line) - (size_t)len, " %d:%u/%u", f, g->made[f][0], g->made[f][0] + g->made[f][1]);
        VKB_INFO("  optimal-tiling images made so far, format:with AFBC/all:%s", line);
        g->made_new = 0;
    }
    g->nkeys = 0;
    g->total_ns = 0;
    g->cbs_read = g->cbs_dropped = g->cbs_cut = g->most_stamps = 0;
    g->cbs_begun = g->cbs_ended = g->cbs_freed = g->cbs_secondary = 0;
    g->since = now;
}

static void unpend(vkb_gprof *g, gp_cb *e)
{
    if (!e->pending) return;
    e->pending = 0;
    for (gp_cb **pp = &g->pending; *pp; pp = &(*pp)->pnext)
        if (*pp == e) {
            *pp = e->pnext;
            break;
        }
    e->pnext = NULL;
    if (g->cbs_pending_n) g->cbs_pending_n--;
}

/* Called with the lock held. Reads a finished command buffer's stamps without waiting. final: it is being begun again or freed,
 * so what is not readable now never will be (dropped); otherwise not readable is tried again until DROP_S old. */
static void consume(vkb_gprof *g, gp_cb *e, int final)
{
    if (!e->pending) return;
    if (e->n < 2) {
        unpend(g, e);
        return;
    }
    uint64_t *ts = g->ts;
    VkResult r = VK_SUCCESS;
    for (uint32_t k = 0; k * POOL_Q < e->n && r == VK_SUCCESS; k++) {
        uint32_t cnt = e->n - k * POOL_Q < POOL_Q ? e->n - k * POOL_Q : POOL_Q;
        r = e->pool[k] ? g->results(g->dev, e->pool[k], 0, cnt, sizeof(uint64_t) * cnt, ts + (size_t)k * POOL_Q, sizeof(uint64_t),
                                    VK_QUERY_RESULT_64_BIT)
                       : VK_NOT_READY;
    }
    int stale = r == VK_SUCCESS && e->have_last && ts[0] == e->last_t0 && ts[e->n - 1] == e->last_t1;
    if (r != VK_SUCCESS || stale) {
        if (!final && now_s() - e->ended_at < DROP_S) return;
        unpend(g, e);
        g->cbs_dropped++; /* recorded, never submitted (or its results lost with the pool) */
        return;
    }
    e->have_last = 1;
    e->last_t0 = ts[0];
    e->last_t1 = ts[e->n - 1];
    unpend(g, e);
    g->cbs_read++;
    if (e->cut) g->cbs_cut++;
    if (e->n > g->most_stamps) g->most_stamps = e->n;
    for (uint32_t i = 0; i + 1 < e->n; i++) {
        uint64_t d = ((ts[i + 1] - ts[i]) & g->mask);
        uint64_t ns = (uint64_t)(d * g->period_ns);
        if (ns > 2000000000ull) continue; /* wrapped or bogus */
        const gp_seg *s = &e->seg[i];
        if (s->kind == SEG_BETWEEN && !s->ops && !s->dispatches && ns < 2000) continue;
        g->total_ns += ns;
        gp_key *k = NULL;
        for (uint32_t j = 0; j < g->nkeys; j++)
            if (same_shape(&g->keys[j].k, s)) {
                k = &g->keys[j];
                break;
            }
        if (!k && g->nkeys < KEYS) {
            k = &g->keys[g->nkeys++];
            memset(k, 0, sizeof(*k));
            k->k = *s;
        }
        if (!k) continue;
        if (ns > k->worst_ns) {
            k->worst_ns = ns;
            k->worst = *s;
        }
        k->ns += ns;
        k->count++;
        k->draws += s->draws;
        k->dispatches += s->dispatches;
        k->prims += s->prims;
        k->icalls += s->icalls;
        k->imax += s->imax;
        k->ops += s->ops;
        k->barriers += s->barriers;
    }
}

/* Called with the lock held: the entry and its pool go (the command buffer is freed). */
static void cb_remove(vkb_gprof *g, gp_cb *e)
{
    consume(g, e, 1);
    unpend(g, e);
    unsigned b = hk((uint64_t)(uintptr_t)e->cb, CB_BUCKETS);
    for (gp_cb **pp = &g->cbs[b]; *pp; pp = &(*pp)->next)
        if (*pp == e) {
            *pp = e->next;
            break;
        }
    for (int k = 0; k < MAX_POOLS; k++)
        if (g->destroy_pool && e->pool[k]) {
            g->destroy_pool(g->dev, e->pool[k], NULL);
            if (g->auto_pools) g->auto_pools--;
        }
    free(e->seg);
    free(e);
}

static void auto_disarm(vkb_gprof *g, double now, const char *why);
static void auto_summary(vkb_gprof *g, double now);

/* The timer thread: finished command buffers read (without waiting), the summary every period_s whether or not anything came. */
static void *gp_thread(void *arg)
{
    vkb_gprof *g = arg;
    while (!__atomic_load_n(&g->stop, __ATOMIC_ACQUIRE)) {
        usleep(100000);
        pthread_mutex_lock(&g->lock);
        gp_cb *e = g->pending;
        for (int budget = POLL_BUDGET; e && budget > 0; budget--) {
            gp_cb *next = e->pnext;
            consume(g, e, 0);
            e = next;
        }
        double now = now_s();
        if (g->auto_mode) {
            if (g->armed && now - g->armed_at >= g->arm_s) auto_disarm(g, now, "its time is up");
            else if (g->drain && (!g->pending || now >= g->drain_until)) {
                auto_summary(g, now);
                pthread_mutex_unlock(&g->lock);
                break;
            }
        } else if (now - g->since >= g->period_s)
            report(g, now);
        pthread_mutex_unlock(&g->lock);
    }
    return NULL;
}

/* Closes the open span with a stamp and opens the next. Outside render passes only. */
static gp_seg *next_seg(vkb_gprof *g, gp_cb *e, VkCommandBuffer cb)
{
    if (e->secondary || !e->on) return NULL;
    uint32_t k = e->n / POOL_Q;
    int room = e->n < MAX_Q && (e->n < e->segcap || e->segcap < MAX_Q);
    if (room && k >= e->npools_reset) { /* the next pool: made once per buffer, reset here (outside render passes) */
        VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, POOL_Q, 0};
        if (!e->pool[k] && g->auto_mode && (g->arm_pools >= arm_pools_max || g->auto_pools >= 4 * arm_pools_max))
            e->pool[k] = VK_NULL_HANDLE; /* auto: bounded per arm and per device */
        else if (!e->pool[k]) {
            if (g->create_pool(g->dev, &qi, NULL, &e->pool[k]) != VK_SUCCESS) e->pool[k] = VK_NULL_HANDLE;
            else g->auto_pools++, g->arm_pools++;
        }
        if (e->pool[k]) {
            g->reset(cb, e->pool[k], 0, POOL_Q);
            e->npools_reset = k + 1;
        } else
            room = 0;
    }
    if (room && e->n >= e->segcap) {
        uint32_t cap = e->segcap ? e->segcap * 2 : 64;
        if (cap > MAX_Q) cap = MAX_Q;
        gp_seg *ns = realloc(e->seg, sizeof(gp_seg) * cap);
        if (ns) {
            e->seg = ns;
            e->segcap = cap;
        } else
            room = 0;
    }
    if (!room) { /* measured up to here; the buffer is still ended and read */
        e->cut = 1;
        e->on = 0;
        return NULL;
    }
    g->stamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, e->pool[k], e->n % POOL_Q);
    e->n++;
    if (e->n >= MAX_Q) return NULL; /* the last stamp closes, opens nothing */
    gp_seg *s = &e->seg[e->n - 1];
    memset(s, 0, sizeof(*s));
    s->bound = e->bound;
    return s;
}

static gp_seg *open_seg(gp_cb *e)
{
    if (!e || !e->on) return NULL;
    if (e->secondary) return &e->seg0;
    return e->n >= 1 && e->n < MAX_Q && e->n <= e->segcap ? &e->seg[e->n - 1] : NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    vkb_gprof *g = cur();
    VkResult r = g->begin(cb, bi);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&g->lock);
    if (g->auto_mode && !g->armed) { /* a call that came in through a wrapper just before the hooks were taken out */
        pthread_mutex_unlock(&g->lock);
        return r;
    }
    gp_cb *e = cb_get(g, cb, 1);
    /* The level is what vkAllocateCommandBuffers said; a pInheritanceInfo on a primary is ignored by the driver and passed by some apps. */
    int sec = e ? (e->lvl_known ? e->lvl_secondary : (bi && bi->pInheritanceInfo && (bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT))) : 0;
    if (e && sec) {
        /* Secondary (DXVK records its render passes' draws in them): counts only, added to the
         * primary's open span when executed. */
        consume(g, e, 1);
        g->cbs_secondary++;
        e->secondary = 1;
        e->n = 1;
        e->on = 1;
        e->bound = VK_NULL_HANDLE;
        memset(&e->seg0, 0, sizeof(e->seg0));
    } else if (e) {
        consume(g, e, 1);
        if (e->secondary) e->have_last = 0;
        e->secondary = 0;
        e->cut = 0;
        e->n = 0;
        /* every pool the buffer has is reset here, so a pool is reset mid-recording only the first time the buffer grows into it
         * (vkd3d-proton's suspended render passes would otherwise get resets between their parts) */
        e->npools_reset = 0;
        while (e->npools_reset < MAX_POOLS && e->pool[e->npools_reset]) g->reset(cb, e->pool[e->npools_reset++], 0, POOL_Q);
        e->on = 1;
        e->bound = VK_NULL_HANDLE;
        g->cbs_begun++;
        next_seg(g, e, cb);
        if (!e->n) { /* no pool: not profiled (counted in the auto summary) */
            e->on = e->cut = 0;
            if (g->auto_mode) g->cbs_nopool++;
        }
    }
    pthread_mutex_unlock(&g->lock);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_EndCommandBuffer(VkCommandBuffer cb)
{
    vkb_gprof *g = cur();
    pthread_mutex_lock(&g->lock);
    gp_cb *e = cb_get(g, cb, 0);
    /* Also a buffer that ran out of stamps (cut): before 11-22 it was never ended nor read */
    if (e && !e->secondary && (e->on || e->cut) && e->n) {
        next_seg(g, e, cb);
        e->on = 0;
        g->cbs_ended++;
        if (e->n >= 2 && !e->pending) {
            e->pending = 1;
            e->ended_at = now_s();
            e->pnext = g->pending;
            g->pending = e;
            g->cbs_pending_n++;
        }
    }
    pthread_mutex_unlock(&g->lock);
    return g->end(cb);
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
    vkb_gprof *g = cur();
    VkResult r = g->alloc_cbs(d, ai, out);
    if (r != VK_SUCCESS || !ai) return r;
    pthread_mutex_lock(&g->lock);
    for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
        gp_cb *e = cb_get(g, out[i], 1);
        if (!e) continue;
        unpend(g, e); /* a handle of a freed or destroyed buffer coming back */
        e->have_last = 0;
        e->on = 0;
        e->n = 0;
        e->secondary = 0;
        e->lvl_known = 1;
        e->lvl_secondary = ai->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        e->cmdpool = ai->commandPool;
    }
    pthread_mutex_unlock(&g->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL gp_FreeCommandBuffers(VkDevice d, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs)
{
    vkb_gprof *g = cur();
    pthread_mutex_lock(&g->lock);
    for (uint32_t i = 0; cbs && i < n; i++) {
        gp_cb *e = cb_get(g, cbs[i], 0);
        if (e) {
            g->cbs_freed++;
            cb_remove(g, e);
        }
    }
    pthread_mutex_unlock(&g->lock);
    g->free_cbs(d, pool, n, cbs);
}

/* Its command buffers are freed with it. */
static VKAPI_ATTR void VKAPI_CALL gp_DestroyCommandPool(VkDevice d, VkCommandPool pool, const VkAllocationCallbacks *a)
{
    vkb_gprof *g = cur();
    pthread_mutex_lock(&g->lock);
    for (int b = 0; b < CB_BUCKETS; b++)
        for (gp_cb *e = g->cbs[b], *nx; e; e = nx) {
            nx = e->next;
            if (e->cmdpool == pool && pool != VK_NULL_HANDLE) {
                g->cbs_freed++;
                cb_remove(g, e);
            }
        }
    pthread_mutex_unlock(&g->lock);
    g->destroy_cmdpool(d, pool, a);
}

static void pass_begin(vkb_gprof *g, VkCommandBuffer cb, const VkRenderingInfo *ri, const VkRenderPassBeginInfo *bi)
{
    pthread_mutex_lock(&g->lock);
    gp_cb *e = cb_get(g, cb, 0);
    gp_seg *s = e ? next_seg(g, e, cb) : NULL;
    if (s) {
        s->kind = SEG_PASS;
        if (ri) {
            s->w = ri->renderArea.extent.width;
            s->h = ri->renderArea.extent.height;
            s->ncolor = (uint8_t)ri->colorAttachmentCount;
            for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) {
                const VkRenderingAttachmentInfo *a = &ri->pColorAttachments[i];
                gp_view *v = a->imageView ? view_get(g, a->imageView) : NULL;
                if (i < 2) s->fmt[i] = v ? v->fmt : 0;
                if (v && v->samples > s->msaa) s->msaa = (uint8_t)v->samples;
                if (a->imageView && a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && i < 7) s->load |= 1u << i;
                if (v && v->nocomp && i < 7) s->nocomp |= 1u << i;
                if (v && v->storage && i < 7) s->storage |= 1u << i;
            }
            const VkRenderingAttachmentInfo *d = ri->pDepthAttachment;
            if (d && d->imageView) {
                gp_view *v = view_get(g, d->imageView);
                s->dfmt = v ? v->fmt : 1;
                if (d->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) s->load |= 0x80;
                if (v && v->nocomp) s->nocomp |= 0x80;
                if (v && v->storage) s->storage |= 0x80;
            }
        } else if (bi) {
            s->w = bi->renderArea.extent.width;
            s->h = bi->renderArea.extent.height;
        }
    }
    pthread_mutex_unlock(&g->lock);
}

static void pass_end(vkb_gprof *g, VkCommandBuffer cb)
{
    pthread_mutex_lock(&g->lock);
    gp_cb *e = cb_get(g, cb, 0);
    if (e) next_seg(g, e, cb);
    pthread_mutex_unlock(&g->lock);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    vkb_gprof *g = cur();
    if (!(ri && (ri->flags & VK_RENDERING_RESUMING_BIT))) pass_begin(g, cb, ri, NULL);
    g->begin_rendering(cb, ri);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdEndRendering(VkCommandBuffer cb)
{
    vkb_gprof *g = cur();
    g->end_rendering(cb);
    pass_end(g, cb);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c)
{
    vkb_gprof *g = cur();
    pass_begin(g, cb, NULL, bi);
    g->begin_pass(cb, bi, c);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, const VkSubpassBeginInfo *si)
{
    vkb_gprof *g = cur();
    pass_begin(g, cb, NULL, bi);
    g->begin_pass2(cb, bi, si);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdEndRenderPass(VkCommandBuffer cb)
{
    vkb_gprof *g = cur();
    g->end_pass(cb);
    pass_end(g, cb);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdEndRenderPass2(VkCommandBuffer cb, const VkSubpassEndInfo *ei)
{
    vkb_gprof *g = cur();
    g->end_pass2(cb, ei);
    pass_end(g, cb);
}

static void add_pipe(gp_seg *s, VkPipeline p, uint32_t draws, uint64_t prims)
{
    for (int j = 0; j < 4; j++) {
        if (s->pipe[j] && s->pipe[j] != p) continue;
        s->pipe[j] = p;
        s->pdraws[j] += draws;
        s->pprims[j] += prims;
        return;
    }
}

static void count2(vkb_gprof *g, VkCommandBuffer cb, uint32_t draws, uint32_t dispatches, uint64_t prims, uint32_t icalls, uint64_t imax)
{
    pthread_mutex_lock(&g->lock);
    gp_seg *s = open_seg(cb_get(g, cb, 0));
    if (s) {
        s->icalls += icalls;
        s->imax += imax;
        if (icalls) add_pipe(s, s->bound, icalls, 0);
        s->draws += draws;
        s->dispatches += dispatches;
        s->prims += prims;
        if (draws) add_pipe(s, s->bound, draws, prims);
        else if (dispatches) add_pipe(s, cb_get(g, cb, 0)->cbound, dispatches, prims);
    }
    pthread_mutex_unlock(&g->lock);
}

static void count(vkb_gprof *g, VkCommandBuffer cb, uint32_t draws, uint32_t dispatches, uint64_t prims)
{
    count2(g, cb, draws, dispatches, prims, 0, 0);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *cbs)
{
    vkb_gprof *g = cur();
    pthread_mutex_lock(&g->lock);
    gp_seg *s = open_seg(cb_get(g, cb, 0));
    for (uint32_t i = 0; s && i < n; i++) {
        gp_cb *x = cb_get(g, cbs[i], 0);
        if (!x || !x->secondary) continue;
        const gp_seg *y = &x->seg0;
        s->draws += y->draws;
        s->dispatches += y->dispatches;
        s->prims += y->prims;
        s->icalls += y->icalls;
        s->imax += y->imax;
        for (int j = 0; j < 4 && y->pipe[j]; j++) add_pipe(s, y->pipe[j], y->pdraws[j], y->pprims[j]);
    }
    pthread_mutex_unlock(&g->lock);
    g->execute(cb, n, cbs);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    vkb_gprof *g = cur();
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        pthread_mutex_lock(&g->lock);
        gp_cb *e = cb_get(g, cb, 0);
        if (e) e->bound = p;
        gp_seg *s = open_seg(e);
        if (s) s->bound = p;
        pthread_mutex_unlock(&g->lock);
    } else if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
        pthread_mutex_lock(&g->lock);
        gp_cb *e = cb_get(g, cb, 0);
        if (e) e->cbound = p;
        pthread_mutex_unlock(&g->lock);
    }
    g->bind(cb, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    vkb_gprof *g = cur();
    count(g, cb, 1, 0, (uint64_t)vc * ic);
    g->draw(cb, vc, ic, fv, fi);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDrawIndexed(VkCommandBuffer cb, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo, uint32_t fin)
{
    vkb_gprof *g = cur();
    count(g, cb, 1, 0, (uint64_t)ic * inst);
    g->draw_indexed(cb, ic, inst, fi, vo, fin);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{
    vkb_gprof *g = cur();
    count(g, cb, n, 0, 0);
    g->draw_indirect(cb, b, o, n, st);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{
    vkb_gprof *g = cur();
    count(g, cb, n, 0, 0);
    g->draw_indexed_indirect(cb, b, o, n, st);
}

/* vkd3d-proton's draws: ExecuteIndirect and its multi-draw and stream-out forms. The count is read by the GPU: the calls are counted,
 * with the most draws they could make. */
static VKAPI_ATTR void VKAPI_CALL gp_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t max, uint32_t st)
{
    vkb_gprof *g = cur();
    count2(g, cb, 0, 0, 0, 1, max);
    g->draw_indirect_count(cb, b, o, cbuf, co, max, st);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t max,
                                                                 uint32_t st)
{
    vkb_gprof *g = cur();
    count2(g, cb, 0, 0, 0, 1, max);
    g->draw_indexed_indirect_count(cb, b, o, cbuf, co, max, st);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDrawMultiEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawInfoEXT *v, uint32_t inst, uint32_t fi, uint32_t st)
{
    vkb_gprof *g = cur();
    uint64_t prims = 0;
    for (uint32_t i = 0; v && i < n; i++) prims += (uint64_t)((const VkMultiDrawInfoEXT *)((const char *)v + (size_t)i * (st ? st : sizeof(*v))))->vertexCount * inst;
    count(g, cb, n, 0, prims);
    g->draw_multi(cb, n, v, inst, fi, st);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDrawMultiIndexedEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawIndexedInfoEXT *v, uint32_t inst, uint32_t fi,
                                                            uint32_t st, const int32_t *vo)
{
    vkb_gprof *g = cur();
    uint64_t prims = 0;
    for (uint32_t i = 0; v && i < n; i++) prims += (uint64_t)((const VkMultiDrawIndexedInfoEXT *)((const char *)v + (size_t)i * (st ? st : sizeof(*v))))->indexCount * inst;
    count(g, cb, n, 0, prims);
    g->draw_multi_indexed(cb, n, v, inst, fi, st, vo);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDrawIndirectByteCountEXT(VkCommandBuffer cb, uint32_t inst, uint32_t fi, VkBuffer cb2, VkDeviceSize co, uint32_t cbo,
                                                                 uint32_t vs)
{
    vkb_gprof *g = cur();
    count(g, cb, 1, 0, 0);
    g->draw_bytecount(cb, inst, fi, cb2, co, cbo, vs);
}

/* A command outside render passes: a new span when its kind differs from the open one's, and
 * under =2 a dispatch with another compute pipeline than the open run's (its pipe[0]). */
static void op(vkb_gprof *g, VkCommandBuffer cb, int kind)
{
    pthread_mutex_lock(&g->lock);
    gp_cb *e = cb_get(g, cb, 0);
    gp_seg *s = open_seg(e);
    int other_pipe = by_pipe && kind == OP_DISPATCH && s && s->sub == OP_DISPATCH && s->dispatches && s->pipe[0] != e->cbound;
    if (s && s->kind == SEG_BETWEEN && (s->sub != kind || other_pipe)) {
        s = next_seg(g, e, cb);
        if (s) s->sub = (uint8_t)kind;
    }
    if (s) s->ops++;
    pthread_mutex_unlock(&g->lock);
}

#define OP_HOOK(name, kind, params, args)                     \
    static VKAPI_ATTR void VKAPI_CALL gp_##name params        \
    {                                                         \
        vkb_gprof *g = cur();                                 \
        op(g, cb, kind);                                      \
        g->o.name args;                                       \
    }
OP_HOOK(vkCmdCopyBufferToImage, OP_UPLOAD, (VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r),
        (cb, s, d, l, n, r))
OP_HOOK(vkCmdCopyBufferToImage2, OP_UPLOAD, (VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *i), (cb, i))
OP_HOOK(vkCmdCopyImage, OP_IMGCOPY,
        (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r),
        (cb, s, sl, d, dl, n, r))
OP_HOOK(vkCmdCopyImage2, OP_IMGCOPY, (VkCommandBuffer cb, const VkCopyImageInfo2 *i), (cb, i))
OP_HOOK(vkCmdBlitImage, OP_IMGCOPY,
        (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r, VkFilter f),
        (cb, s, sl, d, dl, n, r, f))
OP_HOOK(vkCmdBlitImage2, OP_IMGCOPY, (VkCommandBuffer cb, const VkBlitImageInfo2 *i), (cb, i))
OP_HOOK(vkCmdResolveImage, OP_IMGCOPY,
        (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve *r),
        (cb, s, sl, d, dl, n, r))
OP_HOOK(vkCmdResolveImage2, OP_IMGCOPY, (VkCommandBuffer cb, const VkResolveImageInfo2 *i), (cb, i))
OP_HOOK(vkCmdCopyImageToBuffer, OP_IMGCOPY, (VkCommandBuffer cb, VkImage s, VkImageLayout l, VkBuffer d, uint32_t n, const VkBufferImageCopy *r),
        (cb, s, l, d, n, r))
OP_HOOK(vkCmdCopyImageToBuffer2, OP_IMGCOPY, (VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *i), (cb, i))
OP_HOOK(vkCmdCopyBuffer, OP_BUFCOPY, (VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r), (cb, s, d, n, r))
OP_HOOK(vkCmdCopyBuffer2, OP_BUFCOPY, (VkCommandBuffer cb, const VkCopyBufferInfo2 *i), (cb, i))
OP_HOOK(vkCmdFillBuffer, OP_BUFCOPY, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize sz, uint32_t v), (cb, b, o, sz, v))
OP_HOOK(vkCmdUpdateBuffer, OP_BUFCOPY, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize sz, const void *p), (cb, b, o, sz, p))
OP_HOOK(vkCmdClearColorImage, OP_CLEAR,
        (VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n, const VkImageSubresourceRange *r),
        (cb, i, l, c, n, r))
OP_HOOK(vkCmdClearDepthStencilImage, OP_CLEAR,
        (VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *c, uint32_t n, const VkImageSubresourceRange *r),
        (cb, i, l, c, n, r))

static void barrier(vkb_gprof *g, VkCommandBuffer cb)
{
    pthread_mutex_lock(&g->lock);
    gp_seg *s = open_seg(cb_get(g, cb, 0));
    if (s) s->barriers++;
    pthread_mutex_unlock(&g->lock);
}

static VKAPI_ATTR void VKAPI_CALL gp_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags f,
                                                          uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
                                                          uint32_t ni, const VkImageMemoryBarrier *im)
{
    vkb_gprof *g = cur();
    barrier(g, cb);
    g->o.vkCmdPipelineBarrier(cb, ss, ds, f, nm, m, nb, b, ni, im);
}

static VKAPI_ATTR void VKAPI_CALL gp_vkCmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    vkb_gprof *g = cur();
    barrier(g, cb);
    g->o.vkCmdPipelineBarrier2(cb, d);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{
    vkb_gprof *g = cur();
    op(g, cb, OP_DISPATCH);
    count(g, cb, 0, 1, (uint64_t)x * y * z); /* workgroups, as the dispatches' "prims" */
    g->dispatch(cb, x, y, z);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o)
{
    vkb_gprof *g = cur();
    op(g, cb, OP_DISPATCH);
    count(g, cb, 0, 1, 0);
    g->dispatch_indirect(cb, b, o);
}

static VKAPI_ATTR void VKAPI_CALL gp_CmdDispatchBase(VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x, uint32_t y, uint32_t z)
{
    vkb_gprof *g = cur();
    op(g, cb, OP_DISPATCH);
    count(g, cb, 0, 1, (uint64_t)x * y * z);
    g->dispatch_base(cb, bx, by, bz, x, y, z);
}

/* The hang detector's name for the code (vkb_spv_app_hash: FNV-1a, a module a SPIR-V fix or erratum rewrote named by the code it
 * came from), so a stage this profiler names is the stage VKBRIDGE_SKIP_SHADERS=h-<hash> drops. Plain FNV-1a of what reached this
 * layer named a rewritten stage by code no other layer names: on a Mali-G925 tablet The Witcher 3's tessellation stages, which
 * the SPIR-V fixes rewrite above this layer, were 'g-9100e37ac628481f' here and never matched the skip list (11-21, w3tess). */
static uint64_t spv_hash(const uint32_t *code, size_t size)
{
    return vkb_spv_app_hash(code, size);
}

/* With dump-spirv on, each distinct module once under its hash. */
/* Set by the dispatch-table wrappers for the call they make: the shared body calls the table's next pointer, not the driver
 * table's, and clears it first (a layer beneath may come back through the driver table). */
static __thread int via_dt;

/* Called with the lock held: the newest entry of a pipeline (handles are reused once destroyed). */
static gp_pipe *pipe_newest(vkb_gprof *g, VkPipeline p)
{
    for (gp_pipe *pp = g->pipes[hk((uint64_t)p, VIEW_BUCKETS)]; pp; pp = pp->next)
        if (pp->p == p) return pp;
    return NULL;
}

/* Called with the lock held: pp kept unless the newest entry of its handle says the same (both tables saw the create). */
static void pipe_keep(vkb_gprof *g, gp_pipe *pp)
{
    gp_pipe *old = pipe_newest(g, pp->p);
    if (old && !strcmp(old->desc, pp->desc)) {
        free(pp);
        return;
    }
    unsigned b = hk((uint64_t)pp->p, VIEW_BUCKETS);
    pp->next = g->pipes[b];
    g->pipes[b] = pp;
}

static uint64_t note_code(const uint32_t *code, size_t size)
{
    uint64_t h = spv_hash(code, size);
    if (vkb_emu_dumping() || by_pipe) {
        char path[600];
        snprintf(path, sizeof(path), "%s/dump-spirv/g-%016llx.spv", vkb_pcache_dir(), (unsigned long long)h);
        if (access(path, F_OK) != 0 && vkb_dump_take()) {
            FILE *f = fopen(path, "wb");
            if (f) {
                fwrite(code, 1, size, f);
                fclose(f);
            }
        }
    }
    return h;
}

/* On the driver table: what reaches the driver, emulation rewrites included. */
static VKAPI_ATTR VkResult VKAPI_CALL gp_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                            VkShaderModule *out)
{
    vkb_gprof *g = cur();
    int dt = via_dt;
    via_dt = 0;
    VkResult r = (dt ? g->create_mod_dt : g->create_mod)(d, ci, a, out);
    if (r == VK_SUCCESS && ci && ci->pCode) {
        gp_mod *m = calloc(1, sizeof(*m));
        if (m) {
            m->m = *out;
            m->hash = note_code(ci->pCode, ci->codeSize);
            pthread_mutex_lock(&g->lock);
            unsigned b = hk((uint64_t)*out, VIEW_BUCKETS);
            gp_mod *old = g->mods[b];
            while (old && old->m != *out) old = old->next;
            if (old && old->hash == m->hash) free(m);
            else {
                m->next = g->mods[b];
                g->mods[b] = m;
            }
            pthread_mutex_unlock(&g->lock);
        }
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_CreateShaderModuleDt(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                              VkShaderModule *out)
{
    via_dt = 1;
    return gp_CreateShaderModule(d, ci, a, out);
}

static uint64_t stage_hash(vkb_gprof *g, const VkPipelineShaderStageCreateInfo *st)
{
    if (st->module) {
        /* Handles are reused once a module is destroyed: the newest entry is the live one. */
        for (gp_mod *m = g->mods[hk((uint64_t)st->module, VIEW_BUCKETS)]; m; m = m->next)
            if (m->m == st->module) return m->hash;
        return 0;
    }
    for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *mi = (const VkShaderModuleCreateInfo *)b;
            return mi->pCode ? note_code(mi->pCode, mi->codeSize) : 0;
        }
    return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                 const VkAllocationCallbacks *a, VkPipeline *out)
{
    vkb_gprof *g = cur();
    int dt = via_dt;
    via_dt = 0;
    /* The stages' hashes are taken BEFORE the call: the layers beneath change the create info in place (a stage's chain or
     * module swapped for one of their own, freed when the call returns), so after it a module-less stage's pNext can point at
     * memory that is gone (SH2 on the Ultra: a chain pointer 0x7 read here, a contained crash, the game's device lost). */
    size_t total = 0;
    for (uint32_t i = 0; i < n; i++) total += ci[i].pStages ? ci[i].stageCount : 0;
    uint64_t pre1[32], *pre = total <= 32 ? pre1 : malloc(total * sizeof(*pre));
    if (pre) {
        pthread_mutex_lock(&g->lock);
        size_t k = 0;
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t j = 0; ci[i].pStages && j < ci[i].stageCount; j++) pre[k++] = stage_hash(g, &ci[i].pStages[j]);
        pthread_mutex_unlock(&g->lock);
    }
    VkShaderStageFlagBits stg1[32], *stg = total <= 32 ? stg1 : malloc(total * sizeof(*stg));
    if (stg) {
        size_t k = 0;
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t j = 0; ci[i].pStages && j < ci[i].stageCount; j++) stg[k++] = ci[i].pStages[j].stage;
    }
    uint32_t cnt1[8], *cnt = n <= 8 ? cnt1 : malloc((n ? n : 1) * sizeof(*cnt));
    if (cnt)
        for (uint32_t i = 0; i < n; i++) cnt[i] = ci[i].pStages ? ci[i].stageCount : 0;
    VkResult r = (dt ? g->gfx_dt : g->gfx)(d, c, n, ci, a, out);
    if (r < 0 || !cnt) {
        if (pre && pre != pre1) free(pre);
        if (stg && stg != stg1) free(stg);
        if (cnt && cnt != cnt1) free(cnt);
        return r;
    }
    pthread_mutex_lock(&g->lock);
    size_t off = 0;
    for (uint32_t i = 0; i < n; off += cnt[i], i++) {
        if (!out[i]) continue;
        gp_pipe *pp = calloc(1, sizeof(*pp));
        if (!pp) break;
        pp->p = out[i];
        int len = 0;
        for (uint32_t j = 0; j < cnt[i] && len < (int)sizeof(pp->desc) - 40; j++)
            len += snprintf(pp->desc + len, sizeof(pp->desc) - (size_t)len, "%s0x%x:%016llx", j ? " " : "", stg ? stg[off + j] : 0,
                            (unsigned long long)(pre ? pre[off + j] : 0));
        for (uint32_t j = 0; stg && j < cnt[i]; j++)
            if (!j || stg[off + j] == VK_SHADER_STAGE_FRAGMENT_BIT) {
                pp->group = pre ? pre[off + j] : 0;
                pp->group_stage = stg[off + j];
            }
        const VkPipelineInputAssemblyStateCreateInfo *ia = ci[i].pInputAssemblyState;
        const VkPipelineRasterizationStateCreateInfo *rs = ci[i].pRasterizationState;
        const VkPipelineVertexInputStateCreateInfo *vi = ci[i].pVertexInputState;
        if (len < (int)sizeof(pp->desc) - 40)
            snprintf(pp->desc + len, sizeof(pp->desc) - (size_t)len, " | topo %d discard %d vb %u va %u flags 0x%x", ia ? (int)ia->topology : -1,
                     rs ? (int)rs->rasterizerDiscardEnable : -1, vi ? vi->vertexBindingDescriptionCount : 0,
                     vi ? vi->vertexAttributeDescriptionCount : 0, ci[i].flags);
        pipe_keep(g, pp);
    }
    pthread_mutex_unlock(&g->lock);
    if (pre && pre != pre1) free(pre);
    if (stg && stg != stg1) free(stg);
    if (cnt != cnt1) free(cnt);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                                const VkAllocationCallbacks *a, VkPipeline *out)
{
    vkb_gprof *g = cur();
    int dt = via_dt;
    via_dt = 0;
    /* hashed before the call, as the graphics ones (the layers beneath change the create info in place) */
    uint64_t pre1[8], *pre = n <= 8 ? pre1 : malloc((n ? n : 1) * sizeof(*pre));
    if (pre) {
        pthread_mutex_lock(&g->lock);
        for (uint32_t i = 0; i < n; i++) pre[i] = stage_hash(g, &ci[i].stage);
        pthread_mutex_unlock(&g->lock);
    }
    VkResult r = (dt ? g->comp_dt : g->comp)(d, c, n, ci, a, out);
    if (r < 0) {
        if (pre && pre != pre1) free(pre);
        return r;
    }
    pthread_mutex_lock(&g->lock);
    for (uint32_t i = 0; i < n; i++) {
        if (!out[i]) continue;
        gp_pipe *pp = calloc(1, sizeof(*pp));
        if (!pp) break;
        pp->p = out[i];
        pp->group = pre ? pre[i] : 0;
        pp->group_stage = VK_SHADER_STAGE_COMPUTE_BIT;
        snprintf(pp->desc, sizeof(pp->desc), "0x20:%016llx | compute", (unsigned long long)pp->group);
        pipe_keep(g, pp);
    }
    pthread_mutex_unlock(&g->lock);
    if (pre && pre != pre1) free(pre);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_CreateGraphicsPipelinesDt(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                   const VkAllocationCallbacks *a, VkPipeline *out)
{
    via_dt = 1;
    return gp_CreateGraphicsPipelines(d, c, n, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_CreateComputePipelinesDt(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                                  const VkAllocationCallbacks *a, VkPipeline *out)
{
    via_dt = 1;
    return gp_CreateComputePipelines(d, c, n, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    vkb_gprof *g = cur();
    VkResult r = g->create_view(d, ci, a, out);
    if (r == VK_SUCCESS && ci) {
        gp_view *v = calloc(1, sizeof(*v));
        if (v) {
            v->v = *out;
            v->fmt = (uint32_t)ci->format;
            pthread_mutex_lock(&g->lock);
            for (gp_img *im = g->imgs[hk((uint64_t)ci->image, VIEW_BUCKETS)]; im; im = im->next)
                if (im->i == ci->image) {
                    v->samples = im->samples;
                    v->nocomp = im->nocomp;
                    v->storage = im->storage;
                    break;
                }
            unsigned b = hk((uint64_t)*out, VIEW_BUCKETS);
            v->next = g->views[b];
            g->views[b] = v;
            pthread_mutex_unlock(&g->lock);
        }
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    vkb_gprof *g = cur();
    VkResult r = g->create_img(d, ci, a, out);
    if (r != VK_SUCCESS || !ci) return r;
    int nocomp = -1;
    if (g->layout2 && ci->tiling == VK_IMAGE_TILING_OPTIMAL) {
        VkImageCompressionPropertiesEXT cp = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT, NULL, 0, 0};
        VkSubresourceLayout2KHR l = {VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2_KHR, &cp, {0}};
        VkImageAspectFlags asp = (ci->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        VkImageSubresource2KHR sr = {VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2_KHR, NULL, {asp, 0, 0}};
        g->layout2(d, *out, &sr, &l);
        nocomp = cp.imageCompressionFlags == VK_IMAGE_COMPRESSION_DISABLED_EXT;
        if (ci->format < 256) {
            pthread_mutex_lock(&g->lock);
            g->made[ci->format][nocomp]++;
            g->made_new = 1;
            pthread_mutex_unlock(&g->lock);
        }
    }
    if (!(ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) return r;
    gp_img *im = calloc(1, sizeof(*im));
    if (!im) return r;
    im->i = *out;
    im->samples = ci->samples > 1 ? (uint32_t)ci->samples : 0;
    im->storage = (ci->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    im->nocomp = nocomp == 1;
    pthread_mutex_lock(&g->lock);
    unsigned b = hk((uint64_t)*out, VIEW_BUCKETS);
    im->next = g->imgs[b];
    g->imgs[b] = im;
    pthread_mutex_unlock(&g->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL gp_DestroyImage(VkDevice d, VkImage x, const VkAllocationCallbacks *a)
{
    vkb_gprof *g = cur();
    if (x) {
        pthread_mutex_lock(&g->lock);
        for (gp_img **p = &g->imgs[hk((uint64_t)x, VIEW_BUCKETS)]; *p; p = &(*p)->next)
            if ((*p)->i == x) {
                gp_img *dead = *p;
                *p = dead->next;
                free(dead);
                break;
            }
        pthread_mutex_unlock(&g->lock);
    }
    g->destroy_img(d, x, a);
}

static VKAPI_ATTR void VKAPI_CALL gp_DestroyImageView(VkDevice d, VkImageView x, const VkAllocationCallbacks *a)
{
    vkb_gprof *g = cur();
    if (x) {
        pthread_mutex_lock(&g->lock);
        for (gp_view **p = &g->views[hk((uint64_t)x, VIEW_BUCKETS)]; *p; p = &(*p)->next)
            if ((*p)->v == x) {
                gp_view *dead = *p;
                *p = dead->next;
                free(dead);
                break;
            }
        pthread_mutex_unlock(&g->lock);
    }
    g->destroy_view(d, x, a);
}

/* The dispatch table only: what the client's commands reach, emulation wrappers included (with the
 * divisor emulation on, draws reach the driver table through another table's calls). The bridge's
 * own work (BCn decoder dispatches) shows in the spans, not the counts. */
#define HOOK(field, mine, saved)                                    \
    do {                                                            \
        g->saved = t->dt.field;                                     \
        if (g->saved) t->dt.field = mine;                           \
    } while (0)

#define UNHOOK(field, mine, saved)                                  \
    do {                                                            \
        if (g->saved && t->dt.field == mine) t->dt.field = g->saved; \
    } while (0)

int vkb_gprof_wanted(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_GPU_PROF");
    return v && *v && strcmp(v, "0");
}

/* The profiler's state for a device, or NULL with why (the driver cannot be profiled). */
static vkb_gprof *gp_make(vkb_srv_table *t, char *why, size_t cap, uint32_t *bits_out)
{
    char missing[400] = "";
#define NEED(name)                                                                                   \
    do {                                                                                             \
        if (!t->real.name) snprintf(missing + strlen(missing), sizeof(missing) - strlen(missing), " %s", #name); \
    } while (0)
    NEED(vkCreateQueryPool); NEED(vkGetQueryPoolResults); NEED(vkCmdWriteTimestamp); NEED(vkCmdResetQueryPool);
    NEED(vkBeginCommandBuffer); NEED(vkEndCommandBuffer); NEED(vkCreateImageView); NEED(vkDestroyImageView);
    NEED(vkCmdDraw); NEED(vkCmdDrawIndexed); NEED(vkCmdDrawIndirect); NEED(vkCmdDrawIndexedIndirect);
    NEED(vkCmdDispatch); NEED(vkCmdDispatchIndirect); NEED(vkCmdBindPipeline); NEED(vkCmdExecuteCommands);
#undef NEED
    if (*missing) {
        snprintf(why, cap, "the driver lacks:%s", missing);
        return NULL;
    }
    PFN_vkGetPhysicalDeviceProperties props = (PFN_vkGetPhysicalDeviceProperties)vkb_gipa(t->instance, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties qfp =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)vkb_gipa(t->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    if (!props || !qfp) {
        snprintf(why, cap, "vkGetPhysicalDeviceProperties or QueueFamilyProperties not found");
        return NULL;
    }
    VkPhysicalDeviceProperties p;
    props(t->physical, &p);
    VkQueueFamilyProperties q[16];
    uint32_t nq = 16;
    qfp(t->physical, &nq, q);
    uint32_t bits = 64;
    for (uint32_t i = 0; i < nq; i++)
        if (q[i].timestampValidBits < bits) bits = q[i].timestampValidBits;
    if (!bits) {
        /* A stamp on a family without timestamps is invalid; the profiler does not track families. */
        snprintf(why, cap, "a queue family has no timestamps");
        return NULL;
    }
    vkb_gprof *g = calloc(1, sizeof(*g));
    if (g && !(g->ts = malloc(sizeof(uint64_t) * MAX_Q))) {
        free(g);
        g = NULL;
    }
    if (!g) {
        snprintf(why, cap, "out of memory");
        return NULL;
    }
    g->t = t;
    g->dev = t->device;
    g->period_ns = p.limits.timestampPeriod;
    g->mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    g->since = now_s();
    g->period_s = REPORT_S;
    {
        const char *ps = vkb_srv_env("VKBRIDGE_TEST_GPROF_S"); /* host tests */
        if (ps && atof(ps) > 0) g->period_s = atof(ps);
    }
    pthread_mutex_init(&g->lock, NULL);
    g->create_pool = t->real.vkCreateQueryPool;
    g->destroy_pool = t->real.vkDestroyQueryPool;
    g->results = t->real.vkGetQueryPoolResults;
    g->reset = t->real.vkCmdResetQueryPool;
    g->stamp = t->real.vkCmdWriteTimestamp;
    *bits_out = bits;
    return g;
}

void vkb_gprof_device_init(vkb_srv_table *t)
{
    top_read(t->id);
    if (!vkb_gprof_wanted()) {
        auto_register(t);
        return;
    }
    if (t->id >= 4096) {
        VKB_INFO("device %u: GPU profiler off (device id beyond the 4096 it tracks)", t->id);
        return;
    }
    const char *mode = vkb_srv_env("VKBRIDGE_GPU_PROF");
    by_pipe = !strcmp(mode, "2");
    if (strstr(mode, "counters")) { /* Mali's hardware counters too (server_hwcnt.c), or alone */
        vkb_hwcnt_start();
        if (!strcmp(mode, "counters-only")) {
            VKB_INFO("device %u: GPU profiler off (VKBRIDGE_GPU_PROF=counters-only reads the hardware counters alone)", t->id);
            auto_register(t); /* VKBRIDGE_GPU_PROF_SAMPLE: armed on a timer beside the counters */
            return;
        }
    }
    char why[440];
    uint32_t bits = 0;
    vkb_gprof *g = gp_make(t, why, sizeof(why), &bits);
    if (!g) {
        VKB_INFO("device %u: GPU profiler off (%s)", t->id, why);
        return;
    }
    HOOK(vkBeginCommandBuffer, gp_BeginCommandBuffer, begin);
    HOOK(vkEndCommandBuffer, gp_EndCommandBuffer, end);
    HOOK(vkCmdBeginRendering, gp_CmdBeginRendering, begin_rendering);
    HOOK(vkCmdEndRendering, gp_CmdEndRendering, end_rendering);
    HOOK(vkCmdBeginRenderPass, gp_CmdBeginRenderPass, begin_pass);
    HOOK(vkCmdBeginRenderPass2, gp_CmdBeginRenderPass2, begin_pass2);
    HOOK(vkCmdEndRenderPass, gp_CmdEndRenderPass, end_pass);
    HOOK(vkCmdEndRenderPass2, gp_CmdEndRenderPass2, end_pass2);
    HOOK(vkCmdBindPipeline, gp_CmdBindPipeline, bind);
    HOOK(vkCmdExecuteCommands, gp_CmdExecuteCommands, execute);
    HOOK(vkCmdDraw, gp_CmdDraw, draw);
    HOOK(vkCmdDrawIndexed, gp_CmdDrawIndexed, draw_indexed);
    HOOK(vkCmdDrawIndirect, gp_CmdDrawIndirect, draw_indirect);
    HOOK(vkCmdDrawIndexedIndirect, gp_CmdDrawIndexedIndirect, draw_indexed_indirect);
    HOOK(vkCmdDispatch, gp_CmdDispatch, dispatch);
    HOOK(vkCmdDispatchIndirect, gp_CmdDispatchIndirect, dispatch_indirect);
    HOOK(vkCmdDispatchBase, gp_CmdDispatchBase, dispatch_base);
    HOOK(vkCmdDrawIndirectCount, gp_CmdDrawIndirectCount, draw_indirect_count);
    HOOK(vkCmdDrawIndexedIndirectCount, gp_CmdDrawIndexedIndirectCount, draw_indexed_indirect_count);
    HOOK(vkCmdDrawMultiEXT, gp_CmdDrawMultiEXT, draw_multi);
    HOOK(vkCmdDrawMultiIndexedEXT, gp_CmdDrawMultiIndexedEXT, draw_multi_indexed);
    HOOK(vkCmdDrawIndirectByteCountEXT, gp_CmdDrawIndirectByteCountEXT, draw_bytecount);
    HOOK(vkAllocateCommandBuffers, gp_AllocateCommandBuffers, alloc_cbs);
    HOOK(vkFreeCommandBuffers, gp_FreeCommandBuffers, free_cbs);
    HOOK(vkDestroyCommandPool, gp_DestroyCommandPool, destroy_cmdpool);
    HOOK(vkCreateImageView, gp_CreateImageView, create_view);
    g->create_mod = t->real.vkCreateShaderModule;
    if (g->create_mod) {
        if (t->dt.vkCreateShaderModule == g->create_mod) t->dt.vkCreateShaderModule = gp_CreateShaderModule;
        else if (t->dt.vkCreateShaderModule) {
            g->create_mod_dt = t->dt.vkCreateShaderModule;
            t->dt.vkCreateShaderModule = gp_CreateShaderModuleDt;
        }
        t->real.vkCreateShaderModule = gp_CreateShaderModule;
    }
    g->gfx = t->real.vkCreateGraphicsPipelines;
    if (g->gfx) {
        if (t->dt.vkCreateGraphicsPipelines == g->gfx) t->dt.vkCreateGraphicsPipelines = gp_CreateGraphicsPipelines;
        else if (t->dt.vkCreateGraphicsPipelines) {
            g->gfx_dt = t->dt.vkCreateGraphicsPipelines;
            t->dt.vkCreateGraphicsPipelines = gp_CreateGraphicsPipelinesDt;
        }
        t->real.vkCreateGraphicsPipelines = gp_CreateGraphicsPipelines;
    }
    g->comp = t->real.vkCreateComputePipelines;
    if (g->comp) {
        if (t->dt.vkCreateComputePipelines == g->comp) t->dt.vkCreateComputePipelines = gp_CreateComputePipelines;
        else if (t->dt.vkCreateComputePipelines) {
            g->comp_dt = t->dt.vkCreateComputePipelines;
            t->dt.vkCreateComputePipelines = gp_CreateComputePipelinesDt;
        }
        t->real.vkCreateComputePipelines = gp_CreateComputePipelines;
    }
    if (by_pipe) { /* the costliest pipelines' SPIR-V, saved by hash */
        vkb_cache_subdir("dump-spirv");
    }
    HOOK(vkDestroyImageView, gp_DestroyImageView, destroy_view);
    HOOK(vkCreateImage, gp_CreateImage, create_img);
    HOOK(vkDestroyImage, gp_DestroyImage, destroy_img);
    { /* NULL unless server_instance.c enabled VK_EXT_image_compression_control for the profiler */
        PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)vkb_gipa(t->instance, "vkGetDeviceProcAddr");
        if (gdpa) g->layout2 = (PFN_vkGetImageSubresourceLayout2KHR)gdpa(t->device, "vkGetImageSubresourceLayout2EXT");
    }
    HOOK(vkCmdCopyBufferToImage, gp_vkCmdCopyBufferToImage, o.vkCmdCopyBufferToImage);
    HOOK(vkCmdCopyBufferToImage2, gp_vkCmdCopyBufferToImage2, o.vkCmdCopyBufferToImage2);
    HOOK(vkCmdCopyImage, gp_vkCmdCopyImage, o.vkCmdCopyImage);
    HOOK(vkCmdCopyImage2, gp_vkCmdCopyImage2, o.vkCmdCopyImage2);
    HOOK(vkCmdBlitImage, gp_vkCmdBlitImage, o.vkCmdBlitImage);
    HOOK(vkCmdBlitImage2, gp_vkCmdBlitImage2, o.vkCmdBlitImage2);
    HOOK(vkCmdResolveImage, gp_vkCmdResolveImage, o.vkCmdResolveImage);
    HOOK(vkCmdResolveImage2, gp_vkCmdResolveImage2, o.vkCmdResolveImage2);
    HOOK(vkCmdCopyImageToBuffer, gp_vkCmdCopyImageToBuffer, o.vkCmdCopyImageToBuffer);
    HOOK(vkCmdCopyImageToBuffer2, gp_vkCmdCopyImageToBuffer2, o.vkCmdCopyImageToBuffer2);
    HOOK(vkCmdCopyBuffer, gp_vkCmdCopyBuffer, o.vkCmdCopyBuffer);
    HOOK(vkCmdCopyBuffer2, gp_vkCmdCopyBuffer2, o.vkCmdCopyBuffer2);
    HOOK(vkCmdFillBuffer, gp_vkCmdFillBuffer, o.vkCmdFillBuffer);
    HOOK(vkCmdUpdateBuffer, gp_vkCmdUpdateBuffer, o.vkCmdUpdateBuffer);
    HOOK(vkCmdClearColorImage, gp_vkCmdClearColorImage, o.vkCmdClearColorImage);
    HOOK(vkCmdClearDepthStencilImage, gp_vkCmdClearDepthStencilImage, o.vkCmdClearDepthStencilImage);
    HOOK(vkCmdPipelineBarrier, gp_vkCmdPipelineBarrier, o.vkCmdPipelineBarrier);
    HOOK(vkCmdPipelineBarrier2, gp_vkCmdPipelineBarrier2, o.vkCmdPipelineBarrier2);
    profs[t->id] = g;
    __atomic_store_n(&last, g, __ATOMIC_RELEASE);
    if (pthread_create(&g->thread, NULL, gp_thread, g) == 0) g->thread_on = 1;
    VKB_INFO("device %u: GPU profiler on (timestamp period %.2f ns, %u bits; summary every %.0f s%s%s)", t->id, g->period_ns, bits, g->period_s,
             g->thread_on ? "" : "; NO timer thread: read only when a command buffer is begun again or freed",
             g->alloc_cbs && g->free_cbs ? "" : "; command buffer levels unknown");
}

void vkb_gprof_device_destroy(vkb_srv_table *t)
{
    if (t->id >= 4096 || !profs[t->id]) return;
    vkb_gprof *g = profs[t->id];
    UNHOOK(vkBeginCommandBuffer, gp_BeginCommandBuffer, begin);
    UNHOOK(vkEndCommandBuffer, gp_EndCommandBuffer, end);
    UNHOOK(vkCmdBeginRendering, gp_CmdBeginRendering, begin_rendering);
    UNHOOK(vkCmdEndRendering, gp_CmdEndRendering, end_rendering);
    UNHOOK(vkCmdBeginRenderPass, gp_CmdBeginRenderPass, begin_pass);
    UNHOOK(vkCmdBeginRenderPass2, gp_CmdBeginRenderPass2, begin_pass2);
    UNHOOK(vkCmdEndRenderPass, gp_CmdEndRenderPass, end_pass);
    UNHOOK(vkCmdEndRenderPass2, gp_CmdEndRenderPass2, end_pass2);
    UNHOOK(vkCmdBindPipeline, gp_CmdBindPipeline, bind);
    UNHOOK(vkCmdExecuteCommands, gp_CmdExecuteCommands, execute);
    UNHOOK(vkCmdDraw, gp_CmdDraw, draw);
    UNHOOK(vkCmdDrawIndexed, gp_CmdDrawIndexed, draw_indexed);
    UNHOOK(vkCmdDrawIndirect, gp_CmdDrawIndirect, draw_indirect);
    UNHOOK(vkCmdDrawIndexedIndirect, gp_CmdDrawIndexedIndirect, draw_indexed_indirect);
    UNHOOK(vkCmdDispatch, gp_CmdDispatch, dispatch);
    UNHOOK(vkCmdDispatchIndirect, gp_CmdDispatchIndirect, dispatch_indirect);
    UNHOOK(vkCmdDispatchBase, gp_CmdDispatchBase, dispatch_base);
    UNHOOK(vkCmdDrawIndirectCount, gp_CmdDrawIndirectCount, draw_indirect_count);
    UNHOOK(vkCmdDrawIndexedIndirectCount, gp_CmdDrawIndexedIndirectCount, draw_indexed_indirect_count);
    UNHOOK(vkCmdDrawMultiEXT, gp_CmdDrawMultiEXT, draw_multi);
    UNHOOK(vkCmdDrawMultiIndexedEXT, gp_CmdDrawMultiIndexedEXT, draw_multi_indexed);
    UNHOOK(vkCmdDrawIndirectByteCountEXT, gp_CmdDrawIndirectByteCountEXT, draw_bytecount);
    UNHOOK(vkAllocateCommandBuffers, gp_AllocateCommandBuffers, alloc_cbs);
    UNHOOK(vkFreeCommandBuffers, gp_FreeCommandBuffers, free_cbs);
    UNHOOK(vkDestroyCommandPool, gp_DestroyCommandPool, destroy_cmdpool);
    UNHOOK(vkCreateImageView, gp_CreateImageView, create_view);
    if (g->create_mod) {
        if (t->dt.vkCreateShaderModule == gp_CreateShaderModule) t->dt.vkCreateShaderModule = g->create_mod;
        if (t->dt.vkCreateShaderModule == gp_CreateShaderModuleDt) t->dt.vkCreateShaderModule = g->create_mod_dt;
        if (t->real.vkCreateShaderModule == gp_CreateShaderModule) t->real.vkCreateShaderModule = g->create_mod;
    }
    if (g->gfx) {
        if (t->dt.vkCreateGraphicsPipelines == gp_CreateGraphicsPipelines) t->dt.vkCreateGraphicsPipelines = g->gfx;
        if (t->dt.vkCreateGraphicsPipelines == gp_CreateGraphicsPipelinesDt) t->dt.vkCreateGraphicsPipelines = g->gfx_dt;
        if (t->real.vkCreateGraphicsPipelines == gp_CreateGraphicsPipelines) t->real.vkCreateGraphicsPipelines = g->gfx;
    }
    if (g->comp) {
        if (t->dt.vkCreateComputePipelines == gp_CreateComputePipelines) t->dt.vkCreateComputePipelines = g->comp;
        if (t->dt.vkCreateComputePipelines == gp_CreateComputePipelinesDt) t->dt.vkCreateComputePipelines = g->comp_dt;
        if (t->real.vkCreateComputePipelines == gp_CreateComputePipelines) t->real.vkCreateComputePipelines = g->comp;
    }
    UNHOOK(vkDestroyImageView, gp_DestroyImageView, destroy_view);
    UNHOOK(vkCreateImage, gp_CreateImage, create_img);
    UNHOOK(vkDestroyImage, gp_DestroyImage, destroy_img);
    UNHOOK(vkCmdCopyBufferToImage, gp_vkCmdCopyBufferToImage, o.vkCmdCopyBufferToImage);
    UNHOOK(vkCmdCopyBufferToImage2, gp_vkCmdCopyBufferToImage2, o.vkCmdCopyBufferToImage2);
    UNHOOK(vkCmdCopyImage, gp_vkCmdCopyImage, o.vkCmdCopyImage);
    UNHOOK(vkCmdCopyImage2, gp_vkCmdCopyImage2, o.vkCmdCopyImage2);
    UNHOOK(vkCmdBlitImage, gp_vkCmdBlitImage, o.vkCmdBlitImage);
    UNHOOK(vkCmdBlitImage2, gp_vkCmdBlitImage2, o.vkCmdBlitImage2);
    UNHOOK(vkCmdResolveImage, gp_vkCmdResolveImage, o.vkCmdResolveImage);
    UNHOOK(vkCmdResolveImage2, gp_vkCmdResolveImage2, o.vkCmdResolveImage2);
    UNHOOK(vkCmdCopyImageToBuffer, gp_vkCmdCopyImageToBuffer, o.vkCmdCopyImageToBuffer);
    UNHOOK(vkCmdCopyImageToBuffer2, gp_vkCmdCopyImageToBuffer2, o.vkCmdCopyImageToBuffer2);
    UNHOOK(vkCmdCopyBuffer, gp_vkCmdCopyBuffer, o.vkCmdCopyBuffer);
    UNHOOK(vkCmdCopyBuffer2, gp_vkCmdCopyBuffer2, o.vkCmdCopyBuffer2);
    UNHOOK(vkCmdFillBuffer, gp_vkCmdFillBuffer, o.vkCmdFillBuffer);
    UNHOOK(vkCmdUpdateBuffer, gp_vkCmdUpdateBuffer, o.vkCmdUpdateBuffer);
    UNHOOK(vkCmdClearColorImage, gp_vkCmdClearColorImage, o.vkCmdClearColorImage);
    UNHOOK(vkCmdClearDepthStencilImage, gp_vkCmdClearDepthStencilImage, o.vkCmdClearDepthStencilImage);
    UNHOOK(vkCmdPipelineBarrier, gp_vkCmdPipelineBarrier, o.vkCmdPipelineBarrier);
    UNHOOK(vkCmdPipelineBarrier2, gp_vkCmdPipelineBarrier2, o.vkCmdPipelineBarrier2);
    profs[t->id] = NULL;
    if (g->thread_on) { /* before the entries go */
        __atomic_store_n(&g->stop, 1, __ATOMIC_RELEASE);
        pthread_join(g->thread, NULL);
        g->thread_on = 0;
    }
    if (__atomic_load_n(&last, __ATOMIC_ACQUIRE) == g) {
        vkb_gprof *other = NULL;
        for (int i = 0; i < 4096 && !other; i++) other = profs[i];
        __atomic_store_n(&last, other, __ATOMIC_RELEASE);
    }
    for (int b = 0; b < CB_BUCKETS; b++)
        for (gp_cb *e = g->cbs[b], *n; e; e = n) {
            n = e->next;
            for (int k = 0; k < MAX_POOLS; k++)
                if (g->destroy_pool && e->pool[k]) g->destroy_pool(g->dev, e->pool[k], NULL);
            free(e->seg);
            free(e);
        }
    for (int b = 0; b < VIEW_BUCKETS; b++) {
        for (gp_view *e = g->views[b], *n; e; e = n) {
            n = e->next;
            free(e);
        }
        for (gp_img *e = g->imgs[b], *n; e; e = n) {
            n = e->next;
            free(e);
        }
        for (gp_pipe *e = g->pipes[b], *n; e; e = n) {
            n = e->next;
            free(e);
        }
        for (gp_mod *e = g->mods[b], *n; e; e = n) {
            n = e->next;
            free(e);
        }
    }
    /* Another thread may still be inside a hook holding g (the hang detector leaks for the same
     * reason); the state is small next to the device. */
}

/* ------------------------------------------------------------------ auto: the self-arming profile */

/* What each auto arm writes into the dispatch table and takes out again: what its summary needs (command buffers and their
 * levels and frees, render passes, draws, dispatches; a dispatch also opens a span of its own between passes) */
#define AUTO_HOOKS(X)                                                                   \
    X(vkBeginCommandBuffer, gp_BeginCommandBuffer, begin)                               \
    X(vkEndCommandBuffer, gp_EndCommandBuffer, end)                                     \
    X(vkAllocateCommandBuffers, gp_AllocateCommandBuffers, alloc_cbs)                   \
    X(vkFreeCommandBuffers, gp_FreeCommandBuffers, free_cbs)                            \
    X(vkDestroyCommandPool, gp_DestroyCommandPool, destroy_cmdpool)                     \
    X(vkCmdBeginRendering, gp_CmdBeginRendering, begin_rendering)                       \
    X(vkCmdEndRendering, gp_CmdEndRendering, end_rendering)                             \
    X(vkCmdBeginRenderPass, gp_CmdBeginRenderPass, begin_pass)                          \
    X(vkCmdBeginRenderPass2, gp_CmdBeginRenderPass2, begin_pass2)                       \
    X(vkCmdEndRenderPass, gp_CmdEndRenderPass, end_pass)                                \
    X(vkCmdEndRenderPass2, gp_CmdEndRenderPass2, end_pass2)                             \
    X(vkCmdExecuteCommands, gp_CmdExecuteCommands, execute)                             \
    X(vkCmdDraw, gp_CmdDraw, draw)                                                      \
    X(vkCmdDrawIndexed, gp_CmdDrawIndexed, draw_indexed)                                \
    X(vkCmdDrawIndirect, gp_CmdDrawIndirect, draw_indirect)                             \
    X(vkCmdDrawIndexedIndirect, gp_CmdDrawIndexedIndirect, draw_indexed_indirect)       \
    X(vkCmdDrawIndirectCount, gp_CmdDrawIndirectCount, draw_indirect_count)             \
    X(vkCmdDrawIndexedIndirectCount, gp_CmdDrawIndexedIndirectCount, draw_indexed_indirect_count) \
    X(vkCmdDrawMultiEXT, gp_CmdDrawMultiEXT, draw_multi)                                \
    X(vkCmdDrawMultiIndexedEXT, gp_CmdDrawMultiIndexedEXT, draw_multi_indexed)          \
    X(vkCmdDrawIndirectByteCountEXT, gp_CmdDrawIndirectByteCountEXT, draw_bytecount)    \
    X(vkCmdDispatch, gp_CmdDispatch, dispatch)                                          \
    X(vkCmdDispatchIndirect, gp_CmdDispatchIndirect, dispatch_indirect)                 \
    X(vkCmdDispatchBase, gp_CmdDispatchBase, dispatch_base)

static pthread_mutex_t amu = PTHREAD_MUTEX_INITIALIZER; /* the device and process lists below; taken before a g->lock */
static struct {
    vkb_srv_table *t;
    int pid;
} adev[AUTO_DEVS];
static struct {
    int pid, streak, arms;
    double last_end;
} apid[AUTO_PIDS];
static int auto_state = -1; /* -1 not read, 0 off, 1 on */
static double auto_s = AUTO_S, auto_cool_s = AUTO_COOL_S, auto_fps = AUTO_FPS;
static double sample_every; /* VKBRIDGE_GPU_PROF_SAMPLE: > 0 = armed on a timer (every sample_every s for auto_s s) */

static int auto_on(void)
{
    if (auto_state >= 0) return auto_state;
    const char *v = vkb_srv_env("VKBRIDGE_GPU_PROF_AUTO");
    auto_state = !(v && !strcmp(v, "0")) && !vkb_gprof_wanted();
    const char *sm = vkb_srv_env("VKBRIDGE_GPU_PROF_SAMPLE"), *gm = vkb_srv_env("VKBRIDGE_GPU_PROF");
    if (sm && *sm && strcmp(sm, "0")) {
        double every = atof(sm), armed = 2.0;
        const char *colon = strchr(sm, ':');
        if (colon && atof(colon + 1) > 0) armed = atof(colon + 1);
        int full = gm && *gm && strcmp(gm, "0") && strcmp(gm, "counters-only"); /* the whole-run profiler wins */
        if (every > 0 && armed > 0 && armed < every && !full) {
            sample_every = every, auto_s = armed, auto_state = 1;
            VKB_INFO("gpu prof sample: every %.0f s for %.1f s (VKBRIDGE_GPU_PROF_SAMPLE): only the armed seconds carry timestamps "
                     "(their fps is lower), each arm logs its pass costs", every, armed);
        } else {
            VKB_INFO("gpu prof sample: '%s' not used (%s)", sm, full ? "VKBRIDGE_GPU_PROF profiles the whole run" : "<every s>[:<armed s>], armed < every");
        }
    }
    const char *tp = vkb_srv_env("VKBRIDGE_TEST_GPROF_AUTO_POOLS"); /* host tests */
    if (tp && atoi(tp) > 0) {
        arm_pools_max = (uint32_t)atoi(tp);
        VKB_INFO("gpu prof auto: stamp pools: at most %u new an arm, %u a device (VKBRIDGE_TEST_GPROF_AUTO_POOLS)", arm_pools_max,
                 4 * arm_pools_max);
    }
    const char *a = vkb_srv_env("VKBRIDGE_TEST_GPROF_AUTO_S"), *c = vkb_srv_env("VKBRIDGE_TEST_GPROF_AUTO_COOL_S"); /* host tests */
    if (a && atof(a) > 0) auto_s = atof(a);
    if (c && atof(c) >= 0) auto_cool_s = atof(c);
    /* VKBRIDGE_TEST_GPROF_AUTO_FPS (test knob, device checks): the arm threshold instead of AUTO_FPS, so a run of a game
     * above 12 fps can show the arm, the summary and the disarm */
    const char *f = vkb_srv_env("VKBRIDGE_TEST_GPROF_AUTO_FPS");
    if (f && atof(f) > 0) {
        auto_fps = atof(f);
        VKB_INFO("gpu prof auto: arm threshold %g fps (VKBRIDGE_TEST_GPROF_AUTO_FPS)", auto_fps);
    }
    if (v && !strcmp(v, "0")) VKB_INFO("gpu prof auto: off (VKBRIDGE_GPU_PROF_AUTO=0)");
    return auto_state;
}

/* At device creation (the profiler not asked for): only noted, nothing of the device changes. */
static void auto_register(vkb_srv_table *t)
{
    pthread_mutex_lock(&amu);
    int on = auto_on();
    if (on && t->id < 4096 && t->proc)
        for (int i = 0; i < AUTO_DEVS; i++)
            if (!adev[i].t) {
                adev[i].t = t;
                adev[i].pid = t->proc->pid;
                break;
            }
    pthread_mutex_unlock(&amu);
}

/* The dispatch table's fingerprint (VKBRIDGE_TEST_GPROF_DTSUM): each pointer as its object's file name and offset, the same
 * across runs whatever the address layout, so two runs' tables compare. */
static uint64_t dt_sum(const vkb_dispatch *d)
{
    uint64_t h = 1469598103934665603ull;
    const unsigned char *b = (const unsigned char *)d;
    for (size_t o = 0; o + sizeof(void *) <= sizeof(*d); o += sizeof(void *)) {
        void *p;
        memcpy(&p, b + o, sizeof(p));
        uint64_t v = 0;
        Dl_info di;
        if (p && dladdr(p, &di) && di.dli_fname) {
            const char *n = strrchr(di.dli_fname, '/');
            n = n ? n + 1 : di.dli_fname;
            for (; *n; n++) h = (h ^ (unsigned char)*n) * 1099511628211ull;
            v = (uint64_t)((uintptr_t)p - (uintptr_t)di.dli_fbase);
        } else
            v = (uint64_t)(uintptr_t)p;
        for (int k = 0; k < 8; k++) h = (h ^ ((v >> (8 * k)) & 0xff)) * 1099511628211ull;
    }
    return h;
}

/* Called with amu held. The hooks into t's table: every next pointer saved first, then the wrappers published. */
static uint32_t auto_hook(vkb_gprof *g, vkb_srv_table *t)
{
    uint32_t n = 0;
#define SAVE(f, mine, saved) \
    if (t->dt.f && t->dt.f != mine) g->saved = t->dt.f;
#define PUB(f, mine, saved)                                         \
    if (t->dt.f == mine) n++;                                       \
    else if (t->dt.f && g->saved) {                                 \
        __atomic_store_n(&t->dt.f, mine, __ATOMIC_RELEASE);         \
        n++;                                                        \
    }
    AUTO_HOOKS(SAVE)
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    AUTO_HOOKS(PUB)
#undef SAVE
#undef PUB
    return n;
}

/* The hooks out again where the table still holds them (a layer that wrapped one later keeps it: counted as left in). */
static uint32_t auto_unhook(vkb_gprof *g, vkb_srv_table *t)
{
    uint32_t n = 0;
#define UNPUB(f, mine, saved)                                       \
    if (t->dt.f == mine) {                                          \
        __atomic_store_n(&t->dt.f, g->saved, __ATOMIC_RELEASE);     \
        n++;                                                        \
    }
    AUTO_HOOKS(UNPUB)
#undef UNPUB
    return n;
}

/* Called with g->lock held: the hooks out, every entry off (a hook call still under way does nothing), then the timer thread
 * reads what is pending for up to AUTO_DRAIN_S and logs the summary. The pools stay (see the header). */
static void auto_disarm(vkb_gprof *g, double now, const char *why)
{
    if (!g->armed) return;
    uint32_t out = auto_unhook(g, g->t);
    g->armed = 0;
    g->armed_len = now - g->armed_at;
    for (int b = 0; b < CB_BUCKETS; b++)
        for (gp_cb *e = g->cbs[b]; e; e = e->next) {
            e->on = 0;
            if (!e->pending) e->cut = 0;
            e->lvl_known = 0;          /* a handle freed while disarmed may come back with another level */
            e->cmdpool = VK_NULL_HANDLE; /* or in another pool: never removed by a later pool's destroy */
        }
    g->drain = 1;
    g->drain_until = now + AUTO_DRAIN_S;
    VKB_INFO("gpu prof auto #%d: disarmed device %u after %.1f s (%s), dispatch table %s (%u hooks out of %u), %u query pools kept to device end",
             g->arm_no, g->t->id, g->armed_len, why, out == g->hooks_in ? "restored" : "NOT fully restored", out, g->hooks_in, g->auto_pools);
}

/* Called with g->lock held, after the drain: the one summary of this arm. */
static void auto_summary(vkb_gprof *g, double now)
{
    (void)now;
    while (g->pending) { /* never came back in time */
        gp_cb *e = g->pending;
        unpend(g, e);
        g->cbs_dropped++;
    }
    qsort(g->keys, g->nkeys, sizeof(g->keys[0]), by_ns);
    uint32_t scene = 0, npass = 0;
    for (uint32_t i = 0; i < g->nkeys; i++) {
        const gp_seg *k = &g->keys[i].k;
        if (k->kind != SEG_PASS) continue;
        uint64_t h = ((uint64_t)k->w << 40) ^ ((uint64_t)k->h << 20) ^ ((uint64_t)k->ncolor << 12) ^ ((uint64_t)(k->dfmt != 0) << 11) ^ k->load;
        h *= 0x9e3779b97f4a7c15ull;
        scene ^= (uint32_t)(h >> 32); /* the set of shapes, whatever their order */
        npass++;
    }
    int same = -1;
    for (int i = 0; i < g->nscene && sample_every <= 0; i++) /* sampled: every arm in full (the point is comparing views) */
        if (g->scene[i] == scene) same = i;
    if (g->nscene < AUTO_ARMS) g->scene[g->nscene++] = scene;
    double span = g->armed_len > 0 ? g->armed_len : 1;
    const uint32_t primaries = g->cbs_begun, timed = primaries > g->cbs_nopool ? primaries - g->cbs_nopool : 0;
    VKB_INFO("gpu prof auto #%d: summary device %u pid %d comm %s: %.1f s armed, %.1f ms GPU/s in %u command buffers (%u unread%s), %u pass shapes, "
             "scene %08x%s; timed %u of %u primary command buffers begun (%u without a stamp pool: the bound, %u new pools this arm, "
             "%u alive); formats and AFBC not tracked (made before the arm)",
             g->arm_no, g->t->id, g->pid, g->comm, span, g->total_ns / 1e6 / span, g->cbs_read, g->cbs_dropped,
             g->cbs_cut ? ", some cut short" : "", npass, scene, same >= 0 ? " (the same scene as an earlier arm: shapes not repeated)" : "",
             timed, primaries, g->cbs_nopool, g->arm_pools, g->auto_pools);
    uint32_t top = top_n ? top_n : AUTO_TOP;
    for (uint32_t i = 0; same < 0 && i < g->nkeys && i < top; i++) {
        const gp_key *k = &g->keys[i];
        double share = 100.0 * k->ns / (g->total_ns ? g->total_ns : 1);
        if (k->k.kind == SEG_BETWEEN)
            VKB_INFO("  %6.1f ms/s %5.1f%% between passes, %s x%u: %.0f us each, %u dispatches", k->ns / 1e6 / span, share,
                     k->k.sub == OP_DISPATCH ? "dispatches" : "other work", k->count, k->ns / 1e3 / k->count, k->dispatches);
        else
            VKB_INFO("  %6.1f ms/s %5.1f%% pass %ux%u c%u%s load 0x%x x%u: %.0f us each (worst %.0f), %u draws, %llu prims, %u indirect-count calls",
                     k->ns / 1e6 / span, share, k->k.w, k->k.h, k->k.ncolor, k->k.dfmt ? "+depth" : "", k->k.load, k->count,
                     k->ns / 1e3 / k->count, k->worst_ns / 1e3, k->draws, (unsigned long long)k->prims, k->icalls);
    }
    if (same < 0) tail_rollup(g, g->nkeys < top ? g->nkeys : top, span);
    g->drain = 0;
}

/* Called with amu held: one device of the process armed (its state made at its first arm). */
static void auto_arm(vkb_srv_table *t, int arm_no, const char *why)
{
    vkb_gprof *g = profs[t->id];
    if (!g) {
        char off[440];
        uint32_t bits = 0;
        g = gp_make(t, off, sizeof(off), &bits);
        if (!g) {
            VKB_INFO("gpu prof auto #%d: device %u not armed (%s)", arm_no, t->id, off);
            return;
        }
        g->auto_mode = 1;
        profs[t->id] = g;
        __atomic_store_n(&last, g, __ATOMIC_RELEASE);
    }
    if (g->thread_on) { /* the last arm's thread: ended after its summary */
        if (g->armed || g->drain) return;
        pthread_join(g->thread, NULL);
        g->thread_on = 0;
    }
    pthread_mutex_lock(&g->lock);
    g->nkeys = 0;
    g->total_ns = 0;
    g->cbs_read = g->cbs_dropped = g->cbs_cut = g->most_stamps = 0;
    g->cbs_begun = g->cbs_ended = g->cbs_freed = g->cbs_secondary = 0;
    g->cbs_nopool = g->arm_pools = 0;
    g->arm_no = arm_no;
    g->pid = t->proc ? t->proc->pid : 0;
    snprintf(g->comm, sizeof(g->comm), "%s", t->proc ? t->proc->comm : "?");
    g->armed_at = g->since = now_s();
    g->arm_s = auto_s;
    g->stop = 0;
    g->armed = 1;
    g->hooks_in = auto_hook(g, t);
    pthread_mutex_unlock(&g->lock);
    const char *ds = getenv("VKBRIDGE_TEST_GPROF_DTSUM"); /* host tests: the table differs while armed */
    if (ds && !strcmp(ds, "1")) VKB_INFO("gprof dt sum armed 0x%016llx device %u", (unsigned long long)dt_sum(&t->dt), t->id);
    if (pthread_create(&g->thread, NULL, gp_thread, g) == 0) g->thread_on = 1;
    VKB_INFO("gpu prof auto #%d: armed device %u pid %d comm %s for %.0f s (%s; %u hooks)%s", arm_no, t->id, g->pid, g->comm, g->arm_s, why,
             g->hooks_in, g->thread_on ? "" : "; NO timer thread");
    if (!g->thread_on) {
        pthread_mutex_lock(&g->lock);
        auto_disarm(g, now_s(), "no timer thread");
        g->drain = 0;
        pthread_mutex_unlock(&g->lock);
    }
}

/* Overlays and compositors present beside the game and read the system-wide gpu_busy and a slow fps, but do almost no GPU
 * work of their own (v3.1 on the G925 tablet, 11-25: mangoapp, the fps HUD, was armed with the game: 0.7 ms GPU/s). Not armed. */
static int auto_overlay_comm(const char *comm)
{
    static const char *const exact[] = {"mangoapp", "mangohud", "steam", "steamwebhelper", "Xwayland", "plasmashell", "wineserver",
                                        "FEXServer"};
    static const char *const prefix[] = {"gamescope", "kwin", "mangoapp"};
    if (!comm) return 0;
    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++)
        if (!strcmp(comm, exact[i])) return 1;
    for (size_t i = 0; i < sizeof(prefix) / sizeof(prefix[0]); i++)
        if (!strncmp(comm, prefix[i], strlen(prefix[i]))) return 1;
    return 0;
}

/* server_perf.c: a finished window of a presenting process (verdict NULL: no frames in it). */
void vkb_gprof_auto_window(int pid, const char *comm, const char *verdict, int busy, double fps)
{
    if (auto_state == 0) return;
    if (auto_overlay_comm(comm)) return;
    pthread_mutex_lock(&amu);
    if (!auto_on()) {
        pthread_mutex_unlock(&amu);
        return;
    }
    int k = -1, fr = -1;
    for (int i = 0; i < AUTO_PIDS; i++) {
        if (apid[i].pid == pid) k = i;
        if (fr < 0 && !apid[i].pid) fr = i;
    }
    if (k < 0) { /* a new process: a free slot, else the one armed longest ago */
        if (fr < 0) {
            fr = 0;
            for (int i = 1; i < AUTO_PIDS; i++)
                if (apid[i].last_end < apid[fr].last_end) fr = i;
        }
        k = fr;
        memset(&apid[k], 0, sizeof(apid[k]));
        apid[k].pid = pid;
        apid[k].last_end = -1e9;
    }
    int gpu = verdict && !strcmp(verdict, "GPU") && busy >= AUTO_BUSY, gpulat = verdict && !strcmp(verdict, "GPU-or-latency");
    int slow = verdict && fps > 0 && fps < auto_fps && (gpu || gpulat);
    apid[k].streak = slow ? apid[k].streak + 1 : 0;
    double now = now_s();
    if (sample_every > 0 && apid[k].last_end < -1e8) apid[k].last_end = now; /* sampled: the first arm one period in */
    int due = sample_every > 0 ? now - apid[k].last_end >= sample_every - auto_s
                               : apid[k].streak >= AUTO_STREAK && apid[k].arms < AUTO_ARMS && now - apid[k].last_end >= auto_cool_s;
    if (due) {
        int busy_dev = 0, ndev = 0;
        for (int i = 0; i < AUTO_DEVS; i++)
            if (adev[i].t && adev[i].pid == pid) {
                ndev++;
                vkb_gprof *g = adev[i].t->id < 4096 ? profs[adev[i].t->id] : NULL;
                if (g && (g->armed || g->drain)) busy_dev = 1;
            }
        if (ndev && !busy_dev) {
            char why[160], gb[12];
            if (busy >= 0) snprintf(gb, sizeof(gb), "%d", busy);
            else snprintf(gb, sizeof(gb), "?");
            if (sample_every > 0)
                snprintf(why, sizeof(why), "sampled every %.0f s; verdict=%s gpu_busy=%s fps=%.1f", sample_every, verdict ? verdict : "?", gb, fps);
            else
                snprintf(why, sizeof(why), "verdict=%s gpu_busy=%s fps=%.1f for %d windows in a row", verdict, gb, fps, apid[k].streak);
            int no = ++apid[k].arms;
            for (int i = 0; i < AUTO_DEVS; i++)
                if (adev[i].t && adev[i].pid == pid) auto_arm(adev[i].t, no, why);
            apid[k].last_end = now + auto_s;
            apid[k].streak = 0;
            if (no == AUTO_ARMS && sample_every <= 0) VKB_INFO("gpu prof auto: pid %d comm %s has used its %d arms", pid, comm ? comm : "?", AUTO_ARMS);
        }
    }
    pthread_mutex_unlock(&amu);
}

/* First in a device's destroy (both paths): an armed profile disarmed while the other layers' tables still match theirs,
 * the device off the list; VKBRIDGE_TEST_GPROF_DTSUM: the table's fingerprint. */
void vkb_gprof_auto_device_end(vkb_srv_table *t)
{
    pthread_mutex_lock(&amu);
    for (int i = 0; i < AUTO_DEVS; i++)
        if (adev[i].t == t) adev[i].t = NULL;
    vkb_gprof *g = t->id < 4096 ? profs[t->id] : NULL;
    if (g && g->auto_mode) {
        if (g->thread_on) {
            __atomic_store_n(&g->stop, 1, __ATOMIC_RELEASE);
            pthread_join(g->thread, NULL);
            g->thread_on = 0;
        }
        pthread_mutex_lock(&g->lock);
        if (g->armed) auto_disarm(g, now_s(), "device end");
        if (g->drain) auto_summary(g, now_s());
        pthread_mutex_unlock(&g->lock);
    }
    pthread_mutex_unlock(&amu);
    const char *ds = getenv("VKBRIDGE_TEST_GPROF_DTSUM");
    if (ds && !strcmp(ds, "1")) VKB_INFO("gprof dt sum 0x%016llx device %u", (unsigned long long)dt_sum(&t->dt), t->id);
}
