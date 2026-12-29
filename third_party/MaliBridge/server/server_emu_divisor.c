/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Vertex attribute divisor (VK_EXT/KHR_vertex_attribute_divisor) on a GPU without it.
 *
 * A binding with divisor d != 1 fetches element firstInstance + i / d for instance i (d = 0: always
 * firstInstance). Emulated by giving such bindings a stride of 0 - every instance reads the same
 * element - and rebinding the buffer at that element before each draw. With d > 1 the draw is
 * split into runs of instances that share elements; each run keeps its own firstInstance, so
 * gl_InstanceIndex and every ordinary instance-rate attribute stay exactly as they were.
 * Indirect draws cannot be split on the CPU: divisor-0 bindings use element 0 there, d > 1 is
 * approximated the same way (logged once).
 */
#define _GNU_SOURCE
#include "server_emu.h"

#include <stdlib.h>
#include <string.h>

#define MAX_BIND 32

typedef struct div_info {
    uint32_t mask;                 /* bindings emulated */
    uint32_t divisor[MAX_BIND];
    uint32_t stride[MAX_BIND];     /* the app's stride (baked pipelines) */
    int dynamic_stride;            /* the pipeline takes strides at bind time */
    int dynamic_input;             /* the pipeline takes vertex input at record time */
    int split;                     /* some divisor > 1: draws are split */
    VkPipeline zero_base;          /* variant whose vertex shader reads BaseInstance as 0 */
    VkShaderModule zero_vs;        /* its vertex shader, between creation steps */
    uint32_t vs_stage;
    int refuse;                    /* cannot be drawn here: refused at its creation (vkb_emu_divisor_refused) */
} div_info;

/* A published record never changes and is never freed while the device lives (destroyed ones wait on s->retired until the
 * device ends): the lock-free readers and the command buffers' pipe_ref pointers rest on that. div_info must stay first. */
typedef struct pipe_rec {
    div_info info;
    struct pipe_rec *retired;
} pipe_rec;

#define DIV_PIPE_REF 1 /* tests/divlookup_unit.c reads pipe_ref when this is set */

typedef struct gfx_state {
    VkPipeline pipeline;           /* bound graphics pipeline */
    const div_info *pipe_ref;      /* the bound pipeline's record (immutable, see pipe_rec; NULL: none) */
    div_info dyn;                  /* from vkCmdSetVertexInputEXT */
    int use_dyn;
    VkBuffer buf[MAX_BIND];
    VkDeviceSize off[MAX_BIND], size[MAX_BIND], stride[MAX_BIND];
    uint32_t bound;                /* slots the app bound */
    uint32_t tampered;             /* slots we rebound */
} gfx_state;

/*
 * The per-pipeline record table (DIVLOOKUP, 11-26). Every graphics vkCmdBindPipeline looked the pipeline up under a mutex in a
 * 256-bucket chain (vkd3d gives every pipeline dynamic vertex strides, so every one has a record: ER's ~9000 pipelines = chains of
 * ~35 cold nodes, 2 us of the 2.8 us a bind cost through the layers on the host bench) and copied the 296-byte record into the
 * command buffer, after the unlock - a pipeline destroyed meanwhile freed the record under the copy. Now: an open-addressed table (at
 * most half full, linear probing) read with acquire loads and no lock: one 16-byte slot, which holds the pipeline handle and a
 * record word. A word is 0 (no record), an odd tag for the common record that is only "dynamic stride / dynamic input" (no
 * allocation, a static record), or a pointer to an immutable pipe_rec. Slots are never reused for another handle: a destroyed
 * pipeline's slot keeps the handle and gets word 0 (the same handle made again fills it again). Writers (create, destroy, alias,
 * forget: the pipeline create / destroy path) still take s->lock. The table grows, or is rebuilt without its dead keys, by building
 * a new one and publishing it. A replaced table is freed once no reader can hold it: readers count themselves in and out of a
 * per-thread-group counter around the probe (find_pipe), and after a publish the writer frees the replaced tables when every counter
 * reads 0 (a reader that starts later loads the new table); it tries again at each later write and at device end, so the replaced
 * tables kept are the ones a probe was running in at that instant, a handful at most, not one per rebuild. Destroyed pipelines'
 * records still wait on a list until the device ends (a command buffer holds a pointer to one): 312 bytes for each destroyed pipeline
 * that had emulated bindings; the common record is static.
 * Slot order: the word is stored before the handle (a new slot), so a reader that sees the handle sees its word.
 */
typedef struct dslot {
    uint64_t key;  /* VkPipeline, 0: empty */
    uint64_t val;  /* 0 none, odd: compact (1 | flags << 1), else pipe_rec * */
} dslot;

typedef struct dtab {
    unsigned shift;       /* 64 - log2(slots) */
    unsigned mask;        /* slots - 1 */
    struct dtab *retired; /* older tables (device end) */
    dslot s[];
} dtab;

#define DR_SHARDS 16
typedef struct dreader {
    int n; /* atomic: probes running in this group */
    char pad[60];
} dreader;

typedef struct div_state {
    pthread_mutex_t lock;
    dtab *tab;            /* atomic: the current table */
    unsigned used;        /* keys in the table, dead ones too (lock) */
    unsigned live;        /* keys with a record (lock) */
    dtab *old_tabs;       /* replaced tables not yet freed (lock) */
    dreader rd[DR_SHARDS];
    pipe_rec *retired;    /* destroyed or replaced records (lock) */
    int fast;             /* VKBRIDGE_BIND_FASTPATH=1 at install */
    int div_live;         /* atomic: a record with emulated bindings or dynamic vertex input exists (sticky) */
    uint64_t skipped;     /* atomic: binds skipped by the fast path, for its count lines */
} div_state;

/*
 * VKBRIDGE_BIND_FASTPATH=1 (Elden Ring piece 5, 11-21, default off until measured on a device): while no pipeline of the device has
 * emulated bindings or dynamic vertex input (div_live 0: no slot is ever rebound, no draw split), graphics binds and draws skip all of
 * it; vertex buffer binds are still recorded, so a pipeline with emulated bindings made later finds them.
 * Read once per device (its install); 'divisor emulation: bind fast path' says it, and the first record that turns it off.
 */
static div_state *dstate(vkb_emu_device *e) { return e->divisor; }

#define DT_MIN 1024u

/* the common record: only the two dynamic flags set (every ER pipeline); static, never allocated */
static const div_info zero_rec;
static const div_info compact_rec[4] = {
    {0},
    {.dynamic_stride = 1},
    {.dynamic_input = 1},
    {.dynamic_stride = 1, .dynamic_input = 1},
};

static inline unsigned slot_of(const dtab *t, uint64_t k)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    return (unsigned)(k >> t->shift);
}

static inline const div_info *word_info(uint64_t v)
{
    if (!v) return NULL;
    if (v & 1) return &compact_rec[v >> 1];
    return &((const pipe_rec *)(uintptr_t)v)->info;
}

/* 1: nothing of this device needs the draw-time emulation now (fast path on and no live record) */
static inline int div_idle(const div_state *s)
{
    return s && s->fast && !__atomic_load_n(&s->div_live, __ATOMIC_ACQUIRE);
}

/* No lock. The record stays valid for the device's life. */
static const div_info *find_pipe(vkb_emu_device *e, VkPipeline p)
{
    div_state *s = dstate(e);
    static __thread int shard = -1;
    static int next_shard;
    if (shard < 0) shard = __atomic_fetch_add(&next_shard, 1, __ATOMIC_RELAXED) % DR_SHARDS;
    int *cnt = &s->rd[shard].n;
    __atomic_add_fetch(cnt, 1, __ATOMIC_SEQ_CST); /* in before the table is read: see free_old_tabs */
    const dtab *t = __atomic_load_n(&s->tab, __ATOMIC_SEQ_CST);
    uint64_t k = (uint64_t)(uintptr_t)p;
    const div_info *r = NULL;
    for (unsigned i = slot_of(t, k);; i = (i + 1) & t->mask) {
        uint64_t key = __atomic_load_n(&t->s[i].key, __ATOMIC_ACQUIRE);
        if (!key) break;
        if (key == k) {
            r = word_info(__atomic_load_n(&t->s[i].val, __ATOMIC_ACQUIRE));
            break;
        }
    }
    __atomic_sub_fetch(cnt, 1, __ATOMIC_RELEASE);
    return r;
}

static dtab *dtab_new(unsigned slots)
{
    dtab *t = calloc(1, sizeof(*t) + slots * sizeof(dslot));
    unsigned lg = 0;
    while ((1u << lg) < slots) lg++;
    t->shift = 64 - lg;
    t->mask = slots - 1;
    return t;
}

/* lock held, after a publish: frees the replaced tables when no probe is running. A probe counts itself in (seq_cst) before it loads
 * the table, the writer published the new table (seq_cst) before it reads the counters: a probe that comes in after the counter
 * was read as 0 loads the new table, and one that was in when it was read shows. A busy moment frees nothing; the tables wait for
 * the next write. */
static void free_old_tabs(div_state *s)
{
    if (!s->old_tabs) return;
    for (unsigned i = 0; i < DR_SHARDS; i++)
        if (__atomic_load_n(&s->rd[i].n, __ATOMIC_SEQ_CST)) return;
    while (s->old_tabs) {
        dtab *o = s->old_tabs;
        s->old_tabs = o->retired;
        free(o);
    }
}

/* lock held: the slot of key k (inserted empty when missing) */
static dslot *slot_for(div_state *s, uint64_t k)
{
    dtab *t = s->tab;
    if ((s->used + 1) * 2 > t->mask + 1) {
        /* grow (or rebuild without the dead keys) into a new table, published whole */
        unsigned want = DT_MIN;
        while (want < (s->live + 1) * 4) want <<= 1;
        dtab *n = dtab_new(want);
        for (unsigned i = 0; i <= t->mask; i++)
            if (t->s[i].key && t->s[i].val) {
                unsigned j = slot_of(n, t->s[i].key);
                while (n->s[j].key) j = (j + 1) & n->mask;
                n->s[j] = t->s[i];
            }
        s->used = s->live;
        t->retired = s->old_tabs;
        s->old_tabs = t;
        __atomic_store_n(&s->tab, n, __ATOMIC_SEQ_CST);
        t = n;
        free_old_tabs(s);
    }
    unsigned i = slot_of(t, k);
    while (t->s[i].key && t->s[i].key != k) i = (i + 1) & t->mask;
    if (!t->s[i].key) s->used++;
    return &t->s[i];
}

static void retire_word(div_state *s, uint64_t old)
{
    if (!old || (old & 1)) return;
    pipe_rec *r = (pipe_rec *)(uintptr_t)old;
    r->retired = s->retired;
    s->retired = r;
}

static void store_pipe(vkb_emu_device *e, VkPipeline p, const div_info *info)
{
    div_state *s = dstate(e);
    uint64_t v;
    pipe_rec *r = NULL;
    div_info c = {0};
    c.dynamic_stride = info->dynamic_stride;
    c.dynamic_input = info->dynamic_input;
    if (!memcmp(&c, info, sizeof(c))) {
        v = 1 | ((uint64_t)(info->dynamic_stride | (info->dynamic_input << 1)) << 1);
    } else {
        r = calloc(1, sizeof(*r));
        r->info = *info;
        v = (uint64_t)(uintptr_t)r;
    }
    if (s->fast && (info->mask || info->dynamic_input) && !__atomic_exchange_n(&s->div_live, 1, __ATOMIC_ACQ_REL))
        VKB_INFO("divisor emulation: bind fast path off from now on this device: pipeline %p has %s (bindings 0x%x); %llu binds skipped "
                 "before", (void *)p, info->mask ? "emulated divisor bindings" : "dynamic vertex input", info->mask,
                 (unsigned long long)__atomic_load_n(&s->skipped, __ATOMIC_RELAXED));
    pthread_mutex_lock(&s->lock);
    free_old_tabs(s); /* an earlier busy moment left tables */
    dslot *sl = slot_for(s, (uint64_t)(uintptr_t)p);
    uint64_t old = sl->val;
    s->live += !old;
    retire_word(s, old);
    __atomic_store_n(&sl->val, v, __ATOMIC_RELEASE);
    __atomic_store_n(&sl->key, (uint64_t)(uintptr_t)p, __ATOMIC_RELEASE); /* after the word: a new slot is complete when its handle shows */
    pthread_mutex_unlock(&s->lock);
}

static void drop_pipe(vkb_emu_device *e, VkPipeline p)
{
    div_state *s = dstate(e);
    VkPipeline zb = VK_NULL_HANDLE;
    pthread_mutex_lock(&s->lock);
    dtab *t = s->tab;
    uint64_t k = (uint64_t)(uintptr_t)p;
    for (unsigned i = slot_of(t, k);; i = (i + 1) & t->mask) {
        if (!t->s[i].key) break;
        if (t->s[i].key != k) continue;
        uint64_t old = t->s[i].val;
        if (old) {
            const div_info *in = word_info(old);
            zb = in->zero_base;
            s->live--;
            __atomic_store_n(&t->s[i].val, 0, __ATOMIC_RELEASE);
            retire_word(s, old);
        }
        break;
    }
    pthread_mutex_unlock(&s->lock);
    if (zb) e->dev->real.vkDestroyPipeline(e->dev->device, zb, NULL);
}

/* ------------------------------------------------------------------ pipelines */

static int has_dynamic(const VkGraphicsPipelineCreateInfo *ci, VkDynamicState d)
{
    if (!ci->pDynamicState) return 0;
    for (uint32_t i = 0; i < ci->pDynamicState->dynamicStateCount; i++)
        if (ci->pDynamicState->pDynamicStates[i] == d) return 1;
    return 0;
}

/* Strips the divisor state of one create info; returns what the pipeline needs at draw time. */
void vkb_emu_divisor_pipeline(vkb_emu_device *e, VkDevice device, VkGraphicsPipelineCreateInfo *ci, div_info *out)
{
    memset(out, 0, sizeof(*out));
    if (!(e->flags & VKB_EMU_DIVISOR)) return;
    out->dynamic_stride = has_dynamic(ci, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE);
    out->dynamic_input = has_dynamic(ci, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT);
    /* Strides taken at bind or record time are rebound with the driver's vkCmdBindVertexBuffers2 (prepare()).
     * A driver without it (Vulkan 1.1, no VK_EXT_extended_dynamic_state: Mali r18-r40) cannot draw such a
     * pipeline through this emulation, and the call through the missing entry point ended the server at
     * pc 0 (host, the common Mali profile; a client using dynamic strides there is wrong, but must not take
     * the other programs down): the pipeline is refused instead (capability check, server_guard.c). */
    if ((out->dynamic_stride || out->dynamic_input) && !vkb_emu_real()->vkCmdBindVertexBuffers2) {
        out->refuse = 1;
        static int told;
        if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 8)
            VKB_ERR("divisor emulation: a pipeline with %s on a driver without vkCmdBindVertexBuffers2 (no extended dynamic state): "
                    "the emulation cannot rebind its strides - refused (VK_ERROR_INITIALIZATION_FAILED)",
                    out->dynamic_stride ? "dynamic vertex strides" : "dynamic vertex input");
        return;
    }
    /* Pieces linked from libraries bring their own records. */
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if (b->sType != VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) continue;
        const VkPipelineLibraryCreateInfoKHR *l = (const void *)b;
        for (uint32_t i = 0; i < l->libraryCount; i++) {
            const div_info *li = find_pipe(e, l->pLibraries[i]);
            if (!li || !li->mask) continue;
            for (uint32_t k = 0; k < MAX_BIND; k++)
                if (li->mask & (1u << k)) {
                    out->mask |= 1u << k;
                    out->divisor[k] = li->divisor[k];
                    out->stride[k] = li->stride[k];
                    if (li->divisor[k] > 1) out->split = 1;
                }
        }
    }
    VkPipelineVertexInputStateCreateInfo *vi = (VkPipelineVertexInputStateCreateInfo *)ci->pVertexInputState;
    if (!vi || out->dynamic_input) return;
    VkPipelineVertexInputDivisorStateCreateInfo *d =
        vkb_emu_chain_take(vi, VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO);
    if (!d) return;
    VkVertexInputBindingDescription *bd = (VkVertexInputBindingDescription *)vi->pVertexBindingDescriptions;
    for (uint32_t i = 0; i < d->vertexBindingDivisorCount; i++) {
        uint32_t b = d->pVertexBindingDivisors[i].binding, div = d->pVertexBindingDivisors[i].divisor;
        if (div == 1 || b >= MAX_BIND) continue;
        for (uint32_t k = 0; k < vi->vertexBindingDescriptionCount; k++) {
            if (bd[k].binding != b) continue;
            out->mask |= 1u << b;
            out->divisor[b] = div;
            out->stride[b] = bd[k].stride;
            if (div > 1) out->split = 1;
            bd[k].stride = 0;
        }
    }
    /* The vertex shader's SPIR-V is still at hand here (it may be inline). */
    if (out->split && ci->pStages) {
        for (uint32_t st = 0; st < ci->stageCount; st++) {
            if (ci->pStages[st].stage != VK_SHADER_STAGE_VERTEX_BIT) continue;
            out->zero_vs = vkb_emu_shader_zero_base_instance(e, device, &ci->pStages[st]);
            out->vs_stage = st;
        }
    }
}

int vkb_emu_divisor_variant(const div_info *info)
{
    return info->zero_vs != VK_NULL_HANDLE;
}

void vkb_emu_divisor_created(vkb_emu_device *e, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci,
                             VkPipeline p, div_info *info)
{
    if (!(e->flags & VKB_EMU_DIVISOR)) return;
    if (!p) {
        if (info->zero_vs) vkb_emu_real()->vkDestroyShaderModule(device, info->zero_vs, NULL);
        return;
    }
    if (info->zero_vs) {
        /* Split draws move BaseInstance: a variant that reads it as 0 serves the usual
         * firstInstance = 0 draws exactly. */
        VkPipelineShaderStageCreateInfo *st = malloc(ci->stageCount * sizeof(*st));
        memcpy(st, ci->pStages, ci->stageCount * sizeof(*st));
        st[info->vs_stage].module = info->zero_vs;
        st[info->vs_stage].pNext = NULL;
        VkGraphicsPipelineCreateInfo v = *ci;
        v.pStages = st;
        if (vkb_emu_real()->vkCreateGraphicsPipelines(device, cache, 1, &v, NULL, &info->zero_base) != VK_SUCCESS)
            info->zero_base = VK_NULL_HANDLE;
        vkb_emu_real()->vkDestroyShaderModule(device, info->zero_vs, NULL);
        info->zero_vs = VK_NULL_HANDLE;
        free(st);
    }
    if (info->mask || info->dynamic_input || info->dynamic_stride) store_pipe(e, p, info);
    if (info->mask)
        VKB_DBG("divisor: pipeline %p emulates bindings 0x%x (dynamic stride %d, dynamic input %d, split %d, variant %p)", (void *)p,
                info->mask, info->dynamic_stride, info->dynamic_input, info->split, (void *)info->zero_base);
}

/* Another pipeline drawn in place of `app` with the same vertex input (the first pass of a
 * dual-source draw, server_emu_dualsrc.c): it takes app's bindings. Its own BaseInstance-as-0
 * variant is not built: a split draw with it bound counts instances from each run's firstInstance. */
void vkb_emu_divisor_alias(vkb_emu_device *e, VkPipeline variant, VkPipeline app)
{
    if (!dstate(e) || !variant) return;
    const div_info *i = find_pipe(e, app);
    if (!i) return;
    div_info copy = *i;
    copy.zero_base = VK_NULL_HANDLE;
    copy.zero_vs = VK_NULL_HANDLE;
    store_pipe(e, variant, &copy);
}

void vkb_emu_divisor_forget(vkb_emu_device *e, VkPipeline variant)
{
    if (dstate(e) && variant) drop_pipe(e, variant);
}

size_t vkb_emu_divisor_info_size(void) { return sizeof(div_info); }
int vkb_emu_divisor_refused(const div_info *info) { return info->refuse; }

static VKAPI_ATTR void VKAPI_CALL emu_DestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks *pAllocator)
{
    if (p) drop_pipe(vkb_emu_cur(), p);
    vkb_emu_real()->vkDestroyPipeline(device, p, pAllocator);
}

/* ------------------------------------------------------------------ command buffers */

static gfx_state *gfx(vkb_emu_device *e, VkCommandBuffer cb) { return vkb_emu_cb_gfx(e, cb, sizeof(gfx_state)); }

void vkb_emu_gfx_reset(void *g)
{
    if (g) memset(g, 0, sizeof(gfx_state));
}

void vkb_emu_gfx_free(void *g) { free(g); }

void vkb_emu_gfx_bind_pipeline(vkb_emu_device *e, VkCommandBuffer cb, VkPipeline p)
{
    if (!(e->flags & VKB_EMU_DIVISOR)) return;
    div_state *s = dstate(e);
    if (div_idle(s)) {
        uint64_t k = __atomic_add_fetch(&s->skipped, 1, __ATOMIC_RELAXED);
        if (k == 1 || k == 100000 || k == 10000000)
            VKB_INFO("divisor emulation: bind fast path (VKBRIDGE_BIND_FASTPATH=1): %llu graphics binds skipped (no pipeline with an emulated "
                     "divisor yet)", (unsigned long long)k);
        return;
    }
    gfx_state *g = gfx(e, cb);
    g->pipeline = p;
    const div_info *i = find_pipe(e, p);
    g->pipe_ref = i;
    g->use_dyn = i ? i->dynamic_input : 0;
}

static void record_bind(gfx_state *g, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o, const VkDeviceSize *s,
                        const VkDeviceSize *st)
{
    for (uint32_t i = 0; i < n && first + i < MAX_BIND; i++) {
        uint32_t k = first + i;
        g->buf[k] = b[i];
        g->off[k] = o[i];
        g->size[k] = s ? s[i] : VK_WHOLE_SIZE;
        if (st) g->stride[k] = st[i];
        g->bound |= 1u << k;
        g->tampered &= ~(1u << k);
    }
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b,
                                                          const VkDeviceSize *o)
{
    vkb_emu_device *e = vkb_emu_cur();
    record_bind(gfx(e, cb), first, n, b, o, NULL, NULL);
    vkb_emu_real()->vkCmdBindVertexBuffers(cb, first, n, b, o);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b,
                                                           const VkDeviceSize *o, const VkDeviceSize *s, const VkDeviceSize *st)
{
    vkb_emu_device *e = vkb_emu_cur();
    vkb_emu_vb_sizes_resolve(e, n, b, o, s); /* this wrapper takes maintenance5's place in the table */
    record_bind(gfx(e, cb), first, n, b, o, s, st);
    vkb_emu_real()->vkCmdBindVertexBuffers2(cb, first, n, b, o, s, st);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdSetVertexInputEXT(VkCommandBuffer cb, uint32_t nb, const VkVertexInputBindingDescription2EXT *bd,
                                                          uint32_t na, const VkVertexInputAttributeDescription2EXT *ad)
{
    vkb_emu_device *e = vkb_emu_cur();
    gfx_state *g = gfx(e, cb);
    memset(&g->dyn, 0, sizeof(g->dyn));
    g->dyn.dynamic_stride = 1;
    g->dyn.dynamic_input = 1;
    VkVertexInputBindingDescription2EXT *w = (VkVertexInputBindingDescription2EXT *)bd;
    for (uint32_t i = 0; i < nb; i++) {
        uint32_t b = w[i].binding;
        if (w[i].inputRate != VK_VERTEX_INPUT_RATE_INSTANCE || w[i].divisor == 1 || b >= MAX_BIND) continue;
        g->dyn.mask |= 1u << b;
        g->dyn.divisor[b] = w[i].divisor;
        g->dyn.stride[b] = w[i].stride;
        g->stride[b] = w[i].stride;
        w[i].stride = 0;
        w[i].divisor = 1;
    }
    vkb_emu_real()->vkCmdSetVertexInputEXT(cb, nb, bd, na, ad);
}

/* Rebinds the emulated bindings for instances starting at `inst` (relative to the draw), and puts
 * back any slot we changed that the current pipeline does not emulate. */
static void prepare(vkb_emu_device *e, VkCommandBuffer cb, gfx_state *g, const div_info *di, uint32_t first_instance, uint32_t inst)
{
    const vkb_dispatch *r = vkb_emu_real();
    if ((di->dynamic_stride || di->dynamic_input) && !r->vkCmdBindVertexBuffers2) {
        /* refused at creation (vkb_emu_divisor_pipeline); never through a missing entry point */
        VKB_ONCE(VKB_LOG_ERROR, "divisor emulation: dynamic strides without the driver's vkCmdBindVertexBuffers2; the rebind is left out (logged once)");
        return;
    }
    for (uint32_t k = 0; k < MAX_BIND; k++) {
        uint32_t bit = 1u << k;
        if (!(g->bound & bit)) continue;
        if (di->mask & bit) {
            uint32_t d = di->divisor[k];
            VkDeviceSize stride = di->dynamic_input ? g->dyn.stride[k] : (di->dynamic_stride ? g->stride[k] : di->stride[k]);
            VkDeviceSize elem = (VkDeviceSize)first_instance + (d ? inst / d : 0);
            VkDeviceSize off = g->off[k] + elem * stride;
            if (di->dynamic_stride || di->dynamic_input) {
                VkDeviceSize size = g->size[k] == VK_WHOLE_SIZE ? VK_WHOLE_SIZE : (g->size[k] > elem * stride ? g->size[k] - elem * stride : 0);
                VkDeviceSize zero = 0;
                r->vkCmdBindVertexBuffers2(cb, k, 1, &g->buf[k], &off, size == VK_WHOLE_SIZE ? NULL : &size, &zero);
            } else {
                r->vkCmdBindVertexBuffers(cb, k, 1, &g->buf[k], &off);
            }
            g->tampered |= bit;
        } else if (g->tampered & bit) {
            if (di->dynamic_stride) {
                VkDeviceSize size = g->size[k];
                r->vkCmdBindVertexBuffers2(cb, k, 1, &g->buf[k], &g->off[k], size == VK_WHOLE_SIZE ? NULL : &size, &g->stride[k]);
            } else {
                r->vkCmdBindVertexBuffers(cb, k, 1, &g->buf[k], &g->off[k]);
            }
            g->tampered &= ~bit;
        }
    }
    (void)e;
}

static const div_info *active(gfx_state *g)
{
    return g->use_dyn ? &g->dyn : (g->pipe_ref ? g->pipe_ref : &zero_rec);
}

/* The next instance where some emulated binding moves to its next element. */
static uint32_t next_boundary(const div_info *di, uint32_t i, uint32_t count)
{
    uint32_t next = count;
    for (uint32_t k = 0; k < MAX_BIND; k++) {
        if (!(di->mask & (1u << k)) || di->divisor[k] <= 1) continue;
        uint32_t d = di->divisor[k], nb = (i / d + 1) * d;
        if (nb < next) next = nb;
    }
    return next;
}

/* A split draw binds the BaseInstance-as-0 variant when that keeps it exact. */
static int split_begin(vkb_emu_device *e, VkCommandBuffer cb, gfx_state *g, const div_info *di, uint32_t fi, uint32_t ic)
{
    (void)e;
    if (!di->split || next_boundary(di, 0, ic) >= ic) return 0;
    if (fi == 0 && di->zero_base) {
        vkb_emu_real()->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, di->zero_base);
        return 1;
    }
    if (fi != 0) VKB_ONCE(VKB_LOG_WARN, "divisor emulation: a split draw with firstInstance > 0 may see SV_InstanceID offset (logged once)");
    (void)g;
    return 0;
}

static void split_end(VkCommandBuffer cb, gfx_state *g, int variant)
{
    if (variant) vkb_emu_real()->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g->pipeline);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    vkb_emu_device *e = vkb_emu_cur();
    if (div_idle(dstate(e))) {
        vkb_emu_real()->vkCmdDraw(cb, vc, ic, fv, fi);
        return;
    }
    gfx_state *g = gfx(e, cb);
    const div_info *di = active(g);
    if (!di->mask && !g->tampered) {
        vkb_emu_real()->vkCmdDraw(cb, vc, ic, fv, fi);
        return;
    }
    VKB_DBG("divisor: draw %u instances from %u, bindings 0x%x (dyn %d), bound 0x%x", ic, fi, di->mask, g->use_dyn, g->bound);
    int variant = split_begin(e, cb, g, di, fi, ic);
    for (uint32_t i = 0; i < ic || (ic == 0 && i == 0);) {
        uint32_t end = next_boundary(di, i, ic);
        prepare(e, cb, g, di, fi, i);
        if (ic) vkb_emu_real()->vkCmdDraw(cb, vc, end - i, fv, fi + i);
        if (!ic) break;
        i = end;
    }
    split_end(cb, g, variant);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdDrawIndexed(VkCommandBuffer cb, uint32_t xc, uint32_t ic, uint32_t fx, int32_t vo, uint32_t fi)
{
    vkb_emu_device *e = vkb_emu_cur();
    if (div_idle(dstate(e))) {
        vkb_emu_real()->vkCmdDrawIndexed(cb, xc, ic, fx, vo, fi);
        return;
    }
    gfx_state *g = gfx(e, cb);
    const div_info *di = active(g);
    if (!di->mask && !g->tampered) {
        vkb_emu_real()->vkCmdDrawIndexed(cb, xc, ic, fx, vo, fi);
        return;
    }
    int variant = split_begin(e, cb, g, di, fi, ic);
    for (uint32_t i = 0; i < ic || (ic == 0 && i == 0);) {
        uint32_t end = next_boundary(di, i, ic);
        prepare(e, cb, g, di, fi, i);
        if (ic) vkb_emu_real()->vkCmdDrawIndexed(cb, xc, end - i, fx, vo, fi + i);
        if (!ic) break;
        i = end;
    }
    split_end(cb, g, variant);
}

static void indirect_prepare(vkb_emu_device *e, VkCommandBuffer cb)
{
    if (div_idle(dstate(e))) return;
    gfx_state *g = gfx(e, cb);
    const div_info *di = active(g);
    if (!di->mask && !g->tampered) return;
    for (uint32_t k = 0; k < MAX_BIND; k++)
        if ((di->mask & (1u << k)) && di->divisor[k] > 1)
            VKB_ONCE(VKB_LOG_WARN, "divisor emulation: an indirect draw with an instance divisor > 1 is approximated (logged once)");
    prepare(e, cb, g, di, 0, 0);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    indirect_prepare(vkb_emu_cur(), cb);
    vkb_emu_real()->vkCmdDrawIndirect(cb, b, o, n, s);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    indirect_prepare(vkb_emu_cur(), cb);
    vkb_emu_real()->vkCmdDrawIndexedIndirect(cb, b, o, n, s);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co,
                                                          uint32_t max, uint32_t s)
{
    indirect_prepare(vkb_emu_cur(), cb);
    vkb_emu_real()->vkCmdDrawIndirectCount(cb, b, o, cbuf, co, max, s);
}

static VKAPI_ATTR void VKAPI_CALL emu_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                                 VkDeviceSize co, uint32_t max, uint32_t s)
{
    indirect_prepare(vkb_emu_cur(), cb);
    vkb_emu_real()->vkCmdDrawIndexedIndirectCount(cb, b, o, cbuf, co, max, s);
}

void vkb_emu_divisor_install(vkb_srv_table *dev)
{
    vkb_emu_device *e = dev->emu;
    if (!(e->flags & VKB_EMU_DIVISOR)) return;
    const char *fe = vkb_srv_env("VKBRIDGE_BIND_FASTPATH");
    int fast = fe && atoi(fe) > 0;
    div_state *s = calloc(1, sizeof(*s));
    pthread_mutex_init(&s->lock, NULL);
    s->fast = fast;
    s->tab = dtab_new(DT_MIN);
    e->divisor = s;
    if (fast) VKB_INFO("divisor emulation: bind fast path on (VKBRIDGE_BIND_FASTPATH=1): binds and draws skip the emulation until a pipeline "
                       "needs it; lock-free record table");
    vkb_dispatch *dt = &dev->dt;
    dt->vkDestroyPipeline = emu_DestroyPipeline;
    dt->vkCmdBindVertexBuffers = emu_CmdBindVertexBuffers;
    if (dev->real.vkCmdBindVertexBuffers2) dt->vkCmdBindVertexBuffers2 = emu_CmdBindVertexBuffers2;
    if (dev->real.vkCmdSetVertexInputEXT) dt->vkCmdSetVertexInputEXT = emu_CmdSetVertexInputEXT;
    dt->vkCmdDraw = emu_CmdDraw;
    dt->vkCmdDrawIndexed = emu_CmdDrawIndexed;
    dt->vkCmdDrawIndirect = emu_CmdDrawIndirect;
    dt->vkCmdDrawIndexedIndirect = emu_CmdDrawIndexedIndirect;
    if (dev->real.vkCmdDrawIndirectCount) dt->vkCmdDrawIndirectCount = emu_CmdDrawIndirectCount;
    if (dev->real.vkCmdDrawIndexedIndirectCount) dt->vkCmdDrawIndexedIndirectCount = emu_CmdDrawIndexedIndirectCount;
}

void vkb_emu_divisor_uninstall(vkb_srv_table *dev)
{
    div_state *s = dev->emu->divisor;
    if (!s) return;
    dtab *t = s->tab;
    for (unsigned i = 0; i <= t->mask; i++)
        if (t->s[i].val && !(t->s[i].val & 1)) free((void *)(uintptr_t)t->s[i].val);
    unsigned nret = 0;
    while (s->retired) {
        pipe_rec *r = s->retired;
        s->retired = r->retired;
        free(r);
        nret++;
    }
    VKB_DBG("divisor: record table %u slots, %u records, %u destroyed records freed with the device", t->mask + 1, s->live, nret);
    free(t);
    while (s->old_tabs) {
        dtab *o = s->old_tabs;
        s->old_tabs = o->retired;
        free(o);
    }
    pthread_mutex_destroy(&s->lock);
    free(s);
    dev->emu->divisor = NULL;
}
