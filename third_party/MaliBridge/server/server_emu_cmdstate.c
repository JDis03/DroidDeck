/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What an app has bound in a command buffer, for emulations that record commands of their own
 * into it (the BCn decoder's dispatches) and must leave the app's state as it was: the compute
 * pipeline, compute descriptor sets, push constants and push descriptors. Bind calls are kept as
 * they were made (a later call that covers an earlier one replaces it) and replayed in order. Also
 * what those emulations keep alive for a command buffer until it is begun again, reset or freed.
 */
#define _GNU_SOURCE
#include "server_emu.h"
#include "server_percall.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct bind_sets {
    VkPipelineLayout layout;
    uint32_t first, count, ndyn;
    VkDescriptorSet sets[32];
    uint32_t dyn[64];
} bind_sets;

typedef struct push_consts {
    VkPipelineLayout layout;
    VkShaderStageFlags stages;
    uint32_t offset, size;
    uint8_t data[256];
} push_consts;

typedef struct push_tmpl {
    VkDescriptorUpdateTemplate tmpl;
    VkPipelineLayout layout;
    uint32_t set;
    void *data;
    size_t size;
} push_tmpl;

typedef struct cb_state {
    VkCommandBuffer cb;
    VkCommandPool pool;
    VkPipeline compute_pipeline;
    bind_sets *sets;
    uint32_t nsets, capsets;
    push_consts *pcs;
    uint32_t npcs, cappcs;
    push_tmpl *pts;
    uint32_t npts, cappts;
    void *gfx;            /* graphics-side state (divisor emulation) */
    void *bcn;            /* the BC decoder's scratch buffers (server_emu_bcn.c) */
    void *poly;           /* polygon-mode emulation (server_emu_polygon.c) */
    void *dynrend;        /* the framebuffers of emulated renderings (server_emu_dynrend.c) */
    void *dual;           /* the bound dual-source pipeline (server_emu_dualsrc.c) */
    void *push;           /* the last set each emulated push made, per bind point and set (server_emu_push.c); plain data */
    void *dclamp;         /* depth clamp set at record time (server_emu_depthclamp.c) */
    uint32_t begin_flags; /* VkCommandBufferUsageFlags of the last begin */
    int secondary;        /* allocated at VK_COMMAND_BUFFER_LEVEL_SECONDARY */
    uint32_t pushdesc;    /* compute push descriptors pushed without a template since begin (not replayed) */
    /* Descriptor sets emulations record with (no push descriptors), alive until the next begin. */
    VkDescriptorPool *scratch;
    uint32_t nscratch, cur_scratch, used_scratch;
    uint32_t scr_n, scr_cur, scr_prev; /* resets in the open window; most pools one cycle used in the open / the last window */
    struct cb_state *next;
} cb_state;

#define CB_BUCKETS 512
#define SCRATCH_SETS 64
typedef struct cmdstate {
    pthread_mutex_t lock;
    cb_state *b[CB_BUCKETS];
    uint64_t gen;    /* changes whenever a record goes away (the per-thread cache of get()); starts apart from every other cmdstate's */
    int compute_on;  /* the compute shadow is kept (atomic): at once without gating, with the first BC image with it */
    int compute_can; /* a reader of the compute shadow exists on this device (BCN) */
    int cache;       /* get() answers a repeated ask from the thread's cache (off with VKBRIDGE_PERCALL_GATING=0: the mutex every time, as before) */
} cmdstate;

static uint64_t gen_base; /* each cmdstate starts its generations 2^32 apart: a freed one's address reused never matches an old cache */

/* Packed size of the template data being pushed (set by the raw push handler, server_misc.c). */
__thread size_t vkb_emu_push_size;

static cmdstate *g_states_for(vkb_emu_device *e) { return (cmdstate *)e->cmdstate; }

static unsigned ch(VkCommandBuffer cb)
{
    uint64_t k = (uint64_t)(uintptr_t)cb;
    k ^= k >> 30;
    k *= 0xbf58476d1ce4e5b9ull;
    return (unsigned)(k >> 55) & (CB_BUCKETS - 1);
}

/* The record of cb (made when missing). A thread that asks again for the buffer it asked for last (every
 * draw and bind of a replay) is answered from its own cache, valid while no record has gone away since
 * (the same scheme as the errata layer's cb_find); the mutex is for the first ask and for other buffers. */
static __thread struct {
    cmdstate *s;
    VkCommandBuffer cb;
    uint64_t gen;
    cb_state *c;
} tc;

static cb_state *get(vkb_emu_device *e, VkCommandBuffer cb)
{
    cmdstate *s = g_states_for(e);
    if (!s) {
        /* the records are not kept on this device: a reader exists that the gate did not know */
        static cb_state dummy;
        vkb_percall_read_off(e->dev, PC_CB_RECORDS, "cmdstate get");
        return &dummy;
    }
    uint64_t g = __atomic_load_n(&s->gen, __ATOMIC_ACQUIRE);
    if (s->cache && tc.s == s && tc.cb == cb && tc.gen == g) return tc.c;
    pthread_mutex_lock(&s->lock);
    cb_state *c = s->b[ch(cb)];
    while (c && c->cb != cb) c = c->next;
    if (!c) {
        c = calloc(1, sizeof(*c));
        c->cb = cb;
        c->next = s->b[ch(cb)];
        s->b[ch(cb)] = c;
    }
    pthread_mutex_unlock(&s->lock);
    tc.s = s, tc.cb = cb, tc.gen = g, tc.c = c;
    return c;
}

/* A descriptor set of layout `dsl` for a command the emulation records into cb (the BC decoder's,
 * emulated push descriptors); it lives until cb is begun again, when the app has seen the work
 * finish. VK_NULL_HANDLE when even a fresh pool cannot hold it. */
VkDescriptorSet vkb_emu_cb_scratch_set(vkb_emu_device *e, VkCommandBuffer cb, VkDescriptorSetLayout dsl)
{
    cb_state *c = get(e, cb);
    const vkb_dispatch *r = &e->dev->real;
    int fresh = 0;
    for (;;) {
        if (c->cur_scratch >= c->nscratch) {
            const uint32_t per = SCRATCH_SETS * 8;
            VkDescriptorPoolSize sizes[] = {
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, per}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, per},
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, per}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, per},
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, per}, {VK_DESCRIPTOR_TYPE_SAMPLER, per},
                {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, per}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, per},
            };
            VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, SCRATCH_SETS,
                                              (uint32_t)(sizeof(sizes) / sizeof(sizes[0])), sizes};
            VkDescriptorPool pool;
            VkDescriptorPool *np = realloc(c->scratch, (c->nscratch + 1) * sizeof(*np));
            if (!np) return VK_NULL_HANDLE;
            c->scratch = np;
            if (r->vkCreateDescriptorPool(e->dev->device, &pci, NULL, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
            c->scratch[c->nscratch++] = pool;
            fresh = 1;
        }
        if (c->used_scratch < SCRATCH_SETS) {
            VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, c->scratch[c->cur_scratch], 1, &dsl};
            VkDescriptorSet set;
            if (r->vkAllocateDescriptorSets(e->dev->device, &ai, &set) == VK_SUCCESS) {
                c->used_scratch++;
                return set;
            }
            if (fresh && c->used_scratch == 0) return VK_NULL_HANDLE; /* larger than a whole pool */
        }
        fresh = 0;
        c->cur_scratch++;
        c->used_scratch = 0;
    }
}

void *vkb_emu_cb_gfx(vkb_emu_device *e, VkCommandBuffer cb, size_t size)
{
    cb_state *c = get(e, cb);
    if (!c->gfx) c->gfx = calloc(1, size);
    return c->gfx;
}

/* The BC emulation's record of cb if it has one (nothing made: the submit hook asks for every command buffer). */
void *vkb_emu_cb_bcn_peek(vkb_emu_device *e, VkCommandBuffer cb)
{
    cmdstate *s = g_states_for(e);
    pthread_mutex_lock(&s->lock);
    cb_state *c = s->b[ch(cb)];
    while (c && c->cb != cb) c = c->next;
    void *r = c ? c->bcn : NULL;
    pthread_mutex_unlock(&s->lock);
    return r;
}

void *vkb_emu_cb_bcn(vkb_emu_device *e, VkCommandBuffer cb, size_t size)
{
    cb_state *c = get(e, cb);
    if (!c->bcn) c->bcn = calloc(1, size);
    return c->bcn;
}

/* The polygon emulation's record of cb, made when `size` is not 0 and there is none. */
void *vkb_emu_cb_poly(vkb_emu_device *e, VkCommandBuffer cb, size_t size)
{
    cb_state *c = get(e, cb);
    if (!c->poly && size) c->poly = calloc(1, size);
    return c->poly;
}

/* The dynamic rendering emulation's framebuffer list of cb, made when there is none. */
void *vkb_emu_cb_dynrend(vkb_emu_device *e, VkCommandBuffer cb, size_t size)
{
    cb_state *c = get(e, cb);
    if (!c->dynrend) c->dynrend = calloc(1, size);
    return c->dynrend;
}

/* The dual-source split's record of cb (its bound pipeline), made when `size` is not 0 and there is none. */
void *vkb_emu_cb_dual(vkb_emu_device *e, VkCommandBuffer cb, size_t size)
{
    cb_state *c = get(e, cb);
    if (!c->dual && size) c->dual = calloc(1, size);
    return c->dual;
}

/* The push descriptor emulation's record of cb (the sets its pushes made since begin), made when there is none. */
void *vkb_emu_cb_push(vkb_emu_device *e, VkCommandBuffer cb, size_t size)
{
    cb_state *c = get(e, cb);
    if (!c->push && size) c->push = calloc(1, size);
    return c->push;
}

/* The depth clamp emulation's record of cb, made when `size` is not 0 and there is none. */
void *vkb_emu_cb_dclamp(vkb_emu_device *e, VkCommandBuffer cb, size_t size)
{
    cb_state *c = get(e, cb);
    if (!c->dclamp && size) c->dclamp = calloc(1, size);
    return c->dclamp;
}

/* What the app made cb with and began it with: its pool (VK_NULL_HANDLE when unseen), its level. */
VkCommandPool vkb_emu_cb_origin(vkb_emu_device *e, VkCommandBuffer cb, int *secondary, uint32_t *begin_flags)
{
    cb_state *c = get(e, cb);
    *secondary = c->secondary;
    *begin_flags = c->begin_flags;
    return c->pool;
}

/* The scratch pools a buffer made for one spike (a load screen's BC decodes) were kept for good. Like the client's stream buffers
 * (client/streamtrim.c): the most pools one cycle used in the last 2 windows of 32 resets; pools beyond twice that go back. Called
 * where the buffer's work is known finished (begin, reset), on the thread that replays it. */
static void scratch_trim(vkb_emu_device *e, cb_state *c, uint32_t used)
{
    if (used > c->scr_cur) c->scr_cur = used;
    if (++c->scr_n < 32) return;
    uint32_t recent = c->scr_cur > c->scr_prev ? c->scr_cur : c->scr_prev;
    c->scr_prev = c->scr_cur;
    c->scr_cur = 0;
    c->scr_n = 0;
    uint32_t keep = recent < 1 ? 1 : recent;
    if (c->nscratch <= 2 * keep) return;
    uint32_t gone = c->nscratch - keep;
    for (uint32_t j = keep; j < c->nscratch; j++) e->dev->real.vkDestroyDescriptorPool(e->dev->device, c->scratch[j], NULL);
    c->nscratch = keep;
    static uint64_t total;
    uint64_t n = __atomic_add_fetch(&total, gone, __ATOMIC_RELAXED);
    if ((n & (n - 1)) == 0) VKB_INFO("scratch descriptor pools: %llu given back so far (a command buffer kept more than twice what its last 64 uses took)", (unsigned long long)n);
}

static void reset(vkb_emu_device *e, cb_state *c)
{
    uint32_t used = c->nscratch ? c->cur_scratch + (c->used_scratch ? 1 : 0) : 0;
    for (uint32_t i = 0; i < c->nscratch && i <= c->cur_scratch; i++)
        e->dev->real.vkResetDescriptorPool(e->dev->device, c->scratch[i], 0);
    if (c->nscratch > 1 && vkb_pooltrim_on(e->dev)) scratch_trim(e, c, used);
    c->cur_scratch = 0;
    c->used_scratch = 0;
    c->compute_pipeline = VK_NULL_HANDLE;
    c->nsets = 0;
    c->npcs = 0;
    c->pushdesc = 0;
    for (uint32_t i = 0; i < c->npts; i++) free(c->pts[i].data);
    c->npts = 0;
    vkb_emu_gfx_reset(c->gfx);
    vkb_emu_bcn_cb_release(e, c->bcn);
    vkb_emu_polygon_cb_reset(e, c->cb, c->pool, &c->poly);
    vkb_emu_dynrend_cb_reset(e, c->dynrend);
    free(c->dual); /* a pipeline is bound again before any draw */
    c->dual = NULL;
    free(c->push); /* its sets came from the scratch pools reset above */
    c->push = NULL;
    vkb_emu_depth_clamp_cb_reset(c->dclamp);
}

static void destroy(vkb_emu_device *e, cb_state *c)
{
    reset(e, c);
    for (uint32_t j = 0; j < c->nscratch; j++) e->dev->real.vkDestroyDescriptorPool(e->dev->device, c->scratch[j], NULL);
    free(c->scratch);
    free(c->sets);
    free(c->pcs);
    free(c->pts);
    vkb_emu_gfx_free(c->gfx);
    free(c->bcn);
    vkb_emu_polygon_cb_free(e, c->poly);
    vkb_emu_dynrend_cb_free(e, c->dynrend);
    free(c->dclamp);
    free(c);
}

/* Forgets command buffers the app freed: one handle, or (cb NULL) every one of a pool. */
static void forget(vkb_emu_device *e, VkCommandPool pool, VkCommandBuffer cb)
{
    cmdstate *s = g_states_for(e);
    for (unsigned i = cb ? ch(cb) : 0; i < (cb ? ch(cb) + 1 : CB_BUCKETS); i++) {
        pthread_mutex_lock(&s->lock);
        cb_state **pp = &s->b[i], *gone = NULL;
        while (*pp) {
            cb_state *c = *pp;
            if (cb ? c->cb == cb : c->pool == pool) {
                *pp = c->next;
                c->next = gone;
                gone = c;
            } else {
                pp = &c->next;
            }
        }
        if (gone) __atomic_add_fetch(&s->gen, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&s->lock);
        while (gone) {
            cb_state *c = gone;
            gone = c->next;
            destroy(e, c);
        }
    }
}

/* Is the app's compute state kept (the BC decoder's reader)? */
static inline int compute_kept(vkb_emu_device *e)
{
    cmdstate *s = g_states_for(e);
    return s && __atomic_load_n(&s->compute_on, __ATOMIC_ACQUIRE);
}

/* The first BC image is made (server_emu_layer.c, before the driver sees the image): from here the
 * app's compute state is kept. Every copy into a BC image comes after the image's creation returned
 * to the app, and a command buffer is replayed whole at its vkEndCommandBuffer, so a buffer with such
 * a copy was begun after this store: its state from the begin on is complete. */
void vkb_emu_cmdstate_arm_compute(vkb_emu_device *e)
{
    cmdstate *s = g_states_for(e);
    if (!s || !s->compute_can || __atomic_load_n(&s->compute_on, __ATOMIC_ACQUIRE)) return;
    /* VKBRIDGE_TEST_PERCALL_NOARM=1 (host/percall_test.sh): never armed, to see that the guard and the checks notice */
    const char *noarm = vkb_srv_env("VKBRIDGE_TEST_PERCALL_NOARM");
    if (noarm && *noarm && strcmp(noarm, "0")) return;
    if (!__atomic_exchange_n(&s->compute_on, 1, __ATOMIC_ACQ_REL))
        VKB_INFO("device %u: per-call tracking: the app's compute state is kept from now on (first BC image)", e->dev->id);
}

/* ------------------------------------------------------------------ wrappers */

/* What the first begins carry (the tablet's driver crashed inside one; device run 5). */
static void log_begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info)
{
    static int logged;
    if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 24 && info) {
        char chain[160] = "";
        size_t len = 0;
        for (const VkBaseInStructure *b = info->pNext; b && len < sizeof(chain) - 16; b = b->pNext)
            len += (size_t)snprintf(chain + len, sizeof(chain) - len, " %d", (int)b->sType);
        const VkCommandBufferInheritanceInfo *ii = info->pInheritanceInfo;
        VKB_INFO("begin cb %p: flags 0x%x, inheritance %p%s%s", (void *)cb, info->flags, (const void *)ii, len ? ", chain" : "", chain);
        if (ii) {
            len = 0;
            chain[0] = 0;
            for (const VkBaseInStructure *b = ii->pNext; b && len < sizeof(chain) - 16; b = b->pNext)
                len += (size_t)snprintf(chain + len, sizeof(chain) - len, " %d", (int)b->sType);
            VKB_INFO("  inheritance: sType %d render pass %llx subpass %u framebuffer %llx%s%s", ii->sType,
                     (unsigned long long)ii->renderPass, ii->subpass, (unsigned long long)ii->framebuffer, len ? ", chain" : "", chain);
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL emu_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info)
{
    log_begin(cb, info);
    vkb_emu_device *e = vkb_emu_cur();
    if (g_states_for(e)) { /* no records to keep when no emulation reads them (server_percall.c): a begin is only logged */
        cb_state *c = get(e, cb);
        reset(e, c);
        c->begin_flags = info ? info->flags : 0;
    }
    return vkb_emu_real()->vkBeginCommandBuffer(cb, info);
}

static VKAPI_ATTR VkResult VKAPI_CALL emu_AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *info,
                                                                VkCommandBuffer *cbs)
{
    VkResult r = vkb_emu_real()->vkAllocateCommandBuffers(device, info, cbs);
    if (r == VK_SUCCESS) {
        vkb_emu_device *e = vkb_emu_cur();
        for (uint32_t i = 0; i < info->commandBufferCount; i++) {
            forget(e, VK_NULL_HANDLE, cbs[i]); /* a handle the driver reused */
            cb_state *c = get(e, cbs[i]);
            c->pool = info->commandPool;
            c->secondary = info->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        }
    }
    return r;
}

/* A reset, like a begin, means the app has seen the buffer's work finish (no command buffer of a
 * pool being reset may be pending), so what emulations keep for it goes back now. Until these were
 * hooked a command buffer that was reset and then left unbegun kept its decode scratch: DXVK resets
 * a command list's pool and begins only the buffers the next use needs. */
static VKAPI_ATTR VkResult VKAPI_CALL emu_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags flags)
{
    vkb_emu_device *e = vkb_emu_cur();
    reset(e, get(e, cb));
    return vkb_emu_real()->vkResetCommandBuffer(cb, flags);
}

static VKAPI_ATTR VkResult VKAPI_CALL emu_ResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
    vkb_emu_device *e = vkb_emu_cur();
    cmdstate *s = g_states_for(e);
    for (unsigned i = 0; i < CB_BUCKETS; i++) {
        pthread_mutex_lock(&s->lock);
        for (cb_state *c = s->b[i]; c; c = c->next)
            if (c->pool == pool) reset(e, c);
        pthread_mutex_unlock(&s->lock);
    }
    return vkb_emu_real()->vkResetCommandPool(device, pool, flags);
}

static VKAPI_ATTR void VKAPI_CALL emu_FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs)
{
    vkb_emu_device *e = vkb_emu_cur();
    for (uint32_t i = 0; i < n; i++)
        if (cbs[i]) forget(e, pool, cbs[i]);
    vkb_emu_real()->vkFreeCommandBuffers(device, pool, n, cbs);
}

static VKAPI_ATTR void VKAPI_CALL emu_DestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks *pAllocator)
{
    if (pool) forget(vkb_emu_cur(), pool, VK_NULL_HANDLE);
    vkb_emu_real()->vkDestroyCommandPool(device, pool, pAllocator);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    vkb_emu_device *e = vkb_emu_cur();
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE && compute_kept(e)) get(e, cb)->compute_pipeline = p;
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) vkb_emu_gfx_bind_pipeline(e, cb, p);
    vkb_emu_real()->vkCmdBindPipeline(cb, bp, p);
}

/* A compute descriptor-set bind, from either entry point, into the one ordered list. */
static void track_sets(VkCommandBuffer cb, VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet *sets,
                       uint32_t ndyn, const uint32_t *dyn)
{
    if (count <= 32 && ndyn <= 64 && compute_kept(vkb_emu_cur())) {
        cb_state *c = get(vkb_emu_cur(), cb);
        /* Drop earlier calls this one covers completely. */
        uint32_t k = 0;
        for (uint32_t i = 0; i < c->nsets; i++) {
            bind_sets *b = &c->sets[i];
            if (b->first >= first && b->first + b->count <= first + count) continue;
            c->sets[k++] = *b;
        }
        c->nsets = k;
        if (c->nsets == c->capsets) {
            c->capsets = c->capsets ? c->capsets * 2 : 8;
            c->sets = realloc(c->sets, c->capsets * sizeof(*c->sets));
        }
        bind_sets *b = &c->sets[c->nsets++];
        b->layout = layout;
        b->first = first;
        b->count = count;
        b->ndyn = ndyn;
        memcpy(b->sets, sets, count * sizeof(*sets));
        if (ndyn) memcpy(b->dyn, dyn, ndyn * sizeof(*dyn));
    }
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout,
                                                           uint32_t first, uint32_t count, const VkDescriptorSet *sets,
                                                           uint32_t ndyn, const uint32_t *dyn)
{
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) track_sets(cb, layout, first, count, sets, ndyn, dyn);
    vkb_emu_real()->vkCmdBindDescriptorSets(cb, bp, layout, first, count, sets, ndyn, dyn);
}

/* A compute push-constant range, from either entry point, into the one ordered list. */
static void track_push(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size,
                       const void *data)
{
    if ((stages & VK_SHADER_STAGE_COMPUTE_BIT) && offset + size <= 256 && compute_kept(vkb_emu_cur())) {
        cb_state *c = get(vkb_emu_cur(), cb);
        uint32_t k = 0;
        for (uint32_t i = 0; i < c->npcs; i++) {
            push_consts *p = &c->pcs[i];
            if (p->offset >= offset && p->offset + p->size <= offset + size && p->stages == stages) continue;
            c->pcs[k++] = *p;
        }
        c->npcs = k;
        if (c->npcs == c->cappcs) {
            c->cappcs = c->cappcs ? c->cappcs * 2 : 8;
            c->pcs = realloc(c->pcs, c->cappcs * sizeof(*c->pcs));
        }
        push_consts *p = &c->pcs[c->npcs++];
        p->layout = layout;
        p->stages = stages;
        p->offset = offset;
        p->size = size;
        memcpy(p->data + offset, data, size);
    }
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdPushConstants(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages,
                                                      uint32_t offset, uint32_t size, const void *data)
{
    track_push(cb, layout, stages, offset, size, data);
    vkb_emu_real()->vkCmdPushConstants(cb, layout, stages, offset, size, data);
}

/* VK_KHR_maintenance6's forms, when the driver has them (Mali-G925 r54+; without them server_emu_compat.c turns them
 * into the 1.0 calls above). DXVK 3.x binds and pushes ONLY through these (dxvk_cmdlist.h, its legacy path): until they
 * were tracked, the restore after a BC conversion replayed nothing for it and the app's next dispatch in that command
 * buffer ran with the converter's set 0 and push constants. Both forms feed one list in call order, so a 1.0 call and a
 * 2-form call that cover each other replace each other; the replay uses the 1.0 calls (same state, any driver).
 * A bind whose layout comes in pNext (layout VK_NULL_HANDLE) cannot be replayed: counted, said in the restore line. */
static uint64_t untracked2;
static VKAPI_ATTR void VKAPI_CALL emu_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *i)
{
    if (i->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
        if (i->layout) track_sets(cb, i->layout, i->firstSet, i->descriptorSetCount, i->pDescriptorSets, i->dynamicOffsetCount, i->pDynamicOffsets);
        else __atomic_add_fetch(&untracked2, 1, __ATOMIC_RELAXED);
    }
    vkb_emu_real()->vkCmdBindDescriptorSets2(cb, i);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdPushConstants2(VkCommandBuffer cb, const VkPushConstantsInfo *i)
{
    if (i->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
        if (i->layout) track_push(cb, i->layout, i->stageFlags, i->offset, i->size, i->pValues);
        else __atomic_add_fetch(&untracked2, 1, __ATOMIC_RELAXED);
    }
    vkb_emu_real()->vkCmdPushConstants2(cb, i);
}

/* Compute push descriptors pushed WITHOUT a template are not tracked (templates are): counted here so a restore line can
 * say whether a game needs them tracked too (the converter's set 0 disturbs them). */
static uint64_t pushdesc_seen;
static VKAPI_ATTR void VKAPI_CALL emu_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set,
                                                          uint32_t n, const VkWriteDescriptorSet *w)
{
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
        get(vkb_emu_cur(), cb)->pushdesc++;
        __atomic_add_fetch(&pushdesc_seen, 1, __ATOMIC_RELAXED);
    }
    vkb_emu_real()->vkCmdPushDescriptorSet(cb, bp, layout, set, n, w);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdPushDescriptorSet2(VkCommandBuffer cb, const VkPushDescriptorSetInfo *i)
{
    if (i->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
        get(vkb_emu_cur(), cb)->pushdesc++;
        __atomic_add_fetch(&pushdesc_seen, 1, __ATOMIC_RELAXED);
    }
    vkb_emu_real()->vkCmdPushDescriptorSet2(cb, i);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate tmpl,
                                                                      VkPipelineLayout layout, uint32_t set, const void *data)
{
    /* Only the template's bind point decides; recording it for both costs nothing when replayed
     * into the same bind point it was made for. Sizes are unknown here: the bridge's raw template
     * path hands over the packed size (vkb_emu_push_size). */
    vkb_emu_device *e = vkb_emu_cur();
    size_t size = vkb_emu_push_size;
    cb_state *c = compute_kept(e) ? get(e, cb) : NULL;
    if (c && size && size < (1u << 20)) {
        if (c->npts == c->cappts) {
            c->cappts = c->cappts ? c->cappts * 2 : 4;
            c->pts = realloc(c->pts, c->cappts * sizeof(*c->pts));
        }
        push_tmpl *p = &c->pts[c->npts++];
        p->tmpl = tmpl;
        p->layout = layout;
        p->set = set;
        p->size = size;
        p->data = malloc(size);
        memcpy(p->data, data, size);
    }
    vkb_emu_real()->vkCmdPushDescriptorSetWithTemplate(cb, tmpl, layout, set, data);
}

static uint64_t restores_pushdesc;
/* Puts back what the app had bound for compute after an emulation recorded its own dispatch. */
void vkb_emu_restore_compute(vkb_emu_device *e, VkCommandBuffer cb)
{
    if (!compute_kept(e)) {
        /* An emulation recorded its own compute work, so a BC image exists: the shadow should have been armed by then */
        vkb_percall_read_off(e->dev, PC_CB_COMPUTE, "vkb_emu_restore_compute");
        return;
    }
    cb_state *c = get(e, cb);
    const vkb_dispatch *r = vkb_emu_real();
    if (c->compute_pipeline) r->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->compute_pipeline);
    for (uint32_t i = 0; i < c->nsets; i++) {
        bind_sets *b = &c->sets[i];
        r->vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->layout, b->first, b->count, b->sets, b->ndyn, b->dyn);
    }
    for (uint32_t i = 0; i < c->npts; i++) {
        push_tmpl *p = &c->pts[i];
        r->vkCmdPushDescriptorSetWithTemplate(cb, p->tmpl, p->layout, p->set, p->data);
    }
    for (uint32_t i = 0; i < c->npcs; i++) {
        push_consts *p = &c->pcs[i];
        r->vkCmdPushConstants(cb, p->layout, p->stages, p->offset, p->size, p->data + p->offset);
    }
    if (c->pushdesc) {
        uint64_t n = __atomic_add_fetch(&restores_pushdesc, 1, __ATOMIC_RELAXED);
        if ((n & (n - 1)) == 0)
            vkb_log(VKB_LOG_WARN, "compute state: %llu restore(s) in a command buffer with compute push descriptors pushed without a "
                    "template (not replayed; %llu such pushes so far; 2-form binds with the layout in pNext, not replayed: %llu)",
                    (unsigned long long)n, (unsigned long long)__atomic_load_n(&pushdesc_seen, __ATOMIC_RELAXED),
                    (unsigned long long)__atomic_load_n(&untracked2, __ATOMIC_RELAXED));
    }
}

void vkb_emu_cmdstate_install(vkb_srv_table *dev)
{
    vkb_emu_device *e = dev->emu;
    int records = vkb_percall_need(dev, PC_CB_RECORDS), compute = vkb_percall_need(dev, PC_CB_COMPUTE), gfx = vkb_percall_need(dev, PC_CB_GFX);
    dev->dt.vkBeginCommandBuffer = emu_BeginCommandBuffer; /* logs the first begins (device run 5); keeps records only if a reader exists */
    if (!records) return; /* nothing is kept per command buffer (server_percall.c) */
    cmdstate *s = calloc(1, sizeof(*s));
    pthread_mutex_init(&s->lock, NULL);
    s->gen = __atomic_add_fetch(&gen_base, 1ull << 32, __ATOMIC_RELAXED);
    s->compute_can = compute;
    s->cache = vkb_percall_gating_on(dev) || vkb_srvcall_on(dev); /* SRVCALL (server_srvcall.c): the per-thread cache without the gate */
    /* the compute shadow is kept from the start unless the gate waits for the first BC image */
    s->compute_on = compute && !vkb_percall_gating_on(dev);
    e->cmdstate = s;
    dev->dt.vkAllocateCommandBuffers = emu_AllocateCommandBuffers;
    dev->dt.vkFreeCommandBuffers = emu_FreeCommandBuffers;
    dev->dt.vkDestroyCommandPool = emu_DestroyCommandPool;
    if (dev->real.vkResetCommandBuffer) dev->dt.vkResetCommandBuffer = emu_ResetCommandBuffer;
    if (dev->real.vkResetCommandPool) dev->dt.vkResetCommandPool = emu_ResetCommandPool;
    if (compute || gfx) dev->dt.vkCmdBindPipeline = emu_CmdBindPipeline;
    if (!compute) return; /* per-call gating: no reader of the app's compute state on this device */
    dev->dt.vkCmdBindDescriptorSets = emu_CmdBindDescriptorSets;
    dev->dt.vkCmdPushConstants = emu_CmdPushConstants;
    if (dev->real.vkCmdPushDescriptorSetWithTemplate) dev->dt.vkCmdPushDescriptorSetWithTemplate = emu_CmdPushDescriptorSetWithTemplate;
    /* VKBRIDGE_CMDSTATE_2FORMS=0: the maintenance6 forms go to the driver untracked (as before; for A/B and tests) */
    const char *v = vkb_srv_env("VKBRIDGE_CMDSTATE_2FORMS");
    int on = !(v && v[0] == '0');
    static int told;
    if (dev->real.vkCmdBindDescriptorSets2 || dev->real.vkCmdPushConstants2) {
        if (on) {
            if (dev->real.vkCmdBindDescriptorSets2) dev->dt.vkCmdBindDescriptorSets2 = emu_CmdBindDescriptorSets2;
            if (dev->real.vkCmdPushConstants2) dev->dt.vkCmdPushConstants2 = emu_CmdPushConstants2;
        }
        if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
            vkb_log(VKB_LOG_INFO, on ? "compute state: vkCmdBindDescriptorSets2 / vkCmdPushConstants2 tracked (the driver has maintenance6; "
                                       "replayed after BC conversions; VKBRIDGE_CMDSTATE_2FORMS=0 to stop)"
                                     : "compute state: 2-forms not tracked (VKBRIDGE_CMDSTATE_2FORMS=0)");
    }
    if (dev->real.vkCmdPushDescriptorSet) dev->dt.vkCmdPushDescriptorSet = emu_CmdPushDescriptorSet;
    if (dev->real.vkCmdPushDescriptorSet2) dev->dt.vkCmdPushDescriptorSet2 = emu_CmdPushDescriptorSet2;
}

void vkb_emu_cmdstate_uninstall(vkb_srv_table *dev)
{
    cmdstate *s = dev->emu->cmdstate;
    if (!s) return;
    __atomic_add_fetch(&s->gen, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < CB_BUCKETS; i++) {
        while (s->b[i]) {
            cb_state *c = s->b[i];
            s->b[i] = c->next;
            destroy(dev->emu, c);
        }
    }
    pthread_mutex_destroy(&s->lock);
    free(s);
    dev->emu->cmdstate = NULL;
}
