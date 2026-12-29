/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * layer8: layered renderings of more than 8 layers drawn as 8-layer parts, for Arm's driver.
 *
 * What was shown (driver direct, no bridge; Mali-G720 r44p1 and Mali-G925 r49p1, every run the same, lavapipe
 * right): a draw whose shader writes Layer >= 8 into a rendering of more than 8 layers draws nothing there - instanced or one draw per
 * layer, a 2D-array image or a 3D image's slices; layers 0..7 are right, and a rendering of at most 8 layers is right whatever its
 * base layer (12 renderings of 8-layer views cover all 96). maxFramebufferLayers is 256 and maxMultiviewViewCount 8 on both.
 * Silent Hill 2 draws its 27x15x96 volumetric fog grid that way (221 vertex shaders write Layer from the instance).
 *
 * The fix, outermost on a device (the client's handles, as in the command streams):
 *   the command stream   (server_conn.c) a vkCmdBeginRendering of N > 8 layers, not suspending or resuming, whose draws bind a pipeline
 *                        that writes Layer, with no query, timestamp, transform feedback or secondary command buffer inside, is run
 *                        ceil(N / 8) times: part K over the layers 8K..8K+7. Before part K > 0 the state the rendering began with is
 *                        set again (every bind, push constant and vkCmdSet* of the stream before the rendering, in order).
 *   vkCmdBeginRendering  in part K: each attachment's view (and resolve view) is a view of its layers 8K.. (made once, kept with the
 *                        app's view), the layer count that part's.
 *   vkCmdBindPipeline    in part K a pipeline that writes Layer is drawn by its variant K (spirv_layer8.c: Layer - 8K, primitives of
 *                        other layers clipped away; a fragment shader reading Layer gets 8K added back), made at its first use from
 *                        the kept create info; after the part the app's pipeline is bound again.
 *   vkCmdClearAttachments  rects cut to the part's layers and moved down by 8K.
 * Draws with a pipeline that does not write Layer draw into layer 0 in part 0 only (their primitives' Layer is 0: the variant
 * machinery is not needed, the other parts' views do not hold layer 0)... except that such draws are drawn again in every part: they
 * write layer 0 of part K's view = layer 8K. So a rendering with such draws is NOT split (counted, logged once).
 * VKBRIDGE_LAYER8=1 on (a preset key), 0 / unset off. VKBRIDGE_LAYER8_IMITATE=1 (host tests): Arm's drop imitated where the fix does
 * not split: inside a rendering of more than 8 layers a Layer-writing pipeline is drawn by its variant 0 (layers 8+ dropped).
 * Our own code from the Vulkan and SPIR-V specifications.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"
#include "spirv_layer8.h"
#include "vkb_gen.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NV 32 /* parts: up to 256 layers */

__thread int vkb_layer8_chunk = -1;
int vkb_layer8_live[VKB_MAX_TABLES];

typedef struct l8_pipe {
    VkPipeline app;
    VkDevice dev;
    vkb_enc ci;       /* the create info, encoded */
    VkPipeline var[NV];
    uint8_t failed[NV];
    struct l8_pipe *next;
} l8_pipe;

typedef struct l8_img {
    VkImage h;
    uint32_t layers, depth, type;
    struct l8_img *next;
} l8_img;

typedef struct l8_view {
    VkImageView h;
    VkDevice dev;
    VkImageViewCreateInfo ci; /* pNext dropped; range count resolved */
    VkImageView part[NV];
    struct l8_view *next;
} l8_view;

typedef struct l8_cb {
    VkCommandBuffer cb;
    uint32_t dev;
    VkPipeline bound; /* the app's graphics pipeline bound last */
    int mode;         /* 0, 1 a part (k), 2 the imitation */
    int k, var_bound;
    struct l8_cb *next;
} l8_cb;

typedef struct l8_mod {
    VkShaderModule m;
    uint32_t dev;
    vkb_code *code;
    int kind;
    struct l8_mod *next;
} l8_mod;

typedef struct l8_dev {
    vkb_srv_table *t;
    int on, imitate;
    PFN_vkCreateGraphicsPipelines cgp;
    PFN_vkDestroyPipeline dp;
    PFN_vkCreateShaderModule csm;
    PFN_vkDestroyShaderModule dsm;
    PFN_vkCreateImage cimg;
    PFN_vkDestroyImage dimg;
    PFN_vkCreateImageView civ;
    PFN_vkDestroyImageView div;
    PFN_vkBeginCommandBuffer begin;
    PFN_vkCmdBeginRendering br;
    PFN_vkCmdEndRendering er;
    PFN_vkCmdBindPipeline bind;
    PFN_vkCmdClearAttachments clear;
    PFN_vkFreeCommandBuffers free_cbs;
    uint64_t pipes, variants, var_failed, split, parts, not_split, imitated, unsuspended, gs_left;
    int said_split, said_not, said_fail, said_sr;
} l8_dev;

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static l8_dev *devs[VKB_MAX_TABLES];
#define HB 1024
static l8_pipe *pipes[HB];
static l8_img *imgs[HB];
static l8_view *views[HB];
#define CBB 4096
static l8_cb *cbs[CBB];
#define MB 4096
static l8_mod *mods[MB];

static unsigned hk(uint64_t k, unsigned n)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (unsigned)k & (n - 1);
}

static l8_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < VKB_MAX_TABLES ? devs[t->id] : NULL;
}

/* under lk */
static l8_pipe *pipe_find(VkPipeline p)
{
    for (l8_pipe *r = pipes[hk((uint64_t)(uintptr_t)p, HB)]; r; r = r->next)
        if (r->app == p) return r;
    return NULL;
}

static l8_cb *cb_get(VkCommandBuffer c, uint32_t dev)
{
    unsigned h = hk((uint64_t)(uintptr_t)c, CBB);
    for (l8_cb *r = cbs[h]; r; r = r->next)
        if (r->cb == c) return r;
    l8_cb *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->cb = c, r->dev = dev;
    r->next = cbs[h];
    cbs[h] = r;
    return r;
}

static int stage_kind(const VkPipelineShaderStageCreateInfo *st, const uint32_t **code, size_t *size, vkb_code **ref)
{
    *ref = NULL;
    if (st->module) {
        int k = 0;
        pthread_mutex_lock(&lk);
        for (l8_mod *r = mods[hk((uint64_t)(uintptr_t)st->module, MB)]; r; r = r->next)
            if (r->m == st->module) {
                k = r->kind;
                if (code) *ref = vkb_code_ref(r->code);
                break;
            }
        pthread_mutex_unlock(&lk);
        if (code && *ref) *code = vkb_code_words(*ref), *size = vkb_code_size(*ref);
        return k;
    }
    for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *m = (const VkShaderModuleCreateInfo *)b;
            if (code) *code = m->pCode, *size = m->codeSize;
            return vkb_spirv_layer8_kind(m->pCode, m->codeSize);
        }
    return 0;
}

/* ------------------------------------------------------------------ modules, pipelines */

static VKAPI_ATTR VkResult VKAPI_CALL l8_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *al,
                                                            VkShaderModule *out)
{
    l8_dev *d = cur();
    VkResult r = d->csm(device, ci, al, out);
    if (r != VK_SUCCESS || !*out || !ci->pCode || ci->codeSize < 20) return r;
    int kind = vkb_spirv_layer8_kind(ci->pCode, ci->codeSize);
    if (kind != VKB_L8_WRITES && kind != VKB_L8_READS) return r;
    l8_mod *m = calloc(1, sizeof(*m));
    if (m) m->code = vkb_code_put(ci->pCode, ci->codeSize);
    if (!m || !m->code) {
        free(m);
        return r;
    }
    m->m = *out, m->dev = d->t->id, m->kind = kind;
    pthread_mutex_lock(&lk);
    unsigned h = hk((uint64_t)(uintptr_t)*out, MB);
    m->next = mods[h];
    mods[h] = m;
    pthread_mutex_unlock(&lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL l8_DestroyShaderModule(VkDevice device, VkShaderModule mod, const VkAllocationCallbacks *al)
{
    l8_dev *d = cur();
    if (mod) {
        pthread_mutex_lock(&lk);
        for (l8_mod **pp = &mods[hk((uint64_t)(uintptr_t)mod, MB)]; *pp; pp = &(*pp)->next)
            if ((*pp)->m == mod) {
                l8_mod *m = *pp;
                *pp = m->next;
                vkb_code_unref(m->code);
                free(m);
                break;
            }
        pthread_mutex_unlock(&lk);
    }
    d->dsm(device, mod, al);
}

static VKAPI_ATTR VkResult VKAPI_CALL l8_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                const VkAllocationCallbacks *al, VkPipeline *out)
{
    l8_dev *d = cur();
    /* the layers beneath may edit create infos in place: the ones that write Layer are copied first */
    vkb_enc *copies = NULL;
    for (uint32_t i = 0; i < n; i++) {
        int w = 0;
        if (ci[i].flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) continue;
        int gs = 0;
        for (uint32_t s = 0; s < ci[i].stageCount; s++) {
            int k = stage_kind(&ci[i].pStages[s], NULL, NULL, &(vkb_code *){NULL}) == VKB_L8_WRITES;
            if (k && ci[i].pStages[s].stage == VK_SHADER_STAGE_GEOMETRY_BIT) gs = 1;
            w |= k;
        }
        /* a geometry shader writing Layer: never given variants (Arm's compiler, which emulates the stage, crashed on Silent Hill 2's
         * rewritten ones on the X820, signal 11 in vkCreateGraphicsPipelines x4, 12-07); its renderings are not split */
        if (gs) {
            __atomic_add_fetch(&d->gs_left, 1, __ATOMIC_RELAXED);
            continue;
        }
        if (!w) continue;
        if (!copies && !(copies = calloc(n, sizeof(*copies)))) break;
        vkb_enc_init(&copies[i]);
        vkb_enc_VkGraphicsPipelineCreateInfo(&copies[i], &ci[i]);
    }
    VkResult r = d->cgp(device, cache, n, ci, al, out);
    for (uint32_t i = 0; copies && i < n; i++) {
        if (copies[i].buf && !copies[i].oom && r >= 0 && out[i]) {
            l8_pipe *p = calloc(1, sizeof(*p));
            if (p) {
                p->app = out[i], p->dev = device, p->ci = copies[i];
                memset(&copies[i], 0, sizeof(copies[i]));
                pthread_mutex_lock(&lk);
                unsigned h = hk((uint64_t)(uintptr_t)out[i], HB);
                p->next = pipes[h];
                pipes[h] = p;
                d->pipes++;
                pthread_mutex_unlock(&lk);
            }
        }
        vkb_enc_free(&copies[i]);
    }
    free(copies);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL l8_DestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks *al)
{
    l8_dev *d = cur();
    l8_pipe *rec = NULL;
    if (p) {
        pthread_mutex_lock(&lk);
        for (l8_pipe **pp = &pipes[hk((uint64_t)(uintptr_t)p, HB)]; *pp; pp = &(*pp)->next)
            if ((*pp)->app == p) {
                rec = *pp;
                *pp = rec->next;
                break;
            }
        pthread_mutex_unlock(&lk);
    }
    if (rec) {
        for (int k = 0; k < NV; k++)
            if (rec->var[k]) d->dp(device, rec->var[k], NULL);
        vkb_enc_free(&rec->ci);
        free(rec);
    }
    d->dp(device, p, al);
}

/* variant k of a Layer-writing pipeline, made at its first use (VK_NULL_HANDLE: refused, said once) */
static VkPipeline variant(l8_dev *d, VkPipeline app, int k)
{
    if (k < 0 || k >= NV) return VK_NULL_HANDLE;
    pthread_mutex_lock(&lk);
    l8_pipe *p = pipe_find(app);
    VkPipeline v = p ? p->var[k] : VK_NULL_HANDLE;
    int failed = p ? p->failed[k] : 1;
    VkDevice dev = p ? p->dev : VK_NULL_HANDLE;
    uint8_t *copy = NULL;
    size_t copy_len = 0;
    if (p && !v && !failed && (copy = malloc(p->ci.len ? p->ci.len : 1))) {
        memcpy(copy, p->ci.buf, p->ci.len);
        copy_len = p->ci.len;
    }
    pthread_mutex_unlock(&lk);
    /* host tests (VKBRIDGE_LAYER8_TEST_NOVARIANT=1): every variant refused, as the driver refused SH2's on the X820 */
    const char *tnv = vkb_srv_env("VKBRIDGE_LAYER8_TEST_NOVARIANT");
    if (p && !v && !failed && copy && tnv && *tnv == '1') {
        free(copy);
        pthread_mutex_lock(&lk);
        p = pipe_find(app);
        if (p) p->failed[k] = 1;
        d->var_failed++;
        pthread_mutex_unlock(&lk);
        if (!__atomic_exchange_n(&d->said_fail, 1, __ATOMIC_RELAXED))
            VKB_WARN("layer8: device %u: pipeline %p: its part-%d variant was not made (VKBRIDGE_LAYER8_TEST_NOVARIANT): its renderings are not split",
                     d->t->id, (void *)app, k);
        return VK_NULL_HANDLE;
    }
    if (!p || v || failed || !copy) {
        free(copy);
        return v;
    }
    vkb_arena arena;
    memset(&arena, 0, sizeof(arena));
    vkb_dec dd;
    vkb_dec_init(&dd, copy, copy_len, &arena, NULL, 0);
    VkGraphicsPipelineCreateInfo c;
    memset(&c, 0, sizeof(c));
    vkb_dec_VkGraphicsPipelineCreateInfo(&dd, &c);
    const char *why = dd.err ? "its create info could not be read back" : NULL;
    VkShaderModule made[8] = {0};
    uint32_t *words[8] = {0};
    VkPipelineShaderStageCreateInfo st[8];
    if (!why && c.stageCount > 8) why = "more than 8 stages";
    for (uint32_t s = 0; !why && s < c.stageCount; s++) {
        st[s] = c.pStages[s];
        const uint32_t *code = NULL;
        size_t size = 0;
        vkb_code *ref = NULL;
        int kind = stage_kind(&st[s], &code, &size, &ref);
        if (kind == VKB_L8_WRITES || kind == VKB_L8_READS) {
            size_t ob = 0;
            const char *w = NULL;
            words[s] = code ? vkb_spirv_layer8(code, size, 8u * (uint32_t)k, &ob, &w) : NULL;
            if (!words[s]) why = w ? w : "the stage's code is not known";
            else {
                VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, ob, words[s]};
                if (d->csm(dev, &mi, NULL, &made[s]) != VK_SUCCESS) why = "vkCreateShaderModule refused the variant";
                st[s].module = made[s];
                /* an inline module (or a module identifier) in the chain gives way to the made one; the stage's other chains stay */
                const void **link = &st[s].pNext;
                while (*link) {
                    VkBaseInStructure *b = (VkBaseInStructure *)*link;
                    if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO ||
                        b->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT)
                        *link = b->pNext;
                    else
                        link = (const void **)&b->pNext;
                }
            }
        }
        if (ref) vkb_code_unref(ref);
    }
    VkPipeline out = VK_NULL_HANDLE;
    if (!why) {
        c.pStages = st;
        c.flags &= ~(VkPipelineCreateFlags)(VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT);
        c.basePipelineHandle = VK_NULL_HANDLE, c.basePipelineIndex = -1;
        /* the bridge's own compile: a contained driver crash in it never counts toward poisoning the game's device (server_guard.c) */
        int bg = vkb_bg_compile;
        vkb_bg_compile = 1;
        if (d->cgp(dev, VK_NULL_HANDLE, 1, &c, NULL, &out) < 0) out = VK_NULL_HANDLE, why = "vkCreateGraphicsPipelines refused the variant";
        vkb_bg_compile = bg;
    }
    for (int s = 0; s < 8; s++) {
        if (made[s]) d->dsm(dev, made[s], NULL);
        free(words[s]);
    }
    vkb_arena_free(&arena);
    free(copy);
    pthread_mutex_lock(&lk);
    p = pipe_find(app);
    if (p) {
        if (out && !p->var[k]) p->var[k] = out, out = VK_NULL_HANDLE;
        else if (!out) p->failed[k] = 1;
        v = p->var[k];
    }
    if (why) d->var_failed++;
    else d->variants++;
    pthread_mutex_unlock(&lk);
    if (out) d->dp(dev, out, NULL); /* another thread made it first, or the pipeline went */
    if (why && !__atomic_exchange_n(&d->said_fail, 1, __ATOMIC_RELAXED))
        VKB_WARN("layer8: device %u: pipeline %p: its part-%d variant was not made (%s): its renderings are not split (layers 8+ lost on the driver)",
                 d->t->id, (void *)app, k, why);
    return v;
}

static int writes_layer(VkPipeline p)
{
    pthread_mutex_lock(&lk);
    int w = pipe_find(p) != NULL;
    pthread_mutex_unlock(&lk);
    return w;
}

/* ------------------------------------------------------------------ images and views */

static VKAPI_ATTR VkResult VKAPI_CALL l8_CreateImage(VkDevice device, const VkImageCreateInfo *ci, const VkAllocationCallbacks *al, VkImage *out)
{
    l8_dev *d = cur();
    VkResult r = d->cimg(device, ci, al, out);
    if (r != VK_SUCCESS || !*out) return r;
    if (ci->arrayLayers <= 8 && ci->extent.depth <= 8) return r;
    l8_img *m = calloc(1, sizeof(*m));
    if (!m) return r;
    m->h = *out, m->layers = ci->arrayLayers, m->depth = ci->extent.depth, m->type = ci->imageType;
    pthread_mutex_lock(&lk);
    unsigned h = hk((uint64_t)(uintptr_t)*out, HB);
    m->next = imgs[h];
    imgs[h] = m;
    pthread_mutex_unlock(&lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL l8_DestroyImage(VkDevice device, VkImage img, const VkAllocationCallbacks *al)
{
    l8_dev *d = cur();
    if (img) {
        pthread_mutex_lock(&lk);
        for (l8_img **pp = &imgs[hk((uint64_t)(uintptr_t)img, HB)]; *pp; pp = &(*pp)->next)
            if ((*pp)->h == img) {
                l8_img *m = *pp;
                *pp = m->next;
                free(m);
                break;
            }
        pthread_mutex_unlock(&lk);
    }
    d->dimg(device, img, al);
}

static VKAPI_ATTR VkResult VKAPI_CALL l8_CreateImageView(VkDevice device, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *al, VkImageView *out)
{
    l8_dev *d = cur();
    VkResult r = d->civ(device, ci, al, out);
    if (r != VK_SUCCESS || !*out || ci->viewType != VK_IMAGE_VIEW_TYPE_2D_ARRAY) return r;
    uint32_t cnt = ci->subresourceRange.layerCount;
    if (cnt == VK_REMAINING_ARRAY_LAYERS) {
        uint32_t L = 0;
        pthread_mutex_lock(&lk);
        for (l8_img *m = imgs[hk((uint64_t)(uintptr_t)ci->image, HB)]; m; m = m->next)
            if (m->h == ci->image) L = m->type == VK_IMAGE_TYPE_3D ? m->depth : m->layers;
        pthread_mutex_unlock(&lk);
        cnt = L > ci->subresourceRange.baseArrayLayer ? L - ci->subresourceRange.baseArrayLayer : 0;
    }
    if (cnt <= 8) return r;
    l8_view *v = calloc(1, sizeof(*v));
    if (!v) return r;
    v->h = *out, v->dev = device, v->ci = *ci;
    v->ci.pNext = NULL;
    v->ci.subresourceRange.layerCount = cnt;
    pthread_mutex_lock(&lk);
    unsigned h = hk((uint64_t)(uintptr_t)*out, HB);
    v->next = views[h];
    views[h] = v;
    pthread_mutex_unlock(&lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL l8_DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks *al)
{
    l8_dev *d = cur();
    l8_view *v = NULL;
    if (view) {
        pthread_mutex_lock(&lk);
        for (l8_view **pp = &views[hk((uint64_t)(uintptr_t)view, HB)]; *pp; pp = &(*pp)->next)
            if ((*pp)->h == view) {
                v = *pp;
                *pp = v->next;
                break;
            }
        pthread_mutex_unlock(&lk);
    }
    if (v) {
        for (int k = 0; k < NV; k++)
            if (v->part[k]) d->div(device, v->part[k], NULL);
        free(v);
    }
    d->div(device, view, al);
}

/* part k's view of an attachment view (the view itself when it is not a recorded >8-layer 2D-array view) */
static VkImageView part_view(l8_dev *d, VkImageView view, int k)
{
    if (!view || k < 0 || k >= NV) return view;
    pthread_mutex_lock(&lk);
    l8_view *v = NULL;
    for (l8_view *x = views[hk((uint64_t)(uintptr_t)view, HB)]; x; x = x->next)
        if (x->h == view) v = x;
    VkImageView pv = v ? v->part[k] : VK_NULL_HANDLE;
    VkImageViewCreateInfo ci;
    VkDevice dev = VK_NULL_HANDLE;
    if (v) ci = v->ci, dev = v->dev;
    pthread_mutex_unlock(&lk);
    if (!v) return view;
    if (pv) return pv;
    uint32_t base = 8u * (uint32_t)k;
    if (base >= ci.subresourceRange.layerCount) return view;
    ci.subresourceRange.baseArrayLayer += base;
    ci.subresourceRange.layerCount = ci.subresourceRange.layerCount - base < 8 ? ci.subresourceRange.layerCount - base : 8;
    VkImageView made = VK_NULL_HANDLE;
    if (d->civ(dev, &ci, NULL, &made) != VK_SUCCESS) return view;
    pthread_mutex_lock(&lk);
    v = NULL;
    for (l8_view *x = views[hk((uint64_t)(uintptr_t)view, HB)]; x; x = x->next)
        if (x->h == view) v = x;
    if (v && !v->part[k]) v->part[k] = made, made = VK_NULL_HANDLE;
    pv = v ? v->part[k] : view;
    pthread_mutex_unlock(&lk);
    if (made) d->div(dev, made, NULL);
    return pv;
}

/* ------------------------------------------------------------------ command buffers */

static l8_cb *cb_rec(l8_dev *d, VkCommandBuffer c)
{
    pthread_mutex_lock(&lk);
    l8_cb *r = cb_get(c, d->t->id);
    pthread_mutex_unlock(&lk);
    return r; /* the record lives until the command buffer is freed; one thread records a command buffer at a time */
}

static VKAPI_ATTR VkResult VKAPI_CALL l8_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi)
{
    l8_dev *d = cur();
    l8_cb *r = cb_rec(d, c);
    if (r) r->bound = VK_NULL_HANDLE, r->mode = 0, r->var_bound = 0;
    return d->begin(c, bi);
}

static void bind_for(l8_dev *d, VkCommandBuffer c, l8_cb *r)
{
    if (!r->bound || !writes_layer(r->bound)) return;
    VkPipeline v = variant(d, r->bound, r->mode == 1 ? r->k : 0);
    if (v) {
        d->bind(c, VK_PIPELINE_BIND_POINT_GRAPHICS, v);
        r->var_bound = 1;
    }
}

/* vkd3d-proton SUSPENDS a rendering still open at a command list's Close() and RESUMES it in the next one (and records a 'Resume
 * Load' fixup: begun SUSPENDING, ended at once): Silent Hill 2's fog grid on the X820 (s6t G3: 0 renderings split, every one suspended
 * or resumed). Parts cannot be suspended across command buffers, so with the fix on every rendering of more than 8 layers is begun
 * without the two flags: a resumed one loads its attachments (loadOp LOAD), a suspended one stores them (storeOp STORE) - the same
 * contents, ended and begun again. Both halves of a pair are made so (both have the same layer count), so no resume is left without
 * its suspend. Resolves then run at each end (the last one writes what the pass rendered). */
static VKAPI_ATTR void VKAPI_CALL l8_CmdBeginRendering(VkCommandBuffer c, const VkRenderingInfo *ri)
{
    l8_dev *d = cur();
    l8_cb *r = cb_rec(d, c);
    int k = vkb_layer8_chunk;
    if (!r || ri->layerCount <= 8) {
        if (r) r->mode = 0;
        d->br(c, ri);
        return;
    }
    VkRenderingInfo p = *ri;
    VkRenderingAttachmentInfo col[16], dep, sten;
    uint32_t nc = ri->colorAttachmentCount < 16 ? ri->colorAttachmentCount : 16;
    for (uint32_t i = 0; i < nc; i++) col[i] = ri->pColorAttachments[i];
    p.pColorAttachments = nc ? col : NULL;
    p.colorAttachmentCount = nc;
    if (ri->pDepthAttachment) dep = *ri->pDepthAttachment, p.pDepthAttachment = &dep;
    if (ri->pStencilAttachment) sten = *ri->pStencilAttachment, p.pStencilAttachment = &sten;
    VkRenderingFlags sr = ri->flags & (VK_RENDERING_RESUMING_BIT | VK_RENDERING_SUSPENDING_BIT);
    if (d->on && sr) {
        p.flags &= ~(VkRenderingFlags)(VK_RENDERING_RESUMING_BIT | VK_RENDERING_SUSPENDING_BIT);
        VkRenderingAttachmentInfo *all[18];
        uint32_t na = 0;
        for (uint32_t i = 0; i < nc; i++) all[na++] = &col[i];
        if (p.pDepthAttachment) all[na++] = &dep;
        if (p.pStencilAttachment) all[na++] = &sten;
        for (uint32_t i = 0; i < na; i++) {
            if (sr & VK_RENDERING_RESUMING_BIT) all[i]->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            if (sr & VK_RENDERING_SUSPENDING_BIT) all[i]->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        __atomic_add_fetch(&d->unsuspended, 1, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&d->said_sr, 1, __ATOMIC_RELAXED))
            VKB_INFO("layer8: device %u: a rendering of %u layers begun %s%s%s: begun without them (%s), so it can be drawn in parts",
                     d->t->id, ri->layerCount, sr & VK_RENDERING_RESUMING_BIT ? "RESUMING" : "", sr == (VK_RENDERING_RESUMING_BIT | VK_RENDERING_SUSPENDING_BIT) ? " and " : "",
                     sr & VK_RENDERING_SUSPENDING_BIT ? "SUSPENDING" : "", sr & VK_RENDERING_RESUMING_BIT ? "its attachments loaded" : "its attachments stored");
    }
    if (k >= 0 && d->on) {
        for (uint32_t i = 0; i < nc; i++) {
            col[i].imageView = part_view(d, col[i].imageView, k);
            col[i].resolveImageView = part_view(d, col[i].resolveImageView, k);
        }
        if (p.pDepthAttachment) dep.imageView = part_view(d, dep.imageView, k), dep.resolveImageView = part_view(d, dep.resolveImageView, k);
        if (p.pStencilAttachment) sten.imageView = part_view(d, sten.imageView, k), sten.resolveImageView = part_view(d, sten.resolveImageView, k);
        uint32_t left = ri->layerCount - 8u * (uint32_t)k;
        p.layerCount = left < 8 ? left : 8;
        d->br(c, &p);
        r->mode = 1, r->k = k, r->var_bound = 0;
        __atomic_add_fetch(&d->parts, 1, __ATOMIC_RELAXED);
        bind_for(d, c, r);
        return;
    }
    d->br(c, &p);
    r->mode = d->imitate ? 2 : 0, r->k = 0, r->var_bound = 0;
    if (r->mode) {
        __atomic_add_fetch(&d->imitated, 1, __ATOMIC_RELAXED);
        bind_for(d, c, r);
    }
}

static VKAPI_ATTR void VKAPI_CALL l8_CmdEndRendering(VkCommandBuffer c)
{
    l8_dev *d = cur();
    l8_cb *r = cb_rec(d, c);
    d->er(c);
    if (r && r->mode) {
        if (r->var_bound && r->bound) d->bind(c, VK_PIPELINE_BIND_POINT_GRAPHICS, r->bound);
        r->mode = 0, r->var_bound = 0;
    }
}

static VKAPI_ATTR void VKAPI_CALL l8_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
    l8_dev *d = cur();
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        l8_cb *r = cb_rec(d, c);
        if (r) {
            r->bound = p;
            if (r->mode && writes_layer(p)) {
                VkPipeline v = variant(d, p, r->mode == 1 ? r->k : 0);
                if (v) {
                    d->bind(c, bp, v);
                    r->var_bound = 1;
                    return;
                }
            }
        }
    }
    d->bind(c, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL l8_CmdClearAttachments(VkCommandBuffer c, uint32_t na, const VkClearAttachment *a, uint32_t nr, const VkClearRect *rc)
{
    l8_dev *d = cur();
    l8_cb *r = cb_rec(d, c);
    if (!r || r->mode != 1 || !nr) return d->clear(c, na, a, nr, rc);
    VkClearRect *x = malloc(nr * sizeof(*x));
    if (!x) return d->clear(c, na, a, nr, rc);
    uint32_t lo = 8u * (uint32_t)r->k, hi = lo + 8, m = 0;
    for (uint32_t i = 0; i < nr; i++) {
        uint32_t b = rc[i].baseArrayLayer > lo ? rc[i].baseArrayLayer : lo;
        uint32_t e = rc[i].baseArrayLayer + rc[i].layerCount < hi ? rc[i].baseArrayLayer + rc[i].layerCount : hi;
        if (b >= e) continue;
        x[m] = rc[i];
        x[m].baseArrayLayer = b - lo, x[m].layerCount = e - b;
        m++;
    }
    if (m) d->clear(c, na, a, m, x);
    free(x);
}

static VKAPI_ATTR void VKAPI_CALL l8_FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t n, const VkCommandBuffer *l)
{
    l8_dev *d = cur();
    pthread_mutex_lock(&lk);
    for (uint32_t i = 0; i < n; i++) {
        if (!l[i]) continue;
        for (l8_cb **pp = &cbs[hk((uint64_t)(uintptr_t)l[i], CBB)]; *pp; pp = &(*pp)->next)
            if ((*pp)->cb == l[i]) {
                l8_cb *r = *pp;
                *pp = r->next;
                free(r);
                break;
            }
    }
    pthread_mutex_unlock(&lk);
    d->free_cbs(device, pool, n, l);
}

/* ------------------------------------------------------------------ the plan (server_conn.c) */

static int stream_entry(const uint8_t *s, size_t len, size_t pos, uint32_t *id, uint32_t *n)
{
    if (pos + 8 > len) return 0;
    memcpy(id, s + pos, 4);
    memcpy(n, s + pos + 4, 4);
    return *n <= len - pos - 8;
}

int vkb_layer8_plan(vkb_srv_table *t, VkCommandBuffer cb, const uint8_t *s, size_t len, size_t at, struct vkb_arena *arena, size_t *end)
{
    if (!t || t->id >= VKB_MAX_TABLES || !devs[t->id] || !devs[t->id]->on) return 0;
    l8_dev *d = devs[t->id];
    uint32_t id, n;
    if (!stream_entry(s, len, at, &id, &n) || id != VKB_CMD_vkCmdBeginRendering) return 0;
    vkb_dec bd;
    vkb_dec_init(&bd, s + at + 8, n, arena, NULL, 0);
    (void)vkb_dec_u64(&bd);
    VkRenderingInfo ri;
    memset(&ri, 0, sizeof(ri));
    if (!vkb_dec_u8(&bd) || vkb_dec_u32(&bd) != 1) return 0;
    vkb_dec_VkRenderingInfo(&bd, &ri);
    if (bd.err || ri.layerCount <= 8) return 0; /* suspended / resumed ones are begun without the flags (l8_CmdBeginRendering) */
    VkPipeline bound = VK_NULL_HANDLE;
    pthread_mutex_lock(&lk);
    for (l8_cb *r = cbs[hk((uint64_t)(uintptr_t)cb, CBB)]; r; r = r->next)
        if (r->cb == cb) bound = r->bound;
    pthread_mutex_unlock(&lk);
    int layered = bound && writes_layer(bound), plain = 0;
    VkPipeline lp[32];
    uint32_t nlp = 0;
    if (layered) lp[nlp++] = bound;
    const char *why = NULL;
    size_t pos = at + 8 + (((size_t)n + 7) & ~(size_t)7);
    int draws_plain_now = bound && !layered;
    while (!why) {
        if (!stream_entry(s, len, pos, &id, &n)) {
            why = "its end is not in the command buffer";
            break;
        }
        size_t next = pos + 8 + (((size_t)n + 7) & ~(size_t)7);
        switch (id) {
        case VKB_CMD_vkCmdEndRendering: *end = next; goto done;
        case VKB_CMD_vkCmdBindPipeline: {
            vkb_dec pd;
            vkb_dec_init(&pd, s + pos + 8, n, arena, NULL, 0);
            (void)vkb_dec_u64(&pd);
            VkPipelineBindPoint bp;
            VkPipeline p;
            vkb_dec_bytes(&pd, &bp, sizeof(bp));
            vkb_dec_bytes(&pd, &p, sizeof(p));
            if (!pd.err && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
                int w = writes_layer(p);
                layered |= w;
                draws_plain_now = !w;
                if (w) {
                    uint32_t j = 0;
                    while (j < nlp && lp[j] != p) j++;
                    if (j == nlp) {
                        if (nlp < 32) lp[nlp++] = p;
                        else why = "more than 32 Layer-writing pipelines inside";
                    }
                }
            }
            break;
        }
        case VKB_CMD_vkCmdBeginQuery: case VKB_CMD_vkCmdEndQuery: case VKB_CMD_vkCmdWriteTimestamp: case VKB_CMD_vkCmdWriteTimestamp2:
        case VKB_CMD_vkCmdBeginQueryIndexedEXT: case VKB_CMD_vkCmdEndQueryIndexedEXT:
            why = "a query or timestamp inside";
            break;
        case VKB_CMD_vkCmdBeginTransformFeedbackEXT: why = "transform feedback inside"; break;
        case VKB_CMD_vkCmdExecuteCommands: why = "secondary command buffers inside"; break;
        case VKB_CMD_vkCmdBeginRendering: why = "a rendering begun inside it"; break;
        default:
            if (vkb_cmd_names[id] && strncmp(vkb_cmd_names[id], "vkCmdDraw", 9) == 0 && draws_plain_now) plain = 1;
            break;
        }
        pos = next;
    }
done:
    if (!why && !layered) return 0; /* nothing drawn writes Layer: the driver's drop cannot happen */
    if (!why && plain) why = "draws with a pipeline that does not write Layer (they would be drawn again in every part)";
    /* every part's variant of every Layer-writing pipeline drawn inside, made now: a part drawn by the app's own pipeline would put its
     * layers into the wrong slices, so a rendering any of them is refused for is not split */
    for (uint32_t j = 0; !why && j < nlp; j++)
        for (uint32_t k = 0; k < (ri.layerCount + 7) / 8 && !why; k++)
            if (!variant(d, lp[j], (int)k)) why = "a part's pipeline variant could not be made";
    if (why) {
        __atomic_add_fetch(&d->not_split, 1, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&d->said_not, 1, __ATOMIC_RELAXED))
            VKB_INFO("layer8: device %u: a rendering of %u layers with Layer-writing draws not split: %s (layers 8+ stay lost on the driver)",
                     t->id, ri.layerCount, why);
        return 0;
    }
    __atomic_add_fetch(&d->split, 1, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&d->said_split, 1, __ATOMIC_RELAXED))
        VKB_INFO("layer8: device %u: first rendering of %u layers with Layer-writing draws drawn as %u parts of 8 layers", t->id, ri.layerCount,
                 (ri.layerCount + 7) / 8);
    return (int)((ri.layerCount + 7) / 8);
}

/* the commands that set state a draw uses (replayed before a part > 0) */
int vkb_layer8_state_cmd(uint32_t id)
{
    if (id >= VKB_CMD_COUNT || !vkb_cmd_names[id]) return 0;
    const char *n = vkb_cmd_names[id];
    if (!strncmp(n, "vkCmdSetEvent", 13)) return 0;
    if (!strncmp(n, "vkCmdSet", 8)) return 1;
    return id == VKB_CMD_vkCmdBindPipeline || id == VKB_CMD_vkCmdBindDescriptorSets || id == VKB_CMD_vkCmdPushConstants ||
           id == VKB_CMD_vkCmdBindVertexBuffers || id == VKB_CMD_vkCmdBindVertexBuffers2 || id == VKB_CMD_vkCmdBindIndexBuffer ||
           !strcmp(n, "vkCmdBindDescriptorSets2") || !strcmp(n, "vkCmdBindDescriptorSets2KHR") || !strcmp(n, "vkCmdPushConstants2") ||
           !strcmp(n, "vkCmdPushConstants2KHR") || !strcmp(n, "vkCmdBindIndexBuffer2") || !strcmp(n, "vkCmdBindIndexBuffer2KHR") ||
           !strncmp(n, "vkCmdPushDescriptorSet", 22);
}

/* ------------------------------------------------------------------ device */

void vkb_layer8_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !t->is_device) return;
    vkb_layer8_live[t->id] = 0;
    const char *v = vkb_srv_env("VKBRIDGE_LAYER8");
    const char *im = vkb_srv_env("VKBRIDGE_LAYER8_IMITATE");
    int on = v && *v == '1', imi = im && *im == '1';
    if (!on && !imi) return;
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCmdBeginRendering || !dt->vkCmdEndRendering || !dt->vkCreateGraphicsPipelines || !dt->vkCreateImageView || !dt->vkCmdBindPipeline ||
        !dt->vkCmdClearAttachments || !dt->vkFreeCommandBuffers || !dt->vkBeginCommandBuffer || !dt->vkCreateShaderModule || !dt->vkCreateImage) {
        VKB_INFO("layer8: off on device %u (dynamic rendering not there)", t->id);
        return;
    }
    l8_dev *d = calloc(1, sizeof(*d));
    if (!d) return;
    d->t = t, d->on = on, d->imitate = imi;
    d->cgp = dt->vkCreateGraphicsPipelines, d->dp = dt->vkDestroyPipeline, d->csm = dt->vkCreateShaderModule, d->dsm = dt->vkDestroyShaderModule;
    d->cimg = dt->vkCreateImage, d->dimg = dt->vkDestroyImage, d->civ = dt->vkCreateImageView, d->div = dt->vkDestroyImageView;
    d->begin = dt->vkBeginCommandBuffer, d->br = dt->vkCmdBeginRendering, d->er = dt->vkCmdEndRendering, d->bind = dt->vkCmdBindPipeline;
    d->clear = dt->vkCmdClearAttachments, d->free_cbs = dt->vkFreeCommandBuffers;
    l8_dev *old = devs[t->id];
    devs[t->id] = d;
    free(old);
    dt->vkCreateGraphicsPipelines = l8_CreateGraphicsPipelines;
    dt->vkDestroyPipeline = l8_DestroyPipeline;
    dt->vkCreateShaderModule = l8_CreateShaderModule;
    dt->vkDestroyShaderModule = l8_DestroyShaderModule;
    dt->vkCreateImage = l8_CreateImage;
    dt->vkDestroyImage = l8_DestroyImage;
    dt->vkCreateImageView = l8_CreateImageView;
    dt->vkDestroyImageView = l8_DestroyImageView;
    dt->vkBeginCommandBuffer = l8_BeginCommandBuffer;
    dt->vkCmdBeginRendering = l8_CmdBeginRendering;
    dt->vkCmdEndRendering = l8_CmdEndRendering;
    dt->vkCmdBindPipeline = l8_CmdBindPipeline;
    dt->vkCmdClearAttachments = l8_CmdClearAttachments;
    dt->vkFreeCommandBuffers = l8_FreeCommandBuffers;
    __atomic_store_n(&vkb_layer8_live[t->id], on, __ATOMIC_RELEASE);
    VKB_INFO("layer8: %s for device %u: renderings of more than 8 layers with Layer-writing draws %s", on ? "on" : "imitation only",
             t->id, on ? "drawn as parts of 8 layers (VKBRIDGE_LAYER8=1)" : "lose their layers 8+ (VKBRIDGE_LAYER8_IMITATE=1, Arm's drop imitated)");
}

void vkb_layer8_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !devs[t->id]) return;
    l8_dev *d = devs[t->id];
    __atomic_store_n(&vkb_layer8_live[t->id], 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&lk);
    for (unsigned i = 0; i < CBB; i++)
        for (l8_cb **pp = &cbs[i]; *pp;) {
            if ((*pp)->dev == t->id) {
                l8_cb *r = *pp;
                *pp = r->next;
                free(r);
            } else
                pp = &(*pp)->next;
        }
    for (unsigned i = 0; i < MB; i++)
        for (l8_mod **pp = &mods[i]; *pp;) {
            if ((*pp)->dev == t->id) {
                l8_mod *m = *pp;
                *pp = m->next;
                vkb_code_unref(m->code);
                free(m);
            } else
                pp = &(*pp)->next;
        }
    pthread_mutex_unlock(&lk);
    VKB_INFO("layer8: device %u: %llu Layer-writing pipeline(s), %llu variant(s) made (%llu refused); %llu rendering(s) split into %llu part(s), "
             "%llu not split; %llu suspended/resumed begun whole; %llu imitated; %llu geometry-shader Layer pipeline(s) left as they are",
             t->id, (unsigned long long)d->pipes, (unsigned long long)d->variants, (unsigned long long)d->var_failed, (unsigned long long)d->split,
             (unsigned long long)d->parts, (unsigned long long)d->not_split, (unsigned long long)d->unsuspended, (unsigned long long)d->imitated,
             (unsigned long long)d->gs_left);
    d->pipes = d->variants = d->var_failed = d->split = d->parts = d->not_split = d->imitated = d->unsuspended = d->gs_left = 0;
}
