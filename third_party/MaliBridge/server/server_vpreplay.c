/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * vpreplay (GitHub #72, MK-51): a ViewportIndex written by the vertex (or tessellation evaluation) shader drawn into the
 * right viewport where the driver cannot do it, by drawing once per viewport.
 *
 * Where it acts (decided per device at vkCreateDevice, logged):
 *   P2  multiViewport emulated by the bridge (VKB_EMU_MULTI_VIEWPORT: Mali-G720 r44p1 and older Mali without the feature;
 *       server_emu_compat.c passes the first viewport and scissor only). VKBRIDGE_EMU_VPREPLAY=0 turns it off.
 *   P1  the driver offers multiViewport and shaderOutputViewportIndex and ignores the vertex shader's index (Mali-G615 MC6
 *       r44p1; the startup probe viewport_flip's two-viewport picture): the erratum vp_replay (server_errata.c), which also
 *       makes vs_vpindex (MK-50) stop hiding shaderOutputViewportIndex. VKBRIDGE_ERRATA=-vp_replay turns it off.
 * Elsewhere (the index drawn by the driver) the layer is not installed at all.
 *
 * Which pipelines: complete graphics pipelines (not libraries, none linked from them) whose last pre-rasterization stage is a
 * vertex or tessellation evaluation shader writing ViewportIndex, with more than one viewport (a static viewportCount > 1, or
 * the count dynamic: VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT). Their create info is kept (server_pipekeep.c, the machinery of
 * vb_bake and the vertex input emulation); nothing is kept for any other pipeline. A geometry shader writing it is left as it
 * is (logged once per pipeline: out of scope, the Mali drivers refuse such pipelines anyway).
 *
 * The draw: every vkCmdDraw* (direct, indexed, indirect, indirect-count, multi, byte-count) with such a pipeline bound is
 * replayed once per viewport K in use: variant K bound (made at its first use, kept with the pipeline: spirv_vpreplay.c's
 * module, viewport and scissor count 1 - slot K's static values, or slot K set as slot 0 when they are dynamic), the draw
 * as the app made it; after the last one the app's pipeline is bound again and the slots the replay set are set back to the
 * app's values. Push constants and descriptor sets stay bound (the same layout). Each primitive is drawn whole in its own
 * viewport's replay and clipped whole in the others, so an occlusion query around such a draw counts what the
 * multi-viewport draw would. A draw under a pipeline-statistics, primitives-generated or transform-feedback-stream query, with
 * transform feedback active, or in a secondary that inherits pipeline statistics is NOT replayed (it would count or capture
 * N times): it draws as before the fix (index-0 behaviour), counted and logged once per pipeline.
 *
 * The layer sits over every layer that makes pipelines (server_instance.c: right after the vertex input emulation, beneath
 * the asynchronous compile): a variant goes down through them all as an app pipeline does - the shared-memory barrier and
 * lockstep rewrites, the pipeline caches, the clip/cull and multi-viewport emulations, the errata (viewport_flip on slot 0's
 * sign, vb_bake) - and it is above compat, which would have cut the app's viewports to one.
 *
 * Logs: once per pipeline 'vpreplay: pipeline P writes ViewportIndex with N viewports: replayed per viewport (P1 driver
 * ignores it | P2 multiViewport emulated)'; at most every 10 s while replaying, and at vkDestroyDevice, 'vpreplay: device D:
 * replayed pipelines N, replayed draws M, variants built V (failed F); draws left in viewport 0 L'.
 * Cost: nothing for draws while no such pipeline is alive on the device (one atomic load per command); then a command
 * buffer record per command buffer; N draws and N binds per replayed draw.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"
#include "server_pipekeep.h"
#include "spirv_edit.h"
#include "spirv_vpreplay.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_VP 16
#define BUCKETS 256
#define LOG_PERIOD_S 10

enum { DYN_NONE, DYN_PLAIN, DYN_WITH_COUNT };

typedef struct vpr_pipe {
    VkPipeline h;              /* the app's */
    int refs;                  /* the map's, and each command buffer's that has it bound */
    vkb_pk_ci *k;              /* the kept create info */
    int stage, frag;           /* the pre-rasterization stage's index, the fragment stage's if it reads ViewportIndex (else -1) */
    uint32_t model;
    char entry[64], fentry[64];
    uint8_t dvp, dsc;          /* DYN_* of the viewports and of the scissors */
    uint32_t vcount;           /* viewportCount (0 with the count dynamic) */
    VkViewport svp[MAX_VP];    /* static viewports and scissors */
    VkRect2D ssc[MAX_VP];
    VkPipeline var[MAX_VP];
    uint8_t failed[MAX_VP];
    int told, told_left;
    pthread_mutex_t lock;      /* the variants */
    struct vpr_pipe *next;
} vpr_pipe;

typedef struct vpr_cb {
    VkCommandBuffer cb;
    VkCommandPool pool;
    vpr_pipe *pipe;            /* the bound graphics pipeline's record (a ref), NULL: not one to replay */
    VkViewport vp[MAX_VP];
    VkRect2D sc[MAX_VP];
    uint32_t vp_count, sc_count; /* the last ...WithCount's */
    int queries;               /* active queries a replay would count N times */
    int xfb;                   /* transform feedback active */
    int inherit_stats;         /* a secondary inheriting pipeline statistics */
    struct vpr_cb *next;
} vpr_cb;

typedef struct vpr_qpool {
    VkQueryPool h;
    VkQueryType type;
    struct vpr_qpool *next;
} vpr_qpool;

typedef struct vkb_vpreplay {
    vkb_srv_table *t;
    vkb_dispatch next;         /* the dt beneath this layer */
    vkb_pk *pk;
    const char *why;           /* "P1 driver ignores it" / "P2 multiViewport emulated" */
    pthread_mutex_t lock;
    vpr_pipe *pipes[BUCKETS];
    vpr_cb *cbs[BUCKETS];
    vpr_qpool *qpools[BUCKETS];
    int npipes;                /* records alive: 0 = every command passes straight down */
    unsigned long replayed_pipes, replayed_draws, variants, variant_failed, left, unkept;
    unsigned long logged_draws;
    double last_log;
    struct vkb_vpreplay *gnext;
} vkb_vpreplay;

static pthread_mutex_t glock = PTHREAD_MUTEX_INITIALIZER;
static vkb_vpreplay *all;
static unsigned cb_gen; /* bumped when a cb record or a device's state goes: the per-thread cache is checked against it */

static unsigned hb(uint64_t k)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (unsigned)k & (BUCKETS - 1);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* The device's state: the call's table, else (an async compile worker) found by its device, else the first */
static vkb_vpreplay *V(VkDevice dev)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->vpreplay && (!dev || t->device == dev)) return t->vpreplay;
    pthread_mutex_lock(&glock);
    vkb_vpreplay *v = all;
    while (dev && v && v->t->device != dev) v = v->gnext;
    if (!v) v = all;
    pthread_mutex_unlock(&glock);
    return v;
}

static const void *chain_find(const void *pNext, VkStructureType t)
{
    for (const VkBaseInStructure *b = pNext; b; b = b->pNext)
        if (b->sType == t) return b;
    return NULL;
}

/* ------------------------------------------------------------------ records */

static void pipe_put(vkb_vpreplay *v, vpr_pipe *p)
{
    if (!p || __atomic_sub_fetch(&p->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
    for (int k = 0; k < MAX_VP; k++)
        if (p->var[k]) v->next.vkDestroyPipeline(v->t->device, p->var[k], NULL);
    vkb_pk_release(v->pk, p->k);
    pthread_mutex_destroy(&p->lock);
    free(p);
    __atomic_sub_fetch(&v->npipes, 1, __ATOMIC_ACQ_REL);
}

static vpr_pipe *pipe_find_ref(vkb_vpreplay *v, VkPipeline h)
{
    pthread_mutex_lock(&v->lock);
    vpr_pipe *p = v->pipes[hb((uint64_t)h)];
    while (p && p->h != h) p = p->next;
    if (p) __atomic_add_fetch(&p->refs, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&v->lock);
    return p;
}

static __thread struct {
    vkb_vpreplay *v;
    VkCommandBuffer cb;
    vpr_cb *c;
    unsigned gen;
} tc;

static vpr_cb *cb_find(vkb_vpreplay *v, VkCommandBuffer cb, int make)
{
    unsigned gen = __atomic_load_n(&cb_gen, __ATOMIC_ACQUIRE);
    if (tc.v == v && tc.cb == cb && tc.gen == gen && tc.c) return tc.c;
    pthread_mutex_lock(&v->lock);
    unsigned k = hb((uint64_t)(uintptr_t)cb);
    vpr_cb *c = v->cbs[k];
    while (c && c->cb != cb) c = c->next;
    if (!c && make && (c = calloc(1, sizeof(*c)))) {
        c->cb = cb;
        c->next = v->cbs[k];
        v->cbs[k] = c;
    }
    pthread_mutex_unlock(&v->lock);
    if (c) tc.v = v, tc.cb = cb, tc.c = c, tc.gen = gen;
    return c;
}

static void cb_reset(vkb_vpreplay *v, vpr_cb *c)
{
    vpr_pipe *p = c->pipe;
    VkCommandBuffer cb = c->cb;
    VkCommandPool pool = c->pool;
    vpr_cb *next = c->next;
    memset(c, 0, sizeof(*c));
    c->cb = cb, c->pool = pool, c->next = next;
    pipe_put(v, p);
}

static void cb_drop(vkb_vpreplay *v, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs)
{
    vpr_cb *gone = NULL;
    pthread_mutex_lock(&v->lock);
    for (unsigned k = 0; k < BUCKETS; k++)
        for (vpr_cb **pp = &v->cbs[k]; *pp;) {
            vpr_cb *c = *pp;
            int hit = 0;
            if (n) {
                for (uint32_t i = 0; i < n && !hit; i++) hit = cbs[i] == c->cb;
            } else {
                hit = c->pool == pool;
            }
            if (!hit) {
                pp = &c->next;
                continue;
            }
            *pp = c->next;
            c->next = gone, gone = c;
        }
    __atomic_add_fetch(&cb_gen, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&v->lock);
    while (gone) {
        vpr_cb *c = gone;
        gone = c->next;
        pipe_put(v, c->pipe);
        free(c);
    }
}

static VkQueryType qpool_type(vkb_vpreplay *v, VkQueryPool h)
{
    VkQueryType t = VK_QUERY_TYPE_OCCLUSION;
    pthread_mutex_lock(&v->lock);
    for (vpr_qpool *q = v->qpools[hb((uint64_t)h)]; q; q = q->next)
        if (q->h == h) t = q->type;
    pthread_mutex_unlock(&v->lock);
    return t;
}

/* a query a replayed draw would count N times (an occlusion query is exact: each primitive passes in one replay only) */
static int counting_query(VkQueryType t)
{
    return t == VK_QUERY_TYPE_PIPELINE_STATISTICS || t == VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT ||
           t == VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT || t == VK_QUERY_TYPE_MESH_PRIMITIVES_GENERATED_EXT;
}

static void log_totals(vkb_vpreplay *v, int level)
{
    if (level > vkb_log_level()) return;
    vkb_log(level, "vpreplay: device %u: replayed pipelines %lu, replayed draws %lu, variants built %lu (failed %lu); draws left in viewport 0 %lu",
            v->t->id, __atomic_load_n(&v->replayed_pipes, __ATOMIC_RELAXED), __atomic_load_n(&v->replayed_draws, __ATOMIC_RELAXED),
            __atomic_load_n(&v->variants, __ATOMIC_RELAXED), __atomic_load_n(&v->variant_failed, __ATOMIC_RELAXED),
            __atomic_load_n(&v->left, __ATOMIC_RELAXED));
}

/* ------------------------------------------------------------------ shader modules, layouts, render passes, query pools */

static VKAPI_ATTR VkResult VKAPI_CALL vr_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                            VkShaderModule *out)
{
    vkb_vpreplay *v = V(d);
    VkResult r = v->next.vkCreateShaderModule(d, ci, a, out);
    if (r == VK_SUCCESS) vkb_pk_module_created(v->pk, *out, ci);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL vr_DestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a)
{
    vkb_vpreplay *v = V(d);
    vkb_pk_module_destroyed(v->pk, m);
    v->next.vkDestroyShaderModule(d, m, a);
}

static VKAPI_ATTR void VKAPI_CALL vr_DestroyPipelineLayout(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks *a)
{
    vkb_vpreplay *v = V(d);
    if (l && vkb_pk_layout_destroy(v->pk, l)) return;
    v->next.vkDestroyPipelineLayout(d, l, a);
}

static VKAPI_ATTR void VKAPI_CALL vr_DestroyRenderPass(VkDevice d, VkRenderPass rp, const VkAllocationCallbacks *a)
{
    vkb_vpreplay *v = V(d);
    if (rp && vkb_pk_render_pass_destroy(v->pk, rp)) return;
    v->next.vkDestroyRenderPass(d, rp, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL vr_CreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a,
                                                         VkQueryPool *out)
{
    vkb_vpreplay *v = V(d);
    VkResult r = v->next.vkCreateQueryPool(d, ci, a, out);
    if (r != VK_SUCCESS || !counting_query(ci->queryType)) return r; /* occlusion and timestamp pools: nothing to note */
    vpr_qpool *q = calloc(1, sizeof(*q));
    if (!q) return r;
    q->h = *out, q->type = ci->queryType;
    pthread_mutex_lock(&v->lock);
    unsigned k = hb((uint64_t)*out);
    q->next = v->qpools[k];
    v->qpools[k] = q;
    pthread_mutex_unlock(&v->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL vr_DestroyQueryPool(VkDevice d, VkQueryPool h, const VkAllocationCallbacks *a)
{
    vkb_vpreplay *v = V(d);
    if (h) {
        pthread_mutex_lock(&v->lock);
        for (vpr_qpool **pp = &v->qpools[hb((uint64_t)h)]; *pp; pp = &(*pp)->next)
            if ((*pp)->h == h) {
                vpr_qpool *q = *pp;
                *pp = q->next;
                free(q);
                break;
            }
        pthread_mutex_unlock(&v->lock);
    }
    v->next.vkDestroyQueryPool(d, h, a);
}

/* ------------------------------------------------------------------ pipelines */

static uint32_t model_of(VkShaderStageFlagBits st)
{
    switch (st) {
    case VK_SHADER_STAGE_VERTEX_BIT: return SpvExecutionModelVertex;
    case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: return SpvExecutionModelTessellationEvaluation;
    case VK_SHADER_STAGE_GEOMETRY_BIT: return SpvExecutionModelGeometry;
    case VK_SHADER_STAGE_FRAGMENT_BIT: return SpvExecutionModelFragment;
    default: return ~0u;
    }
}

static const uint32_t *stage_code(vkb_vpreplay *v, const VkPipelineShaderStageCreateInfo *st, size_t *size)
{
    if (st->module) return vkb_pk_code_of(v->pk, st->module, size);
    const VkShaderModuleCreateInfo *mi = chain_find(st->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    if (!mi) return NULL;
    *size = mi->codeSize;
    return mi->pCode;
}

/* does stage st's code have ViewportIndex (written, or read by a fragment shader); -1: unknown code */
static int stage_vp(vkb_vpreplay *v, const VkPipelineShaderStageCreateInfo *st, vkb_vpr_info *info)
{
    size_t size = 0;
    const uint32_t *code = stage_code(v, st, &size);
    if (!code) return -1;
    if (!vkb_spv_vpr_maybe(code, size)) return 0; /* almost every module: no parse */
    if (vkb_spv_vpr_info(code, size, model_of(st->stage), st->pName ? st->pName : "main", info, NULL)) return -1;
    return info->viewport_index;
}

static int dyn_has(const VkGraphicsPipelineCreateInfo *ci, VkDynamicState s)
{
    for (uint32_t i = 0; ci->pDynamicState && i < ci->pDynamicState->dynamicStateCount; i++)
        if (ci->pDynamicState->pDynamicStates[i] == s) return 1;
    return 0;
}

/* A record (not in the map yet) when ci is a pipeline to replay, else NULL with *note what to log once the handle is known.
 * Read BEFORE the layers beneath see ci: the multi-viewport emulation (compat) cuts its viewport count to 1 in place. */
static vpr_pipe *consider(vkb_vpreplay *v, VkDevice d, const VkGraphicsPipelineCreateInfo *ci, const char **note)
{
    *note = NULL;
    const VkPipelineCreateFlags2CreateInfo *f2 = chain_find(ci->pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO);
    if ((ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) || (f2 && (f2->flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR)) ||
        chain_find(ci->pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR))
        return NULL; /* graphics pipeline libraries: not seen on Mali (no VK_EXT_graphics_pipeline_library) */
    int st = -1, rank = 0, fs = -1;
    for (uint32_t i = 0; ci->pStages && i < ci->stageCount; i++) {
        VkShaderStageFlagBits s = ci->pStages[i].stage;
        int r = s == VK_SHADER_STAGE_GEOMETRY_BIT ? 3 : s == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT ? 2 : s == VK_SHADER_STAGE_VERTEX_BIT ? 1 : 0;
        if (r > rank) rank = r, st = (int)i;
        if (s == VK_SHADER_STAGE_FRAGMENT_BIT) fs = (int)i;
    }
    if (st < 0) return NULL;
    int dvp = dyn_has(ci, VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) ? DYN_WITH_COUNT : dyn_has(ci, VK_DYNAMIC_STATE_VIEWPORT) ? DYN_PLAIN : DYN_NONE;
    int dsc = dyn_has(ci, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT) ? DYN_WITH_COUNT : dyn_has(ci, VK_DYNAMIC_STATE_SCISSOR) ? DYN_PLAIN : DYN_NONE;
    const VkPipelineViewportStateCreateInfo *vs = ci->pViewportState;
    uint32_t count = dvp == DYN_WITH_COUNT ? 0 : vs ? vs->viewportCount : 1;
    if (dvp != DYN_WITH_COUNT && count <= 1) return NULL; /* one viewport: index 0 is all there is */
    if (chain_find(ci->pStages[st].pNext, VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT)) return NULL;
    vkb_vpr_info info;
    if (stage_vp(v, &ci->pStages[st], &info) != 1) return NULL; /* the stage writes no ViewportIndex (or its code is not known) */
    if (ci->pStages[st].stage == VK_SHADER_STAGE_GEOMETRY_BIT) {
        *note = "ViewportIndex written by a geometry shader: not replayed (out of scope)";
        return NULL;
    }
    if (info.in_block || !info.position) {
        *note = info.in_block ? "ViewportIndex in a block: not replayed" : "ViewportIndex without gl_Position: not replayed";
        return NULL;
    }
    if (vs && vs->pNext && !(((const VkBaseInStructure *)vs->pNext)->sType == VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT &&
                             !((const VkBaseInStructure *)vs->pNext)->pNext)) {
        *note = "per-viewport state chained to its viewports: not replayed";
        return NULL;
    }
    const char *e = ci->pStages[st].pName ? ci->pStages[st].pName : "main";
    vkb_vpr_info finfo;
    int frag = fs >= 0 && stage_vp(v, &ci->pStages[fs], &finfo) == 1 ? fs : -1;
    const char *fe = frag >= 0 && ci->pStages[fs].pName ? ci->pStages[fs].pName : "main";
    if (strlen(e) >= 64 || strlen(fe) >= 64) return NULL;
    vpr_pipe *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    if (!(p->k = vkb_pk_keep(v->pk, d, ci))) {
        __atomic_add_fetch(&v->unkept, 1, __ATOMIC_RELAXED);
        *note = "writes ViewportIndex with several viewports, but its create info could not be kept: drawn in viewport 0";
        free(p);
        return NULL;
    }
    p->refs = 1, p->stage = st, p->frag = frag, p->model = model_of(ci->pStages[st].stage);
    snprintf(p->entry, sizeof(p->entry), "%s", e);
    snprintf(p->fentry, sizeof(p->fentry), "%s", fe);
    p->dvp = (uint8_t)dvp, p->dsc = (uint8_t)dsc, p->vcount = count > MAX_VP ? MAX_VP : count;
    for (uint32_t i = 0; vs && i < p->vcount; i++) {
        if (dvp == DYN_NONE && vs->pViewports) p->svp[i] = vs->pViewports[i];
        if (dsc == DYN_NONE && vs->pScissors && i < vs->scissorCount) p->ssc[i] = vs->pScissors[i];
    }
    pthread_mutex_init(&p->lock, NULL);
    return p;
}

static VKAPI_ATTR VkResult VKAPI_CALL vr_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                                                 const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                                 VkPipeline *out)
{
    vkb_vpreplay *v = V(d);
    vpr_pipe *one[4], **ps = n <= 4 ? one : calloc(n, sizeof(*ps));
    const char *notes1[4], **notes = n <= 4 ? notes1 : calloc(n, sizeof(*notes));
    if (!ps || !notes) {
        if (ps != one) free(ps);
        if (notes != notes1) free(notes);
        return v->next.vkCreateGraphicsPipelines(d, cache, n, ci, a, out);
    }
    for (uint32_t i = 0; i < n; i++) ps[i] = consider(v, d, &ci[i], &notes[i]);
    VkResult r = v->next.vkCreateGraphicsPipelines(d, cache, n, ci, a, out);
    for (uint32_t i = 0; i < n; i++) {
        vpr_pipe *p = ps[i];
        if (notes[i] && out[i]) VKB_INFO("vpreplay: pipeline %p: %s", (void *)out[i], notes[i]);
        if (!p) continue;
        if (!out[i]) {
            vkb_pk_release(v->pk, p->k);
            pthread_mutex_destroy(&p->lock);
            free(p);
            continue;
        }
        p->h = out[i];
        pthread_mutex_lock(&v->lock);
        unsigned k = hb((uint64_t)p->h);
        p->next = v->pipes[k];
        v->pipes[k] = p;
        __atomic_add_fetch(&v->npipes, 1, __ATOMIC_ACQ_REL);
        pthread_mutex_unlock(&v->lock);
    }
    if (ps != one) free(ps);
    if (notes != notes1) free(notes);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL vr_DestroyPipeline(VkDevice d, VkPipeline h, const VkAllocationCallbacks *a)
{
    vkb_vpreplay *v = V(d);
    vpr_pipe *p = NULL;
    if (h && __atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&v->lock);
        for (vpr_pipe **pp = &v->pipes[hb((uint64_t)h)]; *pp; pp = &(*pp)->next)
            if ((*pp)->h == h) {
                p = *pp;
                *pp = p->next;
                break;
            }
        pthread_mutex_unlock(&v->lock);
    }
    pipe_put(v, p); /* its variants go with the last ref (a command buffer may still have it bound) */
    v->next.vkDestroyPipeline(d, h, a);
}

typedef struct edit_ctx {
    vkb_vpreplay *v;
    vpr_pipe *p;
    uint32_t k;
    VkShaderModule temps[2];
    const char *why;
} edit_ctx;

/* one stage's code swapped for its variant K: a module of its own (destroyed after the make) or the inline code in the arena */
static VkResult swap_stage(edit_ctx *x, VkPipelineShaderStageCreateInfo *st, uint32_t i, uint32_t model, const char *entry, vkb_arena *ar, int slot)
{
    size_t size = 0;
    const uint32_t *code = vkb_pk_stage_code(x->p->k, i, &size);
    VkShaderModuleCreateInfo *inl = (VkShaderModuleCreateInfo *)chain_find(st->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    if (!code && inl) code = inl->pCode, size = inl->codeSize;
    if (!code) {
        x->why = "the stage's code is not kept";
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    uint32_t *out = NULL;
    size_t out_size = 0;
    int r = vkb_spv_vpr_variant(code, size, model, entry, x->k, &out, &out_size, &x->why);
    if (r != 1) {
        if (!x->why) x->why = "nothing to rewrite";
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult res = VK_SUCCESS;
    if (st->module) {
        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, out_size, out};
        res = x->v->next.vkCreateShaderModule(x->v->t->device, &mi, NULL, &x->temps[slot]);
        if (res == VK_SUCCESS) st->module = x->temps[slot];
        else x->why = "vkCreateShaderModule failed";
    } else {
        uint32_t *c = vkb_arena_alloc(ar, out_size);
        if (c) {
            memcpy(c, out, out_size);
            inl->pCode = c, inl->codeSize = out_size;
        } else {
            res = VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    free(out);
    return res;
}

static VkResult edit_variant(VkGraphicsPipelineCreateInfo *ci, vkb_arena *ar, void *ctx)
{
    edit_ctx *x = ctx;
    vpr_pipe *p = x->p;
    VkPipelineShaderStageCreateInfo *st = (VkPipelineShaderStageCreateInfo *)ci->pStages;
    VkResult r = swap_stage(x, &st[p->stage], (uint32_t)p->stage, p->model, p->entry, ar, 0);
    if (r == VK_SUCCESS && p->frag >= 0) r = swap_stage(x, &st[p->frag], (uint32_t)p->frag, SpvExecutionModelFragment, p->fentry, ar, 1);
    if (r != VK_SUCCESS) return r;
    /* a pipeline of its own: no early return, no compile-required failure */
    ci->flags &= ~(VkPipelineCreateFlags)(VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT);
    for (VkBaseOutStructure *b = (VkBaseOutStructure *)ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO)
            ((VkPipelineCreateFlags2CreateInfo *)b)->flags &= ~(VkPipelineCreateFlags2)(
                VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT);
    /* one viewport and one scissor: slot K's (static), or slot 0 set to slot K's at the draw (dynamic) */
    VkPipelineViewportStateCreateInfo *vs = (VkPipelineViewportStateCreateInfo *)ci->pViewportState;
    if (vs) {
        if (p->dvp != DYN_WITH_COUNT) vs->viewportCount = 1;
        if (p->dsc != DYN_WITH_COUNT) vs->scissorCount = 1;
        if (p->dvp == DYN_NONE) {
            VkViewport *w = vkb_arena_alloc(ar, sizeof(*w));
            if (!w) return VK_ERROR_OUT_OF_HOST_MEMORY;
            *w = p->svp[x->k];
            vs->pViewports = w;
        }
        if (p->dsc == DYN_NONE) {
            VkRect2D *s = vkb_arena_alloc(ar, sizeof(*s));
            if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
            *s = p->ssc[x->k];
            vs->pScissors = s;
        }
    }
    return VK_SUCCESS;
}

/* variant K of p (made at its first use); VK_NULL_HANDLE: it could not be made */
static VkPipeline variant(vkb_vpreplay *v, vpr_pipe *p, uint32_t k)
{
    pthread_mutex_lock(&p->lock);
    VkPipeline out = p->var[k];
    if (!out && !p->failed[k]) {
        edit_ctx x = {v, p, k, {0}, NULL};
        double t0 = now_s();
        VkResult r = vkb_pk_make(v->pk, p->k, edit_variant, &x, &out);
        for (int i = 0; i < 2; i++)
            if (x.temps[i]) v->next.vkDestroyShaderModule(v->t->device, x.temps[i], NULL);
        if (r == VK_SUCCESS && out) {
            p->var[k] = out;
            __atomic_add_fetch(&v->variants, 1, __ATOMIC_RELAXED);
            VKB_DBG("vpreplay: pipeline %p: variant for viewport %u made in %.1f ms", (void *)p->h, k, (now_s() - t0) * 1e3);
        } else {
            out = VK_NULL_HANDLE;
            p->failed[k] = 1;
            __atomic_add_fetch(&v->variant_failed, 1, __ATOMIC_RELAXED);
            VKB_WARN("vpreplay: pipeline %p: the variant for viewport %u could not be made (%d%s%s); its draws stay in viewport 0", (void *)p->h, k,
                     r, x.why ? ": " : "", x.why ? x.why : "");
        }
    }
    pthread_mutex_unlock(&p->lock);
    return out;
}

/* ------------------------------------------------------------------ command buffers */

static VKAPI_ATTR VkResult VKAPI_CALL vr_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
    vkb_vpreplay *v = V(d);
    VkResult r = v->next.vkAllocateCommandBuffers(d, ai, out);
    if (r != VK_SUCCESS) return r;
    for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
        vpr_cb *c = cb_find(v, out[i], 1);
        if (c) {
            cb_reset(v, c);
            c->pool = ai->commandPool;
        }
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL vr_FreeCommandBuffers(VkDevice d, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs)
{
    vkb_vpreplay *v = V(d);
    if (n) cb_drop(v, pool, n, cbs);
    v->next.vkFreeCommandBuffers(d, pool, n, cbs);
}

static VKAPI_ATTR void VKAPI_CALL vr_DestroyCommandPool(VkDevice d, VkCommandPool pool, const VkAllocationCallbacks *a)
{
    vkb_vpreplay *v = V(d);
    if (pool) cb_drop(v, pool, 0, NULL);
    v->next.vkDestroyCommandPool(d, pool, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL vr_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    vkb_vpreplay *v = V(NULL);
    vpr_cb *c = __atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE) ? cb_find(v, cb, 1) : cb_find(v, cb, 0);
    if (c) {
        cb_reset(v, c);
        const VkCommandBufferInheritanceInfo *ii = bi ? bi->pInheritanceInfo : NULL;
        /* a secondary run inside the primary's pipeline-statistics query (a primary's own begin has no inheritance) */
        if (ii && ii->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO && ii->pipelineStatistics) c->inherit_stats = 1;
    }
    return v->next.vkBeginCommandBuffer(cb, bi);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    vkb_vpreplay *v = V(NULL);
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && __atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE)) {
        vpr_cb *c = cb_find(v, cb, 1);
        if (c) {
            vpr_pipe *old = c->pipe;
            c->pipe = pipe_find_ref(v, p);
            pipe_put(v, old);
        }
    }
    v->next.vkCmdBindPipeline(cb, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *s)
{
    vkb_vpreplay *v = V(NULL);
    v->next.vkCmdExecuteCommands(cb, n, s);
    /* the primary's bound pipeline and dynamic state are undefined after it: the app binds and sets again */
    vpr_cb *c = __atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE) ? cb_find(v, cb, 0) : NULL;
    if (c && c->pipe) {
        pipe_put(v, c->pipe);
        c->pipe = NULL;
    }
}

static void note_vp(vkb_vpreplay *v, VkCommandBuffer cb, int with_count, uint32_t first, uint32_t n, const VkViewport *vp)
{
    if (!__atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE)) return;
    vpr_cb *c = cb_find(v, cb, 1);
    if (!c) return;
    for (uint32_t i = 0; i < n && first + i < MAX_VP; i++) c->vp[first + i] = vp[i];
    if (with_count) c->vp_count = n;
}

static void note_sc(vkb_vpreplay *v, VkCommandBuffer cb, int with_count, uint32_t first, uint32_t n, const VkRect2D *sc)
{
    if (!__atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE)) return;
    vpr_cb *c = cb_find(v, cb, 1);
    if (!c) return;
    for (uint32_t i = 0; i < n && first + i < MAX_VP; i++) c->sc[first + i] = sc[i];
    if (with_count) c->sc_count = n;
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport *vp)
{
    vkb_vpreplay *v = V(NULL);
    note_vp(v, cb, 0, first, n, vp);
    v->next.vkCmdSetViewport(cb, first, n, vp);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdSetViewportWithCount(VkCommandBuffer cb, uint32_t n, const VkViewport *vp)
{
    vkb_vpreplay *v = V(NULL);
    note_vp(v, cb, 1, 0, n, vp);
    v->next.vkCmdSetViewportWithCount(cb, n, vp);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *sc)
{
    vkb_vpreplay *v = V(NULL);
    note_sc(v, cb, 0, first, n, sc);
    v->next.vkCmdSetScissor(cb, first, n, sc);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdSetScissorWithCount(VkCommandBuffer cb, uint32_t n, const VkRect2D *sc)
{
    vkb_vpreplay *v = V(NULL);
    note_sc(v, cb, 1, 0, n, sc);
    v->next.vkCmdSetScissorWithCount(cb, n, sc);
}

static void note_query(vkb_vpreplay *v, VkCommandBuffer cb, VkQueryPool pool, int delta)
{
    if (!__atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE) || !counting_query(qpool_type(v, pool))) return;
    vpr_cb *c = cb_find(v, cb, 1);
    if (c) c->queries += delta;
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdBeginQuery(VkCommandBuffer cb, VkQueryPool pool, uint32_t q, VkQueryControlFlags f)
{
    vkb_vpreplay *v = V(NULL);
    note_query(v, cb, pool, 1);
    v->next.vkCmdBeginQuery(cb, pool, q, f);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdEndQuery(VkCommandBuffer cb, VkQueryPool pool, uint32_t q)
{
    vkb_vpreplay *v = V(NULL);
    note_query(v, cb, pool, -1);
    v->next.vkCmdEndQuery(cb, pool, q);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdBeginQueryIndexedEXT(VkCommandBuffer cb, VkQueryPool pool, uint32_t q, VkQueryControlFlags f, uint32_t i)
{
    vkb_vpreplay *v = V(NULL);
    note_query(v, cb, pool, 1);
    v->next.vkCmdBeginQueryIndexedEXT(cb, pool, q, f, i);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdEndQueryIndexedEXT(VkCommandBuffer cb, VkQueryPool pool, uint32_t q, uint32_t i)
{
    vkb_vpreplay *v = V(NULL);
    note_query(v, cb, pool, -1);
    v->next.vkCmdEndQueryIndexedEXT(cb, pool, q, i);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdBeginTransformFeedbackEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b,
                                                                  const VkDeviceSize *o)
{
    vkb_vpreplay *v = V(NULL);
    vpr_cb *c = __atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE) ? cb_find(v, cb, 1) : NULL;
    if (c) c->xfb = 1;
    v->next.vkCmdBeginTransformFeedbackEXT(cb, first, n, b, o);
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdEndTransformFeedbackEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b,
                                                                const VkDeviceSize *o)
{
    vkb_vpreplay *v = V(NULL);
    vpr_cb *c = __atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE) ? cb_find(v, cb, 0) : NULL;
    if (c) c->xfb = 0;
    v->next.vkCmdEndTransformFeedbackEXT(cb, first, n, b, o);
}

/* ------------------------------------------------------------------ the draws */

typedef struct draw_args {
    int kind;
    uint32_t a, b, c, d, e;
    int32_t s;
    VkBuffer buf, cbuf;
    VkDeviceSize off, coff;
    const void *p;
    const int32_t *vo;
} draw_args;

enum { D_DRAW, D_INDEXED, D_INDIRECT, D_INDEXED_INDIRECT, D_INDIRECT_COUNT, D_INDEXED_INDIRECT_COUNT, D_BYTES, D_MULTI, D_MULTI_INDEXED };

static void issue(vkb_vpreplay *v, VkCommandBuffer cb, const draw_args *x)
{
    const vkb_dispatch *n = &v->next;
    switch (x->kind) {
    case D_DRAW: n->vkCmdDraw(cb, x->a, x->b, x->c, x->d); break;
    case D_INDEXED: n->vkCmdDrawIndexed(cb, x->a, x->b, x->c, x->s, x->d); break;
    case D_INDIRECT: n->vkCmdDrawIndirect(cb, x->buf, x->off, x->a, x->b); break;
    case D_INDEXED_INDIRECT: n->vkCmdDrawIndexedIndirect(cb, x->buf, x->off, x->a, x->b); break;
    case D_INDIRECT_COUNT: n->vkCmdDrawIndirectCount(cb, x->buf, x->off, x->cbuf, x->coff, x->a, x->b); break;
    case D_INDEXED_INDIRECT_COUNT: n->vkCmdDrawIndexedIndirectCount(cb, x->buf, x->off, x->cbuf, x->coff, x->a, x->b); break;
    case D_BYTES: n->vkCmdDrawIndirectByteCountEXT(cb, x->a, x->b, x->cbuf, x->coff, x->c, x->d); break;
    case D_MULTI: n->vkCmdDrawMultiEXT(cb, x->a, x->p, x->b, x->c, x->d); break;
    case D_MULTI_INDEXED: n->vkCmdDrawMultiIndexedEXT(cb, x->a, x->p, x->b, x->c, x->d, x->vo); break;
    }
}

static void draw(VkCommandBuffer cb, const draw_args *x)
{
    vkb_vpreplay *v = V(NULL);
    vpr_cb *c = __atomic_load_n(&v->npipes, __ATOMIC_ACQUIRE) ? cb_find(v, cb, 0) : NULL;
    vpr_pipe *p = c ? c->pipe : NULL;
    uint32_t n = p ? (p->dvp == DYN_WITH_COUNT ? c->vp_count : p->vcount) : 0;
    if (n > MAX_VP) n = MAX_VP;
    if (n <= 1) {
        issue(v, cb, x);
        return;
    }
    if (c->queries > 0 || c->xfb || c->inherit_stats) {
        __atomic_add_fetch(&v->left, 1, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&p->told_left, 1, __ATOMIC_RELAXED))
            VKB_INFO("vpreplay: pipeline %p: draw left in viewport 0 (a pipeline-statistics/primitives query or transform feedback is active)",
                     (void *)p->h);
        issue(v, cb, x);
        return;
    }
    VkPipeline var[MAX_VP];
    for (uint32_t k = 0; k < n; k++)
        if (!(var[k] = variant(v, p, k))) {
            __atomic_add_fetch(&v->left, 1, __ATOMIC_RELAXED);
            issue(v, cb, x);
            return;
        }
    if (!__atomic_exchange_n(&p->told, 1, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&v->replayed_pipes, 1, __ATOMIC_RELAXED);
        VKB_INFO("vpreplay: pipeline %p writes ViewportIndex with %u viewports: replayed per viewport (%s)", (void *)p->h, n, v->why);
    }
    for (uint32_t k = 0; k < n; k++) {
        v->next.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, var[k]);
        if (p->dvp == DYN_WITH_COUNT) v->next.vkCmdSetViewportWithCount(cb, 1, &c->vp[k]);
        else if (p->dvp == DYN_PLAIN) v->next.vkCmdSetViewport(cb, 0, 1, &c->vp[k]);
        if (p->dsc == DYN_WITH_COUNT) v->next.vkCmdSetScissorWithCount(cb, 1, &c->sc[k]);
        else if (p->dsc == DYN_PLAIN) v->next.vkCmdSetScissor(cb, 0, 1, &c->sc[k]);
        issue(v, cb, x);
    }
    /* the app's state back: its pipeline, and the slots set above */
    v->next.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->h);
    if (p->dvp == DYN_WITH_COUNT) v->next.vkCmdSetViewportWithCount(cb, c->vp_count, c->vp);
    else if (p->dvp == DYN_PLAIN) v->next.vkCmdSetViewport(cb, 0, 1, &c->vp[0]);
    if (p->dsc == DYN_WITH_COUNT && c->sc_count) v->next.vkCmdSetScissorWithCount(cb, c->sc_count > MAX_VP ? MAX_VP : c->sc_count, c->sc);
    else if (p->dsc == DYN_PLAIN) v->next.vkCmdSetScissor(cb, 0, 1, &c->sc[0]);
    __atomic_add_fetch(&v->replayed_draws, 1, __ATOMIC_RELAXED);
    double t = now_s();
    if (t - v->last_log >= LOG_PERIOD_S) {
        v->last_log = t;
        log_totals(v, VKB_LOG_INFO);
    }
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    draw(cb, &(draw_args){.kind = D_DRAW, .a = vc, .b = ic, .c = fv, .d = fi});
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDrawIndexed(VkCommandBuffer cb, uint32_t xc, uint32_t ic, uint32_t fx, int32_t vo, uint32_t fi)
{
    draw(cb, &(draw_args){.kind = D_INDEXED, .a = xc, .b = ic, .c = fx, .s = vo, .d = fi});
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{
    draw(cb, &(draw_args){.kind = D_INDIRECT, .buf = b, .off = o, .a = n, .b = st});
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{
    draw(cb, &(draw_args){.kind = D_INDEXED_INDIRECT, .buf = b, .off = o, .a = n, .b = st});
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co,
                                                         uint32_t max, uint32_t st)
{
    draw(cb, &(draw_args){.kind = D_INDIRECT_COUNT, .buf = b, .off = o, .cbuf = cbuf, .coff = co, .a = max, .b = st});
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                                VkDeviceSize co, uint32_t max, uint32_t st)
{
    draw(cb, &(draw_args){.kind = D_INDEXED_INDIRECT_COUNT, .buf = b, .off = o, .cbuf = cbuf, .coff = co, .a = max, .b = st});
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDrawIndirectByteCountEXT(VkCommandBuffer cb, uint32_t ic, uint32_t fi, VkBuffer b, VkDeviceSize o,
                                                                uint32_t off, uint32_t stride)
{
    draw(cb, &(draw_args){.kind = D_BYTES, .a = ic, .b = fi, .cbuf = b, .coff = o, .c = off, .d = stride});
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDrawMultiEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawInfoEXT *vi, uint32_t ic, uint32_t fi,
                                                    uint32_t st)
{
    draw(cb, &(draw_args){.kind = D_MULTI, .a = n, .p = vi, .b = ic, .c = fi, .d = st});
}

static VKAPI_ATTR void VKAPI_CALL vr_CmdDrawMultiIndexedEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawIndexedInfoEXT *ii, uint32_t ic,
                                                           uint32_t fi, uint32_t st, const int32_t *vo)
{
    draw(cb, &(draw_args){.kind = D_MULTI_INDEXED, .a = n, .p = ii, .b = ic, .c = fi, .d = st, .vo = vo});
}

/* ------------------------------------------------------------------ install */

#define HOOK(f, fn)                     \
    do {                                \
        if (t->dt.f) t->dt.f = (fn);    \
    } while (0)

void vkb_vpreplay_device_init(vkb_srv_table *t)
{
    const char *why = NULL;
    const char *off = vkb_srv_env("VKBRIDGE_EMU_VPREPLAY");
    if (t->emu && (t->emu->flags & VKB_EMU_MULTI_VIEWPORT)) {
        if (off && !strcmp(off, "0")) VKB_INFO("vpreplay: device %u: multiViewport emulated, not replayed (VKBRIDGE_EMU_VPREPLAY=0): first viewport only", t->id);
        else why = "P2 multiViewport emulated";
    }
    if (!why && vkb_errata_on(t, VKB_ERRATUM_VP_REPLAY)) why = "P1 driver ignores it";
    if (!why) return;
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateGraphicsPipelines || !dt->vkDestroyPipeline || !dt->vkCreateShaderModule || !dt->vkDestroyShaderModule ||
        !dt->vkCmdBindPipeline || !dt->vkBeginCommandBuffer || !dt->vkCmdSetViewport || !dt->vkCmdSetScissor || !dt->vkCmdDraw ||
        !dt->vkAllocateCommandBuffers || !dt->vkFreeCommandBuffers || !dt->vkDestroyCommandPool || !dt->vkCreateQueryPool ||
        !dt->vkDestroyQueryPool || !dt->vkCmdBeginQuery || !dt->vkCmdEndQuery) {
        VKB_WARN("vpreplay: device %u lacks an entry point the layer wraps; ViewportIndex drawn in viewport 0", t->id);
        return;
    }
    vkb_vpreplay *v = calloc(1, sizeof(*v));
    if (!v) return;
    v->t = t;
    v->next = t->dt;
    v->why = why;
    pthread_mutex_init(&v->lock, NULL);
    if (!(v->pk = vkb_pk_create(&v->next))) {
        pthread_mutex_destroy(&v->lock);
        free(v);
        return;
    }
    HOOK(vkCreateShaderModule, vr_CreateShaderModule);
    HOOK(vkDestroyShaderModule, vr_DestroyShaderModule);
    HOOK(vkDestroyPipelineLayout, vr_DestroyPipelineLayout);
    HOOK(vkDestroyRenderPass, vr_DestroyRenderPass);
    HOOK(vkCreateQueryPool, vr_CreateQueryPool);
    HOOK(vkDestroyQueryPool, vr_DestroyQueryPool);
    HOOK(vkCreateGraphicsPipelines, vr_CreateGraphicsPipelines);
    HOOK(vkDestroyPipeline, vr_DestroyPipeline);
    HOOK(vkAllocateCommandBuffers, vr_AllocateCommandBuffers);
    HOOK(vkFreeCommandBuffers, vr_FreeCommandBuffers);
    HOOK(vkDestroyCommandPool, vr_DestroyCommandPool);
    HOOK(vkBeginCommandBuffer, vr_BeginCommandBuffer);
    HOOK(vkCmdBindPipeline, vr_CmdBindPipeline);
    HOOK(vkCmdExecuteCommands, vr_CmdExecuteCommands);
    HOOK(vkCmdSetViewport, vr_CmdSetViewport);
    HOOK(vkCmdSetViewportWithCount, vr_CmdSetViewportWithCount);
    HOOK(vkCmdSetScissor, vr_CmdSetScissor);
    HOOK(vkCmdSetScissorWithCount, vr_CmdSetScissorWithCount);
    HOOK(vkCmdBeginQuery, vr_CmdBeginQuery);
    HOOK(vkCmdEndQuery, vr_CmdEndQuery);
    HOOK(vkCmdBeginQueryIndexedEXT, vr_CmdBeginQueryIndexedEXT);
    HOOK(vkCmdEndQueryIndexedEXT, vr_CmdEndQueryIndexedEXT);
    HOOK(vkCmdBeginTransformFeedbackEXT, vr_CmdBeginTransformFeedbackEXT);
    HOOK(vkCmdEndTransformFeedbackEXT, vr_CmdEndTransformFeedbackEXT);
    HOOK(vkCmdDraw, vr_CmdDraw);
    HOOK(vkCmdDrawIndexed, vr_CmdDrawIndexed);
    HOOK(vkCmdDrawIndirect, vr_CmdDrawIndirect);
    HOOK(vkCmdDrawIndexedIndirect, vr_CmdDrawIndexedIndirect);
    HOOK(vkCmdDrawIndirectCount, vr_CmdDrawIndirectCount);
    HOOK(vkCmdDrawIndexedIndirectCount, vr_CmdDrawIndexedIndirectCount);
    HOOK(vkCmdDrawIndirectByteCountEXT, vr_CmdDrawIndirectByteCountEXT);
    HOOK(vkCmdDrawMultiEXT, vr_CmdDrawMultiEXT);
    HOOK(vkCmdDrawMultiIndexedEXT, vr_CmdDrawMultiIndexedEXT);
    v->last_log = now_s();
    t->vpreplay = v;
    pthread_mutex_lock(&glock);
    v->gnext = all;
    all = v;
    pthread_mutex_unlock(&glock);
    VKB_INFO("vpreplay: device %u: a vertex shader's ViewportIndex with several viewports drawn once per viewport (%s)", t->id, why);
}

void vkb_vpreplay_device_destroy(vkb_srv_table *t)
{
    vkb_vpreplay *v = t->vpreplay;
    if (!v) return;
    pthread_mutex_lock(&glock);
    for (vkb_vpreplay **pp = &all; *pp; pp = &(*pp)->gnext)
        if (*pp == v) {
            *pp = v->gnext;
            break;
        }
    pthread_mutex_unlock(&glock);
    log_totals(v, VKB_LOG_INFO);
    for (unsigned k = 0; k < BUCKETS; k++) {
        while (v->cbs[k]) {
            vpr_cb *c = v->cbs[k];
            v->cbs[k] = c->next;
            pipe_put(v, c->pipe);
            free(c);
        }
        while (v->qpools[k]) {
            vpr_qpool *q = v->qpools[k];
            v->qpools[k] = q->next;
            free(q);
        }
    }
    for (unsigned k = 0; k < BUCKETS; k++)
        while (v->pipes[k]) {
            vpr_pipe *p = v->pipes[k];
            v->pipes[k] = p->next;
            pipe_put(v, p);
        }
    vkb_pk_destroy(v->pk);
    __atomic_add_fetch(&cb_gen, 1, __ATOMIC_ACQ_REL);
    tc.v = NULL;
    t->vpreplay = NULL;
    pthread_mutex_destroy(&v->lock);
    free(v);
}
