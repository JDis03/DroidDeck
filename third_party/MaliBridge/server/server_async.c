/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Asynchronous graphics pipeline compiles (VKBRIDGE_ASYNC_COMPILE=1; off by default).
 *
 * Mali has no VK_EXT_graphics_pipeline_library, so DXVK 2.x and 3.x compile each new pipeline in
 * full on their submission thread at the first draw that needs it (DXVK 1.10-async and the
 * "gplasync" builds skip such draws instead), and Mali's compiler takes tens to hundreds of
 * milliseconds a pipeline: a frame-time spike each time (Dark Souls Remastered on the Tab S10+,
 * "very unstable framerate"; UE4 hitching). With this layer a vkCreateGraphicsPipelines that has
 * not finished within VKBRIDGE_ASYNC_COMPILE_WAIT_MS (2) returns a stand-in handle; a worker
 * thread (VKBRIDGE_ASYNC_COMPILE_THREADS, 2) goes on compiling it through every layer beneath
 * (pipeline cache, emulations, errata, the compile watchdog), and the draws recorded while the
 * stand-in is bound are dropped from the command buffer until the real pipeline is there. A
 * pipeline in the cache finishes inside the wait and its real handle goes back as before.
 * The idea is DXVK-async's (zlib-licensed, by Sporif and others); this is written for the bridge.
 *
 * Only pipelines whose skipped draws leave nothing behind but a frame without them are made in
 * the background; every other one compiles synchronously as before:
 *   - the pipeline writes no colour (no colour attachment, no fragment stage, every write mask
 *     zero, rasterizer discard): depth-only and stencil passes - shadow maps, depth pre-passes,
 *     occlusion - would be wrong for longer than a frame;
 *   - a stage stores to a storage buffer or image, uses a writing atomic or transform feedback
 *     (spirv_effects.c; a module the scan did not see counts as such);
 *   - no vertex input (no binding, the vertex input not dynamic): full-screen passes, and among
 *     them DXVK's own copy, blit, resolve and clear pipelines, whose results stay - unless
 *     VKBRIDGE_ASYNC_COMPILE=2, which lets them skip too (closer to DXVK-async; also D3D11
 *     draws that build their vertices from SV_VertexID);
 *   - flags or structures this layer does not know (pipeline libraries, creation feedback,
 *     anything else: only dynamic rendering, robustness and plain flags2 pass), a batch of more
 *     than one, or more than ASYNC_QUEUE_MAX pipelines already waiting.
 * Compute pipelines are never touched.
 *
 * The objects a queued compile names are kept for it: a vkDestroyShaderModule, PipelineLayout or
 * RenderPass of one still in use is done when the compile ends (DXVK destroys its modules right
 * after creating the pipeline). A derivative compiled in the background loses its base (allowed:
 * the base is only a hint). The app's pipeline cache is not used in the background: the
 * persistent cache (server_pcache.c) takes those pipelines.
 *
 * The draw skipping is decided as the command buffer is replayed into the driver (its
 * vkEndCommandBuffer, server_conn.c), on that thread: a vkCmdBindPipeline of a stand-in that is
 * not ready is not passed down and the draws after it are dropped, until the next graphics bind.
 * A stand-in that is ready is bound as its real pipeline. A compile that fails leaves its draws
 * skipped for good (DXVK skips a failed pipeline's draws too).
 *
 * VKBRIDGE_ASYNC_COMPILE=3 (or "defer"): no draw is ever skipped. A pipeline not compiled within
 * the wait still comes back as a stand-in and compiles on a worker, but the replay of a command
 * buffer that binds it (its vkEndCommandBuffer, which the client sends without waiting for the
 * reply) waits there until it is ready; a compile still in the queue then runs on the replay thread
 * itself instead of waiting for a free worker. The frame still waits for its new pipelines, but
 * at its submit instead of at each draw: the app records the rest of the frame meanwhile, and a
 * burst of new pipelines compiles on the workers side by side instead of one after another at
 * each draw. Since nothing is skipped, the colour/effects rules above do not apply: every pipeline
 * whose create info this layer can hold goes to the background (depth-only, storage writes,
 * full-screen passes, any graphics stages). A create goes to the background only while a worker is
 * idle: with every worker busy the creating thread compiles it itself, as before (it is one more
 * compiler working in parallel, and an app that compiles on several threads of its own - vkd3d-proton,
 * a loading screen - keeps them all). Only a compile that fails in the background leaves its
 * draws skipped (the create already returned VK_SUCCESS). A create with
 * VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT stays synchronous in every mode: the
 * driver answers it from its cache at once (it is counted on its own in the summary).
 *
 * VKBRIDGE_LATE_COMPILE=1 (late mode; off by default): a compile that outlives the compile watchdog's limit is not cut.
 * Every graphics AND compute create whose create info this layer can hold goes to a worker (one more worker is started
 * while every one is busy, up to LATE_WORKERS_MAX; past that the creating thread compiles it itself as before) and the
 * creating thread waits up to the watchdog's limit (vkb_guard_limit_s): a compile done by then comes back as before. One
 * still running then comes back as a stand-in; the worker keeps compiling it with VKBRIDGE_LATE_COMPILE_CAP_S (300) as its
 * limit (server_guard.c late threads): no fallback starts while the original compile is still in the driver (a player's
 * G720 lost 18 God of War pipelines to fallbacks started beside abandoned compiles that then timed out too; Lies of P's
 * DX11 world stayed black after two DXVK compute pipelines were cut at 20 s on the G925), a runner still busy at the cap is
 * stopped there and the watchdog's fallbacks follow as before. Until the compile ends, the draws (graphics) or dispatches
 * (compute) recorded with the stand-in are left out at replay (the same rule as above); then the real pipeline is used.
 * The app's pipeline cache is used (its destroy waits for the compiles that name it). Lines: one per stand-in, one when it
 * finishes (or fails), one at its first real use with what was left out meanwhile, and a summary per device; the guard
 * records a late success in the stuck list as built (m=5 t=1).
 *
 * VKBRIDGE_ASYNC_COMPILE_IMITATE_MS=<ms> (tests, measurements): every graphics compile through
 * this layer waits that long first, synchronous ones included, with the layer off too - a slow
 * compiler for the host suite (host/asyncpipe_test.sh) and an A/B on a fast one.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "spirv_effects.h"
#include "server_cores.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ASYNC_QUEUE_MAX 1024 /* per device: past it, compiles are synchronous again */
#define ASYNC_THREADS_DEFAULT 2
#define ASYNC_THREADS_MAX 8
#define ASYNC_WAIT_MS_DEFAULT 2.0
#define ASYNC_LOG_PERIOD_S 30
#define LATE_WORKERS_MAX 16
#define LATE_CAP_S_DEFAULT 300.0
#define PROXY_BUCKETS 1024
#define OBJ_BUCKETS 1024
#define REFS_MAX 9 /* the modules of up to 6 stages, the layout, the render pass, the cache (late) */

enum { ST_PENDING, ST_READY, ST_FAILED };
enum { OBJ_MODULE, OBJ_LAYOUT, OBJ_RENDER_PASS, OBJ_CACHE };
enum {
    WHY_BATCH, WHY_FLAGS, WHY_CHAIN, WHY_STAGES, WHY_NO_COLOR, WHY_DISCARD, WHY_NO_VERTEX_INPUT, WHY_EFFECTS,
    WHY_MODULE, WHY_QUEUE, WHY_FAIL_REQUIRED, WHY_BUSY, WHY_COUNT
};
static const char *const why_names[WHY_COUNT] = {
    "batch", "flags", "structures", "stages", "no colour output", "rasterizer discard", "no vertex input", "stores or xfb",
    "unknown module", "queue full", "fail-on-compile-required", "every worker busy",
};

typedef struct vkb_async {
    vkb_srv_table *t;
    int on;            /* background compiles; 0: the imitation's delay alone */
    int fullscreen;    /* VKBRIDGE_ASYNC_COMPILE=2: pipelines without vertex input too */
    int defer;         /* VKBRIDGE_ASYNC_COMPILE=3: no draw skipped, the replay waits for the compile */
    int late;          /* VKBRIDGE_LATE_COMPILE=1: stand-ins only past the watchdog's limit, compute too */
    double imitate_ms; /* VKBRIDGE_ASYNC_COMPILE_IMITATE_MS */
    double wait_ms;    /* VKBRIDGE_ASYNC_COMPILE_WAIT_MS */
    /* what this layer calls: the next one down */
    PFN_vkCreateGraphicsPipelines gfx;
    PFN_vkCreateComputePipelines comp;
    PFN_vkDestroyPipelineCache destroy_cache;
    PFN_vkCmdDispatch dispatch;
    PFN_vkCmdDispatchIndirect dispatch_indirect;
    PFN_vkCmdDispatchBase dispatch_base;
    PFN_vkDestroyPipeline destroy_pipe;
    PFN_vkCreateShaderModule create_mod;
    PFN_vkDestroyShaderModule destroy_mod;
    PFN_vkDestroyPipelineLayout destroy_layout;
    PFN_vkDestroyRenderPass destroy_rp;
    PFN_vkBeginCommandBuffer begin;
    PFN_vkCmdBindPipeline bind;
    PFN_vkCmdDraw draw;
    PFN_vkCmdDrawIndexed draw_indexed;
    PFN_vkCmdDrawIndirect draw_indirect;
    PFN_vkCmdDrawIndexedIndirect draw_indexed_indirect;
    PFN_vkCmdDrawIndirectCount draw_indirect_count;
    PFN_vkCmdDrawIndexedIndirectCount draw_indexed_indirect_count;
    PFN_vkCmdDrawMultiEXT draw_multi;
    PFN_vkCmdDrawMultiIndexedEXT draw_multi_indexed;
    PFN_vkCmdDrawIndirectByteCountEXT draw_byte_count;
    /* under lk */
    int queued, running;
    struct vkb_async *next;
    /* statistics (atomic) */
    int said_alive; /* the summary printed when the device was left alive */
    uint64_t n_background, n_quick, n_failed, n_sync[WHY_COUNT], n_sync_slow[WHY_COUNT], draws_skipped, binds_skipped, compile_us_total;
    uint64_t compile_us_max, create_us_max, queue_max;
    uint64_t binds_waited, bind_wait_us_total, bind_wait_us_max, n_stolen; /* defer: replays that waited */
    uint64_t logged_background, logged_skipped;
    uint64_t late_standins, late_ready, late_failed, late_quick, late_dropped, late_binds_dropped, dispatches_skipped;
    uint64_t late_us_max;
    uint32_t late_seq;
    uint32_t chain_stype; /* the first structure that kept a pipeline synchronous (the summary names it) */
    double last_log;
} vkb_async;

/* A pipeline compiled in the background; while the client holds it as a stand-in (exposed), its
 * address is the handle the client has. */
typedef struct apipe {
    vkb_async *a;
    int state;     /* ST_* (lk) */
    int exposed;   /* the client has the stand-in (lk); 0: the creating thread takes the result */
    int destroyed; /* the client destroyed the stand-in while it compiled (lk) */
    int started;   /* taken from the queue, by a worker or a waiting replay (lk) */
    int waiters;   /* replays waiting for it (defer, lk): the last one frees it if destroyed meanwhile */
    int compute;   /* a compute pipeline (late mode) */
    int late;      /* late mode: handed back as a stand-in after the watchdog's limit (lk) */
    int used;      /* late: its first real use was logged (lk) */
    uint32_t id;   /* late: its number in the device's lines */
    uint64_t hash; /* late: the (first) stage's module code hash, for the lines */
    uint64_t dropped, binds_dropped; /* late: draws/dispatches and binds left out while it compiled (lk) */
    double t_exposed, t_done;
    VkPipelineCache cache; /* late: the app's cache, kept for the compile (an OBJ_CACHE ref) */
    VkPipeline real;
    uint8_t *blob; /* the encoded create info */
    size_t blob_len;
    uint32_t nrefs;
    struct objref *refs[REFS_MAX];
    double t_queued;
    struct apipe *qnext, *hnext;
} apipe;

/* An object a queued compile names (and each shader module's scan result). */
typedef struct objref {
    uint64_t h;
    int type;
    vkb_async *a;
    uint32_t fx;  /* modules: SPV_FX_* */
    uint64_t hash; /* modules: the code's hash (vkb_spv_app_hash), for the late lines */
    int refs;     /* queued or running compiles naming it */
    int dead;     /* the client destroyed it: done when refs reaches 0 */
    struct objref *next;
} objref;


static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done_cv; /* CLOCK_MONOTONIC, made once (init_once) */
static pthread_once_t once = PTHREAD_ONCE_INIT;
static apipe *q_head, *q_tail;
static apipe *proxies[PROXY_BUCKETS];
static int nproxies; /* atomic reads: binds look nothing up while it is 0 */
static objref *objs[OBJ_BUCKETS];
static vkb_async *devs;
static int nworkers, want_workers;
static int g_busy; /* compiles queued or running, every device (lk) */
static int g_late;      /* a device in late mode: the workers' compiles get the cap as their watchdog limit */
static double g_late_cap = LATE_CAP_S_DEFAULT;
/* VKBRIDGE_TEST_LATE_WORKERS (host tests only, 0..LATE_WORKERS_MAX): fewer late workers; 0 = none, so every create finds
 * "every worker busy" and compiles on the calling thread (the summary's reasons and its past-the-limit count) */
static int g_late_workers_max = LATE_WORKERS_MAX;

/* The command buffer whose draws this thread drops (its bound pipeline is a stand-in not ready). */
static __thread VkCommandBuffer tls_skip;
static __thread VkCommandBuffer tls_skip_c; /* the same for dispatches (its bound compute pipeline) */
/* late: the stand-in whose draws/dispatches this thread is leaving out, and how many since its bind (added to it under lk
 * at the next bind or begin, while the handle is still a stand-in) */
static __thread apipe *tls_late_g, *tls_late_c;
static __thread uint64_t tls_late_gn, tls_late_cn;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void init_once(void)
{
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&done_cv, &ca);
    pthread_condattr_destroy(&ca);
}

static void stat_max(uint64_t *m, uint64_t v)
{
    uint64_t o = __atomic_load_n(m, __ATOMIC_RELAXED);
    while (v > o && !__atomic_compare_exchange_n(m, &o, v, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static vkb_async *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->async) return t->async;
    pthread_mutex_lock(&lk);
    vkb_async *a = devs; /* a thread without a table: the driver's functions are the same for every device */
    pthread_mutex_unlock(&lk);
    return a;
}

static void imitate(const vkb_async *a)
{
    if (a->imitate_ms <= 0) return;
    uint64_t t0 = vkb_hitch_now();
    usleep((useconds_t)(a->imitate_ms * 1000));
    /* the hitch line counts it as compile time, as it would the slow compiler it stands for */
    if (vkb_hitch_on(a->t->proc)) vkb_hitch_note(a->t->proc, VKB_HITCH_COMPILE, t0, vkb_hitch_now(), 0, 0);
}

/* ------------------------------------------------------------------ handle maps (lk held) */

static unsigned hbucket(uint64_t h, unsigned n) { return (unsigned)((h >> 4) ^ (h >> 20)) & (n - 1); }

static apipe *proxy_find(VkPipeline p)
{
    for (apipe *x = proxies[hbucket((uint64_t)(uintptr_t)p, PROXY_BUCKETS)]; x; x = x->hnext)
        if ((VkPipeline)(uintptr_t)x == p) return x;
    return NULL;
}

static void proxy_add(apipe *x)
{
    unsigned b = hbucket((uint64_t)(uintptr_t)x, PROXY_BUCKETS);
    x->hnext = proxies[b];
    proxies[b] = x;
    __atomic_add_fetch(&nproxies, 1, __ATOMIC_RELEASE);
}

static void proxy_remove(apipe *x)
{
    for (apipe **pp = &proxies[hbucket((uint64_t)(uintptr_t)x, PROXY_BUCKETS)]; *pp; pp = &(*pp)->hnext)
        if (*pp == x) {
            *pp = x->hnext;
            __atomic_sub_fetch(&nproxies, 1, __ATOMIC_RELEASE);
            return;
        }
}

static objref **obj_slot(int type, uint64_t h)
{
    objref **pp = &objs[hbucket(h ^ (uint64_t)type, OBJ_BUCKETS)];
    while (*pp && !((*pp)->h == h && (*pp)->type == type)) pp = &(*pp)->next;
    return pp;
}

static objref *obj_get(vkb_async *a, int type, uint64_t h)
{
    objref **pp = obj_slot(type, h);
    if (*pp) return *pp;
    objref *o = calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->h = h;
    o->type = type;
    o->a = a;
    o->fx = SPV_FX_STORE | SPV_FX_XFB; /* until a scan says otherwise */
    *pp = o;
    return o;
}

static void obj_unlink(objref *o)
{
    objref **pp = obj_slot(o->type, o->h);
    if (*pp == o) *pp = o->next;
}

/* The client's destroy of an object that may be in use by a queued compile. */
static int defer_destroy(int type, uint64_t h)
{
    if (!h) return 0;
    pthread_mutex_lock(&lk);
    objref **pp = obj_slot(type, h), *o = *pp;
    int deferred = o && o->refs > 0;
    if (deferred) o->dead = 1;
    else if (o) {
        *pp = o->next;
        free(o);
    }
    pthread_mutex_unlock(&lk);
    return deferred;
}

static void destroy_obj(vkb_async *a, int type, uint64_t h)
{
    VkDevice d = a->t->device;
    if (type == OBJ_MODULE) a->destroy_mod(d, (VkShaderModule)(uintptr_t)h, NULL);
    else if (type == OBJ_LAYOUT) a->destroy_layout(d, (VkPipelineLayout)(uintptr_t)h, NULL);
    else if (type == OBJ_CACHE) a->destroy_cache(d, (VkPipelineCache)(uintptr_t)h, NULL);
    else a->destroy_rp(d, (VkRenderPass)(uintptr_t)h, NULL);
}

/* A compile is done with its objects: those the client destroyed meanwhile go now. */
static void release_refs(apipe *x)
{
    objref *gone[REFS_MAX];
    uint32_t ng = 0;
    pthread_mutex_lock(&lk);
    for (uint32_t i = 0; i < x->nrefs; i++) {
        objref *o = x->refs[i];
        if (--o->refs == 0 && o->dead) {
            obj_unlink(o);
            gone[ng++] = o;
        }
    }
    x->nrefs = 0;
    pthread_mutex_unlock(&lk);
    for (uint32_t i = 0; i < ng; i++) {
        destroy_obj(x->a, gone[i]->type, gone[i]->h);
        free(gone[i]);
    }
}

/* ------------------------------------------------------------------ which pipelines */

static int dynamic(const VkGraphicsPipelineCreateInfo *ci, VkDynamicState s)
{
    const VkPipelineDynamicStateCreateInfo *d = ci->pDynamicState;
    for (uint32_t i = 0; d && i < d->dynamicStateCount; i++)
        if (d->pDynamicStates[i] == s) return 1;
    return 0;
}

#define FLAGS_OK (VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT | VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT | VK_PIPELINE_CREATE_DERIVATIVE_BIT)

/* The scan of the stages whose SPIR-V comes inline (VkShaderModuleCreateInfo in the stage's
 * chain, maintenance5), before lk is taken; 0 for the others. */
static void scan_inline(const VkGraphicsPipelineCreateInfo *ci, uint32_t fx[6])
{
    for (uint32_t i = 0; i < ci->stageCount && i < 6; i++) {
        fx[i] = 0;
        if (ci->pStages[i].module) continue;
        for (const VkBaseInStructure *s = ci->pStages[i].pNext; s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                const VkShaderModuleCreateInfo *m = (const void *)s;
                fx[i] = spv_effects(m->pCode, m->codeSize);
            }
    }
}

/* Late mode: a create-level structure the wire encoder copies is fine (it reaches the worker as it came); creation
 * feedback too (it is left out of the copy and answered 'no information': flags 0, which the spec allows). */
static int late_chain_ok(const vkb_async *a, VkStructureType t)
{
    return a->late && (t == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO || vkb_struct_size(t) != 0);
}

/* Late mode: the create's own chain without creation feedback (*keep = a malloc'd copy of the other structures, linked;
 * NULL when the chain has none to drop) and the caller's feedback answered 'no information'. 0: out of memory. */
static int late_strip_feedback(const void *pnext, const void **out, void **keep)
{
    *out = pnext;
    *keep = NULL;
    size_t total = 0;
    int drop = 0;
    for (const VkBaseInStructure *b = pnext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) {
            const VkPipelineCreationFeedbackCreateInfo *f = (const void *)b;
            if (f->pPipelineCreationFeedback) memset(f->pPipelineCreationFeedback, 0, sizeof(*f->pPipelineCreationFeedback));
            for (uint32_t i = 0; f->pPipelineStageCreationFeedbacks && i < f->pipelineStageCreationFeedbackCount; i++)
                memset(&f->pPipelineStageCreationFeedbacks[i], 0, sizeof(f->pPipelineStageCreationFeedbacks[i]));
            drop = 1;
        } else {
            total += (vkb_struct_size(b->sType) + 15) & ~(size_t)15;
        }
    }
    if (!drop) return 1;
    if (!total) {
        *out = NULL;
        return 1;
    }
    char *buf = malloc(total);
    if (!buf) return 0;
    VkBaseOutStructure *head = NULL, *tail = NULL;
    size_t off = 0;
    for (const VkBaseInStructure *b = pnext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) continue;
        size_t sz = vkb_struct_size(b->sType);
        VkBaseOutStructure *c = (void *)(buf + off);
        memcpy(c, b, sz);
        c->pNext = NULL;
        if (tail) tail->pNext = c;
        else head = c;
        tail = c;
        off += (sz + 15) & ~(size_t)15;
    }
    *out = head;
    *keep = buf;
    return 1;
}

/* Why ci must compile synchronously (WHY_*), or -1 when its draws may be skipped meanwhile; fx:
 * scan_inline's. Takes a reference on each object it names (refs, *nrefs) when it returns -1; lk
 * held. */
static int classify(vkb_async *a, const VkGraphicsPipelineCreateInfo *ci, VkPipelineCache cache, const uint32_t inline_fx[6], objref **refs,
                    uint32_t *nrefs)
{
    if (ci->flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) return WHY_FAIL_REQUIRED;
    if (ci->flags & ~(VkPipelineCreateFlags)FLAGS_OK) return WHY_FLAGS;
    for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) {
            const VkPipelineCreateFlags2CreateInfo *f = (const void *)s;
            if (f->flags & VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) return WHY_FAIL_REQUIRED;
            if (f->flags & ~(VkPipelineCreateFlags2)(VK_PIPELINE_CREATE_2_DISABLE_OPTIMIZATION_BIT | VK_PIPELINE_CREATE_2_ALLOW_DERIVATIVES_BIT))
                return WHY_FLAGS;
        } else if (s->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO && s->sType != VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO &&
                   !late_chain_ok(a, s->sType)) {
            if (!a->chain_stype) a->chain_stype = s->sType;
            return WHY_CHAIN;
        }
    }
    /* colour output (the defer mode skips nothing: any output will do; late: only a compile the watchdog would have cut
     * skips, and a cut one was worse: no pipeline, a fallback or a stand-in colour) */
    if (!a->defer && !a->late) {
        const VkPipelineRasterizationStateCreateInfo *rs = ci->pRasterizationState;
        if (!rs || rs->rasterizerDiscardEnable || dynamic(ci, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE)) return WHY_DISCARD;
        for (const VkBaseInStructure *s = rs->pNext; s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT) return WHY_EFFECTS;
        const VkPipelineColorBlendStateCreateInfo *cb = ci->pColorBlendState;
        int color = 0;
        for (uint32_t i = 0; cb && cb->pAttachments && i < cb->attachmentCount; i++) color |= cb->pAttachments[i].colorWriteMask != 0;
        if (cb && cb->attachmentCount && dynamic(ci, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT)) color = 1;
        for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                const VkPipelineRenderingCreateInfo *r = (const void *)s;
                int any = 0;
                for (uint32_t i = 0; r->pColorAttachmentFormats && i < r->colorAttachmentCount; i++)
                    any |= r->pColorAttachmentFormats[i] != VK_FORMAT_UNDEFINED;
                if (!any) color = 0;
            }
        if (!color) return WHY_NO_COLOR;
        /* vertex input */
        const VkPipelineVertexInputStateCreateInfo *vi = ci->pVertexInputState;
        if (!a->fullscreen && !dynamic(ci, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT) && (!vi || !vi->vertexBindingDescriptionCount))
            return WHY_NO_VERTEX_INPUT;
    }
    /* stages: a vertex and a fragment stage, each without side effects */
    uint32_t seen = 0, fx = 0, n = 0;
    objref *r[REFS_MAX];
    if (ci->stageCount > 6) return WHY_STAGES;
    for (uint32_t i = 0; i < ci->stageCount; i++) {
        const VkPipelineShaderStageCreateInfo *st = &ci->pStages[i];
        seen |= st->stage;
        const VkShaderModuleCreateInfo *inl = NULL;
        for (const VkBaseInStructure *s = st->pNext; s; s = s->pNext) {
            if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) inl = (const void *)s;
            else if (s->sType != VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO &&
                     s->sType != VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO && s->sType != VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT) {
                if (!a->chain_stype) a->chain_stype = s->sType;
                return WHY_CHAIN;
            }
        }
        if (st->module) {
            objref *o = *obj_slot(OBJ_MODULE, (uint64_t)(uintptr_t)st->module);
            if (!o || o->dead || o->a != a) return WHY_MODULE;
            fx |= o->fx;
            r[n++] = o;
        } else if (inl) {
            fx |= inline_fx[i];
        } else {
            return WHY_MODULE;
        }
    }
    if (seen & ~(VkShaderStageFlags)VK_SHADER_STAGE_ALL_GRAPHICS) return WHY_STAGES;
    if (!a->defer && !a->late && (!(seen & VK_SHADER_STAGE_VERTEX_BIT) || !(seen & VK_SHADER_STAGE_FRAGMENT_BIT))) return WHY_STAGES;
    if (fx && !a->defer && !a->late) return WHY_EFFECTS;
    if (ci->layout) {
        objref *o = obj_get(a, OBJ_LAYOUT, (uint64_t)(uintptr_t)ci->layout);
        if (!o) return WHY_QUEUE;
        r[n++] = o;
    }
    if (ci->renderPass) {
        objref *o = obj_get(a, OBJ_RENDER_PASS, (uint64_t)(uintptr_t)ci->renderPass);
        if (!o) return WHY_QUEUE;
        r[n++] = o;
    }
    if (a->late && cache) {
        objref *o = obj_get(a, OBJ_CACHE, (uint64_t)(uintptr_t)cache);
        if (!o) return WHY_QUEUE;
        r[n++] = o;
    }
    for (uint32_t i = 0; i < n; i++) {
        r[i]->refs++;
        refs[i] = r[i];
    }
    *nrefs = n;
    return -1;
}

/* ------------------------------------------------------------------ workers */

static void log_summary(vkb_async *a, const char *when)
{
    if (a->late) {
        uint64_t nsync = 0, nslow = 0;
        char why[320] = "", slow[320] = "";
        size_t o = 0, q = 0;
        for (int i = 0; i < WHY_COUNT; i++) {
            uint64_t v = __atomic_load_n(&a->n_sync[i], __ATOMIC_RELAXED), w = __atomic_load_n(&a->n_sync_slow[i], __ATOMIC_RELAXED);
            nsync += v;
            nslow += w;
            if (v && o < sizeof(why))
                o += snprintf(why + o, sizeof(why) - o, "%s%s %llu", o ? ", " : " (", why_names[i], (unsigned long long)v);
            if (v && i == WHY_CHAIN && a->chain_stype && o < sizeof(why))
                o += snprintf(why + o, sizeof(why) - o, " (first: structure type %u)", a->chain_stype);
            if (w && q < sizeof(slow)) q += snprintf(slow + q, sizeof(slow) - q, "%s%s %llu", q ? ", " : "", why_names[i], (unsigned long long)w);
        }
        if (o && o < sizeof(why)) snprintf(why + o, sizeof(why) - o, ")");
        VKB_INFO("late compile, device %u%s: %llu pipelines through the workers done within the limit, %llu stand-ins (%llu finished, %llu "
                 "failed, longest %.1f s), %llu draws + %llu dispatches left out (%llu binds); %llu compiled on the calling thread%s; "
                 "%llu of them ran past the limit there%s%s",
                 a->t->id, when, (unsigned long long)a->late_quick, (unsigned long long)a->late_standins, (unsigned long long)a->late_ready,
                 (unsigned long long)a->late_failed, a->late_us_max / 1e6, (unsigned long long)a->draws_skipped,
                 (unsigned long long)a->dispatches_skipped, (unsigned long long)a->late_binds_dropped, (unsigned long long)nsync, why,
                 (unsigned long long)nslow, nslow ? ": " : "", slow);
        return;
    }
    char sync[320] = "";
    size_t o = 0;
    uint64_t nsync = 0;
    for (int i = 0; i < WHY_COUNT; i++) {
        uint64_t v = __atomic_load_n(&a->n_sync[i], __ATOMIC_RELAXED);
        nsync += v;
        if (v && o < sizeof(sync))
            o += snprintf(sync + o, sizeof(sync) - o, "%s%s %llu", o ? ", " : "", why_names[i], (unsigned long long)v);
        if (v && i == WHY_CHAIN && a->chain_stype && o < sizeof(sync))
            o += snprintf(sync + o, sizeof(sync) - o, " (first: structure type %u)", a->chain_stype);
    }
    uint64_t bg = __atomic_load_n(&a->n_background, __ATOMIC_RELAXED);
    char waits[160] = "";
    if (a->defer)
        snprintf(waits, sizeof(waits), ", %llu binds waited for their compile (longest %.0f ms, total %.0f ms; %llu compiled on the replay thread)",
                 (unsigned long long)__atomic_load_n(&a->binds_waited, __ATOMIC_RELAXED), a->bind_wait_us_max / 1000.0,
                 __atomic_load_n(&a->bind_wait_us_total, __ATOMIC_RELAXED) / 1000.0,
                 (unsigned long long)__atomic_load_n(&a->n_stolen, __ATOMIC_RELAXED));
    VKB_INFO("async compile, device %u%s: %llu pipelines in the background (%llu failed, longest %.0f ms, mean %.0f ms, queue up to %llu), "
             "%llu ready within the %.0f ms wait, %llu draws skipped (%llu binds)%s; %llu synchronous%s%s%s (longest call %.0f ms)",
             a->t->id, when, (unsigned long long)bg, (unsigned long long)a->n_failed, a->compile_us_max / 1000.0,
             bg ? a->compile_us_total / 1000.0 / bg : 0.0, (unsigned long long)a->queue_max, (unsigned long long)a->n_quick, a->wait_ms,
             (unsigned long long)a->draws_skipped, (unsigned long long)a->binds_skipped, waits, (unsigned long long)nsync, *sync ? " (" : "", sync,
             *sync ? ")" : "", a->create_us_max / 1000.0);
}

static void compile_job(apipe *x, vkb_arena *arena)
{
    vkb_async *a = x->a;
    /* a replay thread compiling its own wait (defer) goes back to its command buffer after */
    vkb_srv_table *saved_table = vkb_srv_current_table();
    const char *saved_cmd = vkb_srv_current_cmd;
    vkb_srv_set_current_table(a->t); /* the layers beneath find their device by it */
    vkb_srv_current_cmd = x->compute ? "vkCreateComputePipelines (late, in the background)"
                          : saved_table ? "vkCreateGraphicsPipelines (for the replay waiting on it)" : "vkCreateGraphicsPipelines (in the background)";
    double t0 = now_s();
    vkb_dec d;
    vkb_dec_init(&d, x->blob, x->blob_len, arena, NULL, 0);
    VkGraphicsPipelineCreateInfo ci;
    VkComputePipelineCreateInfo cci;
    memset(&ci, 0, sizeof(ci));
    memset(&cci, 0, sizeof(cci));
    if (x->compute) vkb_dec_VkComputePipelineCreateInfo(&d, &cci);
    else vkb_dec_VkGraphicsPipelineCreateInfo(&d, &ci);
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    if (!d.err) {
        if (x->compute) {
            r = a->comp(a->t->device, x->cache, 1, &cci, NULL, &p);
        } else {
            imitate(a);
            r = a->gfx(a->t->device, x->cache, 1, &ci, NULL, &p);
        }
    } else {
        VKB_ERR("async compile: the queued create info did not decode");
    }
    vkb_arena_reset(arena);
    vkb_srv_current_cmd = saved_cmd;
    uint64_t us = (uint64_t)((now_s() - t0) * 1e6);
    __atomic_add_fetch(&a->compile_us_total, us, __ATOMIC_RELAXED);
    stat_max(&a->compile_us_max, us);
    free(x->blob);
    x->blob = NULL;
    release_refs(x);
    if (r != VK_SUCCESS) {
        p = VK_NULL_HANDLE;
        __atomic_add_fetch(&a->n_failed, 1, __ATOMIC_RELAXED);
        if (!a->late)
            VKB_WARN("async compile, device %u: a pipeline failed in the background (%d); its draws stay skipped", a->t->id, r);
    }
    pthread_mutex_lock(&lk);
    x->real = p;
    x->state = p ? ST_READY : ST_FAILED;
    x->t_done = now_s();
    int was_late = x->late, xc = x->compute;
    uint32_t xid = x->id;
    uint64_t xh = x->hash;
    double late_after = x->late ? x->t_done - x->t_exposed : 0;
    int drop = x->exposed && x->destroyed && !x->waiters; /* the client let go of it meanwhile (a waiting replay frees it then) */
    if (x->waiters) pthread_cond_broadcast(&done_cv);
    pthread_mutex_unlock(&lk);
    if (was_late) {
        if (p) __atomic_add_fetch(&a->late_ready, 1, __ATOMIC_RELAXED);
        else __atomic_add_fetch(&a->late_failed, 1, __ATOMIC_RELAXED);
        stat_max(&a->late_us_max, us);
    }
    if (was_late && p)
        VKB_WARN("late compile: device %u: %s pipeline #%u (h-%016llx) finished after %.1f s, %.1f s after its stand-in: in use from now on%s",
                 a->t->id, xc ? "compute" : "graphics", xid, (unsigned long long)xh, us / 1e6, late_after,
                 drop ? " (the app had destroyed it meanwhile)" : "");
    else if (was_late)
        VKB_WARN("late compile: device %u: %s pipeline #%u (h-%016llx) failed after %.1f s (%d): its %s stay left out", a->t->id,
                 xc ? "compute" : "graphics", xid, (unsigned long long)xh, us / 1e6, r, xc ? "dispatches" : "draws");
    if (drop) {
        if (p) a->destroy_pipe(a->t->device, p, NULL);
        free(x);
    }
    double now = now_s();
    pthread_mutex_lock(&lk);
    uint64_t bg = __atomic_load_n(&a->n_background, __ATOMIC_RELAXED), sk = __atomic_load_n(&a->draws_skipped, __ATOMIC_RELAXED);
    int say = now - a->last_log > ASYNC_LOG_PERIOD_S && (bg != a->logged_background || sk != a->logged_skipped);
    if (say) {
        a->last_log = now;
        a->logged_background = bg;
        a->logged_skipped = sk;
    }
    pthread_mutex_unlock(&lk);
    if (say) log_summary(a, " so far");
    vkb_srv_set_current_table(saved_table);
}

static void *worker(void *arg)
{
    (void)arg;
    vkb_cores_plain_thread(); /* started from a connection thread: compiles never take a fast core from the game */
    if (__atomic_load_n(&g_late, __ATOMIC_ACQUIRE)) vkb_guard_set_thread_late_cap(g_late_cap); /* late mode: the cap, not the limit */
    vkb_arena arena = {0};
    pthread_mutex_lock(&lk);
    for (;;) {
        while (!q_head) pthread_cond_wait(&work_cv, &lk);
        apipe *x = q_head;
        q_head = x->qnext;
        if (!q_head) q_tail = NULL;
        vkb_async *a = x->a;
        x->started = 1;
        a->queued--;
        a->running++;
        pthread_mutex_unlock(&lk);
        compile_job(x, &arena); /* x may be gone after it */
        pthread_mutex_lock(&lk);
        a->running--;
        g_busy--;
        pthread_cond_broadcast(&done_cv);
    }
    return NULL;
}

static void start_workers(void) /* lk held */
{
    while (nworkers < want_workers) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&at, 4u << 20); /* as the connection threads: the compiler runs on it */
        int e = pthread_create(&th, &at, worker, NULL);
        pthread_attr_destroy(&at);
        if (e) {
            VKB_WARN("async compile: no worker thread (%s)", strerror(e));
            break;
        }
        nworkers++;
    }
}

/* ------------------------------------------------------------------ the wrappers */

/* Late mode: a create that stayed on the calling thread for [why] and ran at least the compile limit there (the ones late mode
 * did not save from the watchdog's cut). */
static void late_slow(vkb_async *a, VkDevice device, int why, uint32_t n, double took)
{
    if (!a->late || why < 0 || why >= WHY_COUNT) return;
    double lim = vkb_guard_limit_s(device);
    if (lim > 0 && took >= lim * 0.98) __atomic_add_fetch(&a->n_sync_slow[why], n, __ATOMIC_RELAXED);
}

static VkResult sync_create(vkb_async *a, VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                            const VkAllocationCallbacks *al, VkPipeline *out, int why)
{
    /* A base that is a stand-in: its real pipeline when there is one, else no base (only a hint). */
    VkGraphicsPipelineCreateInfo *copy = NULL;
    for (uint32_t i = 0; i < n && ci && __atomic_load_n(&nproxies, __ATOMIC_ACQUIRE); i++) {
        if (!ci[i].basePipelineHandle) continue;
        pthread_mutex_lock(&lk);
        apipe *x = proxy_find(ci[i].basePipelineHandle);
        VkPipeline real = x && x->state == ST_READY ? x->real : VK_NULL_HANDLE;
        pthread_mutex_unlock(&lk);
        if (!x) continue;
        if (!copy) {
            if (!(copy = malloc(n * sizeof(*ci)))) return VK_ERROR_OUT_OF_HOST_MEMORY;
            memcpy(copy, ci, n * sizeof(*ci));
        }
        copy[i].basePipelineHandle = real;
        if (!real) copy[i].flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
    }
    if (copy) ci = copy;
    if (why >= 0) {
        __atomic_add_fetch(&a->n_sync[why], n, __ATOMIC_RELAXED);
        VKB_DBG("async compile, device %u: %u pipeline(s) synchronous (%s)", a->t->id, n, why_names[why]);
    }
    double t0 = now_s();
    imitate(a);
    VkResult r = a->gfx(device, cache, n, ci, al, out);
    double took = now_s() - t0;
    stat_max(&a->create_us_max, (uint64_t)(took * 1e6));
    late_slow(a, device, why, n, took);
    free(copy);
    return r;
}

/* Late mode: a worker is free for one more compile (one more is started while every one is busy, up to
 * LATE_WORKERS_MAX). lk held. */
static int late_worker_free(void)
{
    if (!g_late_workers_max) return 0;
    if (g_busy < nworkers) return 1;
    if (nworkers >= g_late_workers_max) return 0;
    if (want_workers < nworkers + 1) want_workers = nworkers + 1;
    return 1;
}

/* A stage's module code hash for the late lines (lk held for the module record). */
static uint64_t stage_code_hash(const VkPipelineShaderStageCreateInfo *st)
{
    if (st->module) {
        objref *o = *obj_slot(OBJ_MODULE, (uint64_t)(uintptr_t)st->module);
        return o ? o->hash : 0;
    }
    for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *m = (const void *)b;
            return m->pCode ? vkb_spv_app_hash(m->pCode, m->codeSize) : 0;
        }
    return 0;
}

/* x encoded and its objects referenced: queued, then waited for up to the wait (late: the watchdog's limit). Its real
 * handle when done in time (as before), else a stand-in. */
static VkResult enqueue_wait(vkb_async *a, apipe *x, double wait_ms, VkPipeline *out)
{
    double t0 = now_s();
    x->a = a;
    x->t_queued = t0;
    pthread_mutex_lock(&lk);
    start_workers();
    if (q_tail) q_tail->qnext = x;
    else q_head = x;
    q_tail = x;
    a->queued++;
    g_busy++;
    stat_max(&a->queue_max, (uint64_t)a->queued);
    pthread_cond_signal(&work_cv);
    /* a pipeline the cache has is done within the wait: its real handle goes back as before */
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    long long ns = (long long)(wait_ms * 1e6);
    dl.tv_sec += (time_t)(ns / 1000000000LL);
    dl.tv_nsec += (long)(ns % 1000000000LL);
    if (dl.tv_nsec >= 1000000000L) dl.tv_sec++, dl.tv_nsec -= 1000000000L;
    while (x->state == ST_PENDING && ns > 0)
        if (pthread_cond_timedwait(&done_cv, &lk, &dl) == ETIMEDOUT) break;
    int st = x->state;
    VkPipeline real = x->real;
    uint32_t id = 0;
    if (st == ST_PENDING) {
        x->exposed = 1;
        if (a->late) {
            x->late = 1;
            x->t_exposed = now_s();
            x->id = id = ++a->late_seq;
        }
        proxy_add(x);
    }
    int compute = x->compute;
    uint64_t hash = x->hash;
    pthread_mutex_unlock(&lk);
    stat_max(&a->create_us_max, (uint64_t)((now_s() - t0) * 1e6));
    if (st == ST_PENDING) {
        __atomic_add_fetch(&a->n_background, 1, __ATOMIC_RELAXED);
        if (a->late) {
            __atomic_add_fetch(&a->late_standins, 1, __ATOMIC_RELAXED);
            VKB_WARN("late compile: device %u: %s pipeline #%u (h-%016llx) still compiling after %.1f s (the compile limit): stand-in; the "
                     "driver keeps compiling it (up to %.0f s), its %s are left out until it ends",
                     a->t->id, compute ? "compute" : "graphics", id, (unsigned long long)hash, now_s() - t0, g_late_cap,
                     compute ? "dispatches" : "draws");
        }
        *out = (VkPipeline)(uintptr_t)x;
        return VK_SUCCESS;
    }
    /* done in time (the worker leaves an unexposed one to this thread) */
    __atomic_add_fetch(&a->n_quick, 1, __ATOMIC_RELAXED);
    if (a->late) __atomic_add_fetch(&a->late_quick, 1, __ATOMIC_RELAXED);
    free(x);
    *out = real;
    return st == ST_READY ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

/* Late mode: the wait before a stand-in (the watchdog's limit); 0: no limit here, nothing to do late. */
static double late_wait_ms(VkDevice device)
{
    double l = vkb_guard_limit_s(device);
    return l > 0 ? l * 1000.0 : 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL as_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                                 const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *al,
                                                                 VkPipeline *out)
{
    vkb_async *a = cur();
    if (!a->on) return sync_create(a, device, cache, n, ci, al, out, -1);
    if (n != 1 || !ci || !out) return sync_create(a, device, cache, n, ci, al, out, WHY_BATCH);
    double wait_ms = a->late ? late_wait_ms(device) : a->wait_ms;
    if (a->late && wait_ms <= 0) return sync_create(a, device, cache, n, ci, al, out, -1);
    apipe *x = calloc(1, sizeof(*x));
    if (!x) return sync_create(a, device, cache, n, ci, al, out, WHY_QUEUE);
    uint32_t inline_fx[6];
    if (ci->stageCount <= 6) scan_inline(ci, inline_fx);
    pthread_mutex_lock(&lk);
    /* defer: only to an idle worker - with every one busy this thread compiles it itself as before, so
     * an app compiling on several threads (vkd3d-proton's, a loading screen) keeps that parallelism */
    int why = a->queued >= ASYNC_QUEUE_MAX           ? WHY_QUEUE
              : a->late && !late_worker_free()       ? WHY_BUSY
              : a->defer && g_busy >= want_workers ? WHY_BUSY
                                                     : classify(a, ci, cache, inline_fx, x->refs, &x->nrefs);
    if (why < 0 && a->late) x->hash = ci->stageCount ? stage_code_hash(&ci->pStages[ci->stageCount > 1 ? 1 : 0]) : 0;
    pthread_mutex_unlock(&lk);
    if (why < 0) {
        /* the copy the worker decodes: no base pipeline (a hint; the base may be a stand-in) */
        VkGraphicsPipelineCreateInfo c = *ci;
        c.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
        c.basePipelineHandle = VK_NULL_HANDLE;
        c.basePipelineIndex = -1;
        void *keep = NULL;
        int ok = !a->late || late_strip_feedback(ci->pNext, &c.pNext, &keep);
        vkb_enc e;
        vkb_enc_init(&e);
        if (ok) vkb_enc_VkGraphicsPipelineCreateInfo(&e, &c);
        free(keep);
        if (!ok || e.oom || !e.buf) {
            vkb_enc_free(&e);
            release_refs(x);
            why = WHY_QUEUE;
        } else {
            x->blob = e.buf;
            x->blob_len = e.len;
        }
    }
    if (why >= 0) {
        free(x);
        return sync_create(a, device, cache, n, ci, al, out, why);
    }
    x->cache = a->late ? cache : VK_NULL_HANDLE;
    return enqueue_wait(a, x, wait_ms, out);
}

/* Late mode only: a compute pipeline whose create info this layer can hold, as a graphics one. */
static VKAPI_ATTR VkResult VKAPI_CALL as_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                                const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *al,
                                                                VkPipeline *out)
{
    vkb_async *a = cur();
    double wait_ms = a->late ? late_wait_ms(device) : 0;
    if (!a->late || wait_ms <= 0) return a->comp(device, cache, n, ci, al, out);
    if (n != 1 || !ci || !out) { /* counted: before, a batch of compute creates left no reason in the summary */
        __atomic_add_fetch(&a->n_sync[WHY_BATCH], n, __ATOMIC_RELAXED);
        double t0 = now_s();
        VkResult r = a->comp(device, cache, n, ci, al, out);
        late_slow(a, device, WHY_BATCH, n, now_s() - t0);
        return r;
    }
    int why = -1;
    const VkPipelineShaderStageCreateInfo *st = &ci->stage;
    if (ci->flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) why = WHY_FAIL_REQUIRED;
    else if (ci->flags & ~(VkPipelineCreateFlags)FLAGS_OK) why = WHY_FLAGS;
    for (const VkBaseInStructure *b = ci->pNext; why < 0 && b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) {
            const VkPipelineCreateFlags2CreateInfo *f = (const void *)b;
            if (f->flags & VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) why = WHY_FAIL_REQUIRED;
            else if (f->flags & ~(VkPipelineCreateFlags2)(VK_PIPELINE_CREATE_2_DISABLE_OPTIMIZATION_BIT | VK_PIPELINE_CREATE_2_ALLOW_DERIVATIVES_BIT))
                why = WHY_FLAGS;
        } else if (!late_chain_ok(a, b->sType)) {
            if (!a->chain_stype) a->chain_stype = b->sType;
            why = WHY_CHAIN;
        }
    }
    const VkShaderModuleCreateInfo *inl = NULL;
    for (const VkBaseInStructure *b = st->pNext; why < 0 && b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) inl = (const void *)b;
        else if (b->sType != VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO &&
                 b->sType != VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO && b->sType != VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT) {
            if (!a->chain_stype) a->chain_stype = b->sType;
            why = WHY_CHAIN;
        }
    }
    apipe *x = why < 0 ? calloc(1, sizeof(*x)) : NULL;
    if (why < 0 && !x) why = WHY_QUEUE;
    if (why < 0) {
        pthread_mutex_lock(&lk);
        objref *r[3];
        uint32_t nr = 0;
        if (a->queued >= ASYNC_QUEUE_MAX) why = WHY_QUEUE;
        else if (!late_worker_free()) why = WHY_BUSY;
        else if (st->module) {
            objref *o = *obj_slot(OBJ_MODULE, (uint64_t)(uintptr_t)st->module);
            if (!o || o->dead || o->a != a) why = WHY_MODULE;
            else r[nr++] = o;
        } else if (!inl) {
            why = WHY_MODULE;
        }
        if (why < 0 && ci->layout) {
            objref *o = obj_get(a, OBJ_LAYOUT, (uint64_t)(uintptr_t)ci->layout);
            if (o) r[nr++] = o;
            else why = WHY_QUEUE;
        }
        if (why < 0 && cache) {
            objref *o = obj_get(a, OBJ_CACHE, (uint64_t)(uintptr_t)cache);
            if (o) r[nr++] = o;
            else why = WHY_QUEUE;
        }
        if (why < 0) {
            for (uint32_t i = 0; i < nr; i++) {
                r[i]->refs++;
                x->refs[i] = r[i];
            }
            x->nrefs = nr;
            x->hash = stage_code_hash(st);
        }
        pthread_mutex_unlock(&lk);
    }
    if (why < 0) {
        VkComputePipelineCreateInfo c = *ci;
        c.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
        c.basePipelineHandle = VK_NULL_HANDLE;
        c.basePipelineIndex = -1;
        void *keep = NULL;
        int ok = late_strip_feedback(ci->pNext, &c.pNext, &keep);
        vkb_enc e;
        vkb_enc_init(&e);
        if (ok) vkb_enc_VkComputePipelineCreateInfo(&e, &c);
        free(keep);
        if (!ok || e.oom || !e.buf) {
            vkb_enc_free(&e);
            release_refs(x);
            why = WHY_QUEUE;
        } else {
            x->blob = e.buf;
            x->blob_len = e.len;
        }
    }
    if (why >= 0) {
        free(x);
        __atomic_add_fetch(&a->n_sync[why], 1, __ATOMIC_RELAXED);
        double t0 = now_s();
        VkResult r = a->comp(device, cache, n, ci, al, out);
        late_slow(a, device, why, 1, now_s() - t0);
        return r;
    }
    x->compute = 1;
    x->cache = cache;
    return enqueue_wait(a, x, wait_ms, out);
}

static VKAPI_ATTR void VKAPI_CALL as_DestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks *al)
{
    vkb_async *a = cur();
    if (p && __atomic_load_n(&nproxies, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&lk);
        apipe *x = proxy_find(p);
        int pending = 0;
        VkPipeline real = VK_NULL_HANDLE;
        if (x) {
            proxy_remove(x);
            pending = x->state == ST_PENDING || x->waiters; /* a replay still waking from its wait has it too */
            real = x->real;
            if (pending) x->destroyed = 1; /* the worker (or the last waiting replay) destroys it when done */
        }
        pthread_mutex_unlock(&lk);
        if (x) {
            if (!pending) {
                if (real) a->destroy_pipe(device, real, al);
                free(x);
            }
            return;
        }
    }
    a->destroy_pipe(device, p, al);
}

static VKAPI_ATTR VkResult VKAPI_CALL as_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *al,
                                                            VkShaderModule *out)
{
    vkb_async *a = cur();
    VkResult r = a->create_mod(device, ci, al, out);
    if (r != VK_SUCCESS || !*out) return r;
    uint32_t fx = spv_effects(ci->pCode, ci->codeSize);
    pthread_mutex_lock(&lk);
    objref **pp = obj_slot(OBJ_MODULE, (uint64_t)(uintptr_t)*out);
    if (*pp && (*pp)->refs == 0) { /* a stale entry for a reused handle */
        objref *o = *pp;
        *pp = o->next;
        free(o);
    }
    objref *o = *pp ? NULL : obj_get(a, OBJ_MODULE, (uint64_t)(uintptr_t)*out);
    if (o) o->fx = fx;
    if (o && a->late) o->hash = vkb_spv_app_hash(ci->pCode, ci->codeSize);
    pthread_mutex_unlock(&lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL as_DestroyShaderModule(VkDevice device, VkShaderModule m, const VkAllocationCallbacks *al)
{
    vkb_async *a = cur();
    if (!defer_destroy(OBJ_MODULE, (uint64_t)(uintptr_t)m)) a->destroy_mod(device, m, al);
}

static VKAPI_ATTR void VKAPI_CALL as_DestroyPipelineLayout(VkDevice device, VkPipelineLayout l, const VkAllocationCallbacks *al)
{
    vkb_async *a = cur();
    if (!defer_destroy(OBJ_LAYOUT, (uint64_t)(uintptr_t)l)) a->destroy_layout(device, l, al);
}

static VKAPI_ATTR void VKAPI_CALL as_DestroyRenderPass(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks *al)
{
    vkb_async *a = cur();
    if (!defer_destroy(OBJ_RENDER_PASS, (uint64_t)(uintptr_t)rp)) a->destroy_rp(device, rp, al);
}

static VKAPI_ATTR void VKAPI_CALL as_DestroyPipelineCache(VkDevice device, VkPipelineCache c, const VkAllocationCallbacks *al)
{
    vkb_async *a = cur();
    if (!defer_destroy(OBJ_CACHE, (uint64_t)(uintptr_t)c)) a->destroy_cache(device, c, al);
}

/* Late: what this thread left out for a stand-in since its bind goes to that stand-in's count (still a stand-in: the
 * handle is looked up, nothing is touched when the app destroyed it meanwhile). */
static void late_flush(int compute)
{
    apipe **px = compute ? &tls_late_c : &tls_late_g;
    uint64_t *pn = compute ? &tls_late_cn : &tls_late_gn;
    if (!*px) return;
    if (*pn) {
        pthread_mutex_lock(&lk);
        apipe *x = proxy_find((VkPipeline)(uintptr_t)*px);
        if (x) x->dropped += *pn;
        pthread_mutex_unlock(&lk);
    }
    *px = NULL;
    *pn = 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL as_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    if (tls_skip == cb) tls_skip = VK_NULL_HANDLE;
    if (tls_skip_c == cb) tls_skip_c = VK_NULL_HANDLE;
    late_flush(0);
    late_flush(1);
    return cur()->begin(cb, bi);
}

/* defer: the replay binding x (its waiters already counted) waits until it is compiled; one still in the queue is compiled here
 * (this thread would only wait for a worker). Its real pipeline, or VK_NULL_HANDLE when the compile
 * failed (or the client destroyed the stand-in meanwhile: its draws are skipped then). */
static VkPipeline wait_ready(vkb_async *a, apipe *x)
{
    double t0 = now_s();
    int stole = 0;
    pthread_mutex_lock(&lk);
    if (x->state == ST_PENDING && !x->started) {
        for (apipe **pp = &q_head, *prev = NULL; *pp; prev = *pp, pp = &(*pp)->qnext)
            if (*pp == x) {
                *pp = x->qnext;
                if (q_tail == x) q_tail = prev;
                x->qnext = NULL;
                x->started = 1;
                a->queued--;
                a->running++;
                stole = 1;
                break;
            }
    }
    if (stole) {
        pthread_mutex_unlock(&lk);
        vkb_arena arena = {0};
        compile_job(x, &arena); /* x stays: waiters > 0 */
        vkb_arena_free(&arena);
        pthread_mutex_lock(&lk);
        a->running--;
        g_busy--;
        pthread_cond_broadcast(&done_cv);
    }
    while (x->state == ST_PENDING) pthread_cond_wait(&done_cv, &lk);
    VkPipeline real = x->state == ST_READY && !x->destroyed ? x->real : VK_NULL_HANDLE;
    int free_it = --x->waiters == 0 && x->destroyed;
    VkPipeline gone = free_it ? x->real : VK_NULL_HANDLE;
    pthread_mutex_unlock(&lk);
    if (free_it) {
        if (gone) a->destroy_pipe(a->t->device, gone, NULL);
        free(x);
    }
    uint64_t us = (uint64_t)((now_s() - t0) * 1e6);
    __atomic_add_fetch(&a->binds_waited, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&a->bind_wait_us_total, us, __ATOMIC_RELAXED);
    stat_max(&a->bind_wait_us_max, us);
    if (stole) __atomic_add_fetch(&a->n_stolen, 1, __ATOMIC_RELAXED);
    return real;
}

static VKAPI_ATTR void VKAPI_CALL as_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    vkb_async *a = cur();
    if (a->late && (bp == VK_PIPELINE_BIND_POINT_GRAPHICS || bp == VK_PIPELINE_BIND_POINT_COMPUTE)) {
        int c = bp == VK_PIPELINE_BIND_POINT_COMPUTE;
        late_flush(c);
        if (__atomic_load_n(&nproxies, __ATOMIC_ACQUIRE)) {
            pthread_mutex_lock(&lk);
            apipe *x = proxy_find(p);
            VkPipeline real = x && x->state == ST_READY ? x->real : VK_NULL_HANDLE;
            int first = x && real && x->late && !x->used;
            uint64_t dropped = 0, binds = 0;
            double after = 0;
            uint32_t id = 0;
            uint64_t hash = 0;
            if (first) {
                x->used = 1;
                dropped = x->dropped;
                binds = x->binds_dropped;
                after = now_s() - x->t_exposed;
                id = x->id;
                hash = x->hash;
            }
            if (x && !real) x->binds_dropped++;
            pthread_mutex_unlock(&lk);
            if (first)
                VKB_WARN("late compile: device %u: %s pipeline #%u (h-%016llx) first real use %.1f s after its stand-in; %llu %s and %llu binds "
                         "were left out while it compiled",
                         a->t->id, c ? "compute" : "graphics", id, (unsigned long long)hash, after, (unsigned long long)dropped,
                         c ? "dispatches" : "draws", (unsigned long long)binds);
            if (x && !real) { /* still compiling (or failed): its draws/dispatches are dropped */
                if (c) tls_skip_c = cb, tls_late_c = x;
                else tls_skip = cb, tls_late_g = x;
                __atomic_add_fetch(&a->late_binds_dropped, 1, __ATOMIC_RELAXED);
                return;
            }
            if (x) p = real;
        }
        if (c && tls_skip_c == cb) tls_skip_c = VK_NULL_HANDLE;
        if (!c && tls_skip == cb) tls_skip = VK_NULL_HANDLE;
        a->bind(cb, bp, p);
        return;
    }
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        if (__atomic_load_n(&nproxies, __ATOMIC_ACQUIRE)) {
            pthread_mutex_lock(&lk);
            apipe *x = proxy_find(p);
            VkPipeline real = x && x->state == ST_READY ? x->real : VK_NULL_HANDLE;
            int wait = x && x->state == ST_PENDING && a->defer;
            if (wait) x->waiters++; /* under the same lock as the find: a destroy cannot free it meanwhile */
            pthread_mutex_unlock(&lk);
            if (wait) real = wait_ready(a, x); /* x is not touched after: it may be gone */
            if (x && !real) { /* still compiling (or failed): its draws are dropped */
                tls_skip = cb;
                __atomic_add_fetch(&a->binds_skipped, 1, __ATOMIC_RELAXED);
                return;
            }
            if (x) p = real;
        }
        if (tls_skip == cb) tls_skip = VK_NULL_HANDLE;
    }
    a->bind(cb, bp, p);
}

#define SKIP(cb)                                                                    \
    do {                                                                            \
        if (tls_skip && tls_skip == (cb)) {                                         \
            __atomic_add_fetch(&a->draws_skipped, 1, __ATOMIC_RELAXED);             \
            if (tls_late_g) tls_late_gn++;                                          \
            return;                                                                 \
        }                                                                           \
    } while (0)
#define SKIPC(cb)                                                                   \
    do {                                                                            \
        if (tls_skip_c && tls_skip_c == (cb)) {                                     \
            __atomic_add_fetch(&a->dispatches_skipped, 1, __ATOMIC_RELAXED);        \
            if (tls_late_c) tls_late_cn++;                                          \
            return;                                                                 \
        }                                                                           \
    } while (0)

static VKAPI_ATTR void VKAPI_CALL as_CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{
    vkb_async *a = cur();
    SKIPC(cb);
    a->dispatch(cb, x, y, z);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o)
{
    vkb_async *a = cur();
    SKIPC(cb);
    a->dispatch_indirect(cb, b, o);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDispatchBase(VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x, uint32_t y, uint32_t z)
{
    vkb_async *a = cur();
    SKIPC(cb);
    a->dispatch_base(cb, bx, by, bz, x, y, z);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw(cb, vc, ic, fv, fi);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDrawIndexed(VkCommandBuffer cb, uint32_t xc, uint32_t ic, uint32_t fx, int32_t vo, uint32_t fi)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw_indexed(cb, xc, ic, fx, vo, fi);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw_indirect(cb, b, o, n, s);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw_indexed_indirect(cb, b, o, n, s);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co,
                                                         uint32_t m, uint32_t s)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw_indirect_count(cb, b, o, cbuf, co, m, s);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                                VkDeviceSize co, uint32_t m, uint32_t s)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw_indexed_indirect_count(cb, b, o, cbuf, co, m, s);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDrawMultiEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawInfoEXT *d, uint32_t ic, uint32_t fi,
                                                    uint32_t s)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw_multi(cb, n, d, ic, fi, s);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDrawMultiIndexedEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawIndexedInfoEXT *d, uint32_t ic,
                                                           uint32_t fi, uint32_t s, const int32_t *vo)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw_multi_indexed(cb, n, d, ic, fi, s, vo);
}

static VKAPI_ATTR void VKAPI_CALL as_CmdDrawIndirectByteCountEXT(VkCommandBuffer cb, uint32_t ic, uint32_t fi, VkBuffer b, VkDeviceSize o,
                                                                uint32_t co, uint32_t vs)
{
    vkb_async *a = cur();
    SKIP(cb);
    a->draw_byte_count(cb, ic, fi, b, o, co, vs);
}

/* ------------------------------------------------------------------ install */

#define WRAP(field, saved, fn)              \
    do {                                    \
        if (dt->field) {                    \
            a->saved = dt->field;           \
            dt->field = fn;                 \
        }                                   \
    } while (0)
#define UNWRAP(field, saved, fn)                              \
    do {                                                      \
        if (dt->field == fn) dt->field = a->saved;            \
    } while (0)

/* Late mode needs every call it wraps (else nothing late). */
static int dt_has_late(const vkb_dispatch *dt)
{
    return dt->vkCreateComputePipelines && dt->vkDestroyPipelineCache && dt->vkCmdDispatch && dt->vkCmdDispatchIndirect && dt->vkCmdDispatchBase &&
           dt->vkCreateShaderModule && dt->vkDestroyShaderModule && dt->vkDestroyPipelineLayout && dt->vkDestroyRenderPass && dt->vkBeginCommandBuffer;
}

void vkb_async_device_init(vkb_srv_table *t)
{
    const char *on_s = vkb_srv_env("VKBRIDGE_ASYNC_COMPILE");
    const char *im_s = vkb_srv_env("VKBRIDGE_ASYNC_COMPILE_IMITATE_MS");
    const char *w_s = vkb_srv_env("VKBRIDGE_ASYNC_COMPILE_WAIT_MS");
    const char *n_s = vkb_srv_env("VKBRIDGE_ASYNC_COMPILE_THREADS");
    const char *late_s = vkb_srv_env("VKBRIDGE_LATE_COMPILE");
    const char *cap_s = vkb_srv_env("VKBRIDGE_LATE_COMPILE_CAP_S");
    int late = late_s && *late_s && *late_s != '0' && dt_has_late(&t->dt);
    int on = (on_s && *on_s && *on_s != '0') || late;
    if (late) on_s = "1"; /* late mode replaces the async modes (its own waits and skip rules) */
    int mode = !on ? 0 : !strcmp(on_s, "defer") ? 3 : atoi(on_s) > 0 ? atoi(on_s) : 1;
    double im = im_s ? atof(im_s) : 0;
    vkb_dispatch *dt = &t->dt;
    if ((!on && im <= 0) || !dt->vkCreateGraphicsPipelines || !dt->vkDestroyPipeline || !dt->vkCmdBindPipeline) return;
    pthread_once(&once, init_once);
    vkb_async *a = calloc(1, sizeof(*a));
    if (!a) return;
    a->t = t;
    a->on = on;
    a->late = late;
    a->defer = !late && mode == 3;
    a->fullscreen = !late && (mode == 2 || mode == 3);
    if (late) {
        double cap = cap_s && *cap_s ? atof(cap_s) : LATE_CAP_S_DEFAULT;
        g_late_cap = cap > 0 ? cap : LATE_CAP_S_DEFAULT;
        const char *tw = vkb_srv_env("VKBRIDGE_TEST_LATE_WORKERS");
        int w = tw && *tw ? atoi(tw) : 0;
        if (tw && *tw && w >= 0 && w <= LATE_WORKERS_MAX) g_late_workers_max = w;
        __atomic_store_n(&g_late, 1, __ATOMIC_RELEASE);
    }
    a->imitate_ms = im > 0 ? im : 0;
    a->wait_ms = w_s && *w_s ? atof(w_s) : ASYNC_WAIT_MS_DEFAULT;
    if (a->wait_ms < 0) a->wait_ms = 0;
    a->last_log = now_s();
    int threads = n_s && *n_s ? atoi(n_s) : ASYNC_THREADS_DEFAULT;
    threads = threads < 1 ? 1 : threads > ASYNC_THREADS_MAX ? ASYNC_THREADS_MAX : threads;
    WRAP(vkCreateGraphicsPipelines, gfx, as_CreateGraphicsPipelines);
    if (on) {
        WRAP(vkDestroyPipeline, destroy_pipe, as_DestroyPipeline);
        if (dt->vkCreateShaderModule && dt->vkDestroyShaderModule && dt->vkDestroyPipelineLayout && dt->vkDestroyRenderPass &&
            dt->vkBeginCommandBuffer) {
            WRAP(vkCreateShaderModule, create_mod, as_CreateShaderModule);
            WRAP(vkDestroyShaderModule, destroy_mod, as_DestroyShaderModule);
            WRAP(vkDestroyPipelineLayout, destroy_layout, as_DestroyPipelineLayout);
            WRAP(vkDestroyRenderPass, destroy_rp, as_DestroyRenderPass);
            WRAP(vkBeginCommandBuffer, begin, as_BeginCommandBuffer);
            if (a->late) {
                WRAP(vkCreateComputePipelines, comp, as_CreateComputePipelines);
                WRAP(vkDestroyPipelineCache, destroy_cache, as_DestroyPipelineCache);
                WRAP(vkCmdDispatch, dispatch, as_CmdDispatch);
                WRAP(vkCmdDispatchIndirect, dispatch_indirect, as_CmdDispatchIndirect);
                WRAP(vkCmdDispatchBase, dispatch_base, as_CmdDispatchBase);
            }
        } else {
            a->on = 0; /* cannot keep the objects a compile names: nothing in the background */
        }
        WRAP(vkCmdBindPipeline, bind, as_CmdBindPipeline);
        WRAP(vkCmdDraw, draw, as_CmdDraw);
        WRAP(vkCmdDrawIndexed, draw_indexed, as_CmdDrawIndexed);
        WRAP(vkCmdDrawIndirect, draw_indirect, as_CmdDrawIndirect);
        WRAP(vkCmdDrawIndexedIndirect, draw_indexed_indirect, as_CmdDrawIndexedIndirect);
        WRAP(vkCmdDrawIndirectCount, draw_indirect_count, as_CmdDrawIndirectCount);
        WRAP(vkCmdDrawIndexedIndirectCount, draw_indexed_indirect_count, as_CmdDrawIndexedIndirectCount);
        WRAP(vkCmdDrawMultiEXT, draw_multi, as_CmdDrawMultiEXT);
        WRAP(vkCmdDrawMultiIndexedEXT, draw_multi_indexed, as_CmdDrawMultiIndexedEXT);
        WRAP(vkCmdDrawIndirectByteCountEXT, draw_byte_count, as_CmdDrawIndirectByteCountEXT);
    }
    pthread_mutex_lock(&lk);
    if (threads > want_workers) want_workers = threads; /* one pool for every device; started at the first compile */
    a->next = devs;
    devs = a;
    pthread_mutex_unlock(&lk);
    t->async = a;
    if (a->late)
        VKB_INFO("device %u: late compile on (VKBRIDGE_LATE_COMPILE): a pipeline still compiling at the compile limit (%.0f s) comes back as a "
                 "stand-in and keeps compiling (up to %.0f s) on up to %d worker threads; graphics and compute; draws/dispatches left out "
                 "until it ends", t->id, vkb_guard_limit_s(t->device), g_late_cap, LATE_WORKERS_MAX);
    else if (a->on)
        VKB_INFO("device %u: asynchronous pipeline compile on (VKBRIDGE_ASYNC_COMPILE=%d): %d worker thread(s), %.1f ms wait%s%s", t->id,
                 a->defer ? 3 : a->fullscreen ? 2 : 1, want_workers, a->wait_ms,
                 a->defer ? "; no draw skipped: a replay waits for the compiles it binds" : a->fullscreen ? "; pipelines without vertex input too" : "",
                 a->imitate_ms > 0 ? "; compiles slowed down (VKBRIDGE_ASYNC_COMPILE_IMITATE_MS)" : "");
    else
        VKB_INFO("device %u: graphics pipeline compiles slowed down by %.0f ms (VKBRIDGE_ASYNC_COMPILE_IMITATE_MS)%s", t->id, a->imitate_ms,
                 on ? "; asynchronous compile not possible here" : "");
}

/* A device left alive (an interrupted compile still in the driver: server_guard.c) never reaches vkb_async_device_destroy, so its
 * summary - the why of the creates that stayed on the calling thread, the very devices the watchdog cut - is printed here, once. */
void vkb_async_device_left_alive(vkb_srv_table *t)
{
    vkb_async *a = t ? t->async : NULL;
    if (!a || !a->on || __atomic_exchange_n(&a->said_alive, 1, __ATOMIC_RELAXED)) return;
    uint64_t nsync = 0;
    for (int i = 0; i < WHY_COUNT; i++) nsync += __atomic_load_n(&a->n_sync[i], __ATOMIC_RELAXED);
    if (a->n_background || a->n_quick || a->draws_skipped || nsync) log_summary(a, " (left alive with an interrupted compile)");
}

void vkb_async_device_destroy(vkb_srv_table *t)
{
    vkb_async *a = t->async;
    if (!a) return;
    /* queued compiles of this device are dropped, running ones waited for */
    apipe *dropped = NULL;
    pthread_mutex_lock(&lk);
    for (apipe **pp = &q_head; *pp;) {
        apipe *x = *pp;
        if (x->a != a) {
            pp = &x->qnext;
            continue;
        }
        *pp = x->qnext;
        a->queued--;
        g_busy--;
        x->qnext = dropped;
        dropped = x;
    }
    q_tail = NULL;
    for (apipe *x = q_head; x; x = x->qnext) q_tail = x;
    while (a->running) pthread_cond_wait(&done_cv, &lk);
    pthread_mutex_unlock(&lk);
    while (dropped) {
        apipe *x = dropped;
        dropped = x->qnext;
        free(x->blob);
        x->blob = NULL;
        release_refs(x); /* the objects the client destroyed meanwhile go now */
        pthread_mutex_lock(&lk);
        x->state = ST_FAILED;
        int mine = x->exposed; /* an unexposed one belongs to a create still waiting (an app racing its own vkDestroyDevice) */
        if (mine && !x->destroyed) proxy_remove(x);
        pthread_cond_broadcast(&done_cv);
        pthread_mutex_unlock(&lk);
        if (mine && !x->waiters) free(x);
    }
    /* stand-ins the app did not destroy (the driver frees their pipelines with the device), and the
     * device's object records */
    pthread_mutex_lock(&lk);
    for (int b = 0; b < PROXY_BUCKETS; b++)
        for (apipe **pp = &proxies[b]; *pp;) {
            apipe *x = *pp;
            if (x->a != a) {
                pp = &x->hnext;
                continue;
            }
            *pp = x->hnext;
            __atomic_sub_fetch(&nproxies, 1, __ATOMIC_RELEASE);
            free(x);
        }
    for (int b = 0; b < OBJ_BUCKETS; b++)
        for (objref **pp = &objs[b]; *pp;) {
            objref *o = *pp;
            if (o->a != a) {
                pp = &o->next;
                continue;
            }
            *pp = o->next;
            free(o);
        }
    for (vkb_async **pp = &devs; *pp; pp = &(*pp)->next)
        if (*pp == a) {
            *pp = a->next;
            break;
        }
    pthread_mutex_unlock(&lk);
    uint64_t nsync = 0;
    for (int i = 0; i < WHY_COUNT; i++) nsync += a->n_sync[i];
    if (a->on && (a->n_background || a->n_quick || a->draws_skipped || nsync)) log_summary(a, "");
    vkb_dispatch *dt = &t->dt;
    UNWRAP(vkCreateGraphicsPipelines, gfx, as_CreateGraphicsPipelines);
    UNWRAP(vkDestroyPipeline, destroy_pipe, as_DestroyPipeline);
    UNWRAP(vkCreateShaderModule, create_mod, as_CreateShaderModule);
    UNWRAP(vkDestroyShaderModule, destroy_mod, as_DestroyShaderModule);
    UNWRAP(vkDestroyPipelineLayout, destroy_layout, as_DestroyPipelineLayout);
    UNWRAP(vkDestroyRenderPass, destroy_rp, as_DestroyRenderPass);
    UNWRAP(vkBeginCommandBuffer, begin, as_BeginCommandBuffer);
    UNWRAP(vkCreateComputePipelines, comp, as_CreateComputePipelines);
    UNWRAP(vkDestroyPipelineCache, destroy_cache, as_DestroyPipelineCache);
    UNWRAP(vkCmdDispatch, dispatch, as_CmdDispatch);
    UNWRAP(vkCmdDispatchIndirect, dispatch_indirect, as_CmdDispatchIndirect);
    UNWRAP(vkCmdDispatchBase, dispatch_base, as_CmdDispatchBase);
    UNWRAP(vkCmdBindPipeline, bind, as_CmdBindPipeline);
    UNWRAP(vkCmdDraw, draw, as_CmdDraw);
    UNWRAP(vkCmdDrawIndexed, draw_indexed, as_CmdDrawIndexed);
    UNWRAP(vkCmdDrawIndirect, draw_indirect, as_CmdDrawIndirect);
    UNWRAP(vkCmdDrawIndexedIndirect, draw_indexed_indirect, as_CmdDrawIndexedIndirect);
    UNWRAP(vkCmdDrawIndirectCount, draw_indirect_count, as_CmdDrawIndirectCount);
    UNWRAP(vkCmdDrawIndexedIndirectCount, draw_indexed_indirect_count, as_CmdDrawIndexedIndirectCount);
    UNWRAP(vkCmdDrawMultiEXT, draw_multi, as_CmdDrawMultiEXT);
    UNWRAP(vkCmdDrawMultiIndexedEXT, draw_multi_indexed, as_CmdDrawMultiIndexedEXT);
    UNWRAP(vkCmdDrawIndirectByteCountEXT, draw_byte_count, as_CmdDrawIndirectByteCountEXT);
    t->async = NULL;
    free(a);
}
