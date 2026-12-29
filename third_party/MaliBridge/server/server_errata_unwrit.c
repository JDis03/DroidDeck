/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * unwritten_rt (MK-53; RE3 DX12 on the Mali-G925 r49, the whole game black:  Build 4, 12-08): a pass that LOADs colour
 * attachments its fragment shader has no output for, with their write mask on, leaves them 0 on the G925. RE3's full-screen pass
 * right after the G-buffer (3 colour attachments: a new B10G11R11 + the albedo and normals targets bound LOAD/STORE, depth
 * read-only) wiped albedo + normals in 364 of 364 sampled recordings; the X820's G720 keeps them (RE3 lit there). By the Vulkan
 * spec such an attachment's value is undefined; by D3D's, and in DXVK (it masks such attachments itself), it is kept.
 * vkd3d-proton takes the write mask from the D3D12 blend state alone.
 *
 * The fix, at vkCreateGraphicsPipelines: each colour attachment whose Location no fragment Output covers (or every one, when the
 * pipeline has no fragment stage) gets write mask 0 and blend off - the attachment keeps what it holds = what D3D asks and what the
 * G720 already shows. Attachments a shader output covers, and pipelines whose shader covers every attachment, go down
 * byte-identical (the app's create info itself, not a copy). Left as they are: pipeline libraries, pipelines whose write mask is
 * dynamic (VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT: vkd3d-proton does not use it, DXVK masks by itself), attachment-location remaps
 * (VkRenderingAttachmentLocationInfo), fragment modules not seen at vkCreateShaderModule. vkCreateShaderModule keeps one word per
 * fragment module (the Locations its outputs cover; spirv_unwrit.c, a raw scan, no allocation), dropped at vkDestroyShaderModule.
 *
 * Keyed to the GPU it was seen on (Mali-G925, every version, both modes); exact on any driver (only undefined values change),
 * so widening it needs only the evidence. VKBRIDGE_ERRATA=+/-unwritten_rt forces it. Cost: the scan per module, a blend-state copy
 * per such pipeline at creation; nothing per frame.
 *
 * Logged: each distinct shape once (attachments masked, of how many, the rendering's formats, the fragment module's app hash and
 * Locations; the first 64 at info level), a running total at 1, 2, 4, 8, ... pipelines, and totals at vkDestroyDevice:
 *   errata: unwritten_rt: device <id>: <n> pipeline(s), <a> colour attachment(s) with no fragment output made unwritten ...
 *
 * Imitation (host): beneath the fix, the fragment shader of such a pipeline gets one vec4 output more at each uncovered Location
 * whose attachment it may write, stored 0.0 - the G925's zeros; with the fix above it the imitation sees write masks 0 and
 * changes nothing.
 */
#define _GNU_SOURCE
#include "server_errata.h"
#include "spirv_unwrit.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BUCKETS 256
#define LOG_INFO_MAX 64
#define SHAPES 512
#define MAX_STAGES 8
#define MAX_ATT 32

typedef struct mod_rec {
    uint64_t h, app;
    uint32_t locs;
    uint32_t *code; /* the imitation's only */
    size_t size;
    struct mod_rec *next;
} mod_rec;

typedef struct table {
    pthread_mutex_t lock;
    mod_rec *b[BUCKETS];
} table;

typedef struct vkb_errata_unwrit {
    PFN_vkCreateShaderModule fix_mod, imi_mod;
    PFN_vkDestroyShaderModule fix_dmod, imi_dmod;
    PFN_vkCreateGraphicsPipelines fix_gfx, imi_gfx;
    table tab[2]; /* 0: the fix's, 1: the imitation's */
    pthread_mutex_t shape_lock;
    uint64_t shapes[SHAPES];
    unsigned long pipelines, atts, nofs, dyn_left, unknown_left, imitated, logged;
} vkb_errata_unwrit;

static vkb_errata_unwrit *last_state;

static vkb_errata_unwrit *state(void)
{
    vkb_errata_dev *e = vkb_errata_cur();
    return e && e->unwrit ? e->unwrit : __atomic_load_n(&last_state, __ATOMIC_ACQUIRE);
}

static unsigned bucket(uint64_t h) { return (unsigned)((h * 0x9e3779b97f4a7c15ull) >> 56) % BUCKETS; }

static const void *chain_find(const void *pNext, VkStructureType t)
{
    for (const VkBaseInStructure *b = pNext; b; b = b->pNext)
        if (b->sType == t) return b;
    return NULL;
}

/* ---- modules ---- */

static void record(vkb_errata_unwrit *s, int imitate, VkShaderModule m, const uint32_t *code, size_t size)
{
    int frag = 0;
    uint32_t locs = vkb_spv_out_locations(code, size, &frag);
    if (!frag) return;
    mod_rec *r = calloc(1, sizeof(*r));
    if (!r) return; /* not known = left as it is */
    if (imitate && (r->code = malloc(size))) memcpy(r->code, code, size), r->size = size;
    r->h = (uint64_t)(uintptr_t)m;
    r->app = vkb_spv_app_hash(code, size);
    r->locs = locs;
    table *t = &s->tab[imitate];
    pthread_mutex_lock(&t->lock);
    unsigned k = bucket(r->h);
    r->next = t->b[k];
    t->b[k] = r;
    pthread_mutex_unlock(&t->lock);
}

static void forget(vkb_errata_unwrit *s, int imitate, VkShaderModule m)
{
    table *t = &s->tab[imitate];
    uint64_t h = (uint64_t)(uintptr_t)m;
    pthread_mutex_lock(&t->lock);
    for (mod_rec **p = &t->b[bucket(h)]; *p; p = &(*p)->next)
        if ((*p)->h == h) {
            mod_rec *r = *p;
            *p = r->next;
            free(r->code);
            free(r);
            break;
        }
    pthread_mutex_unlock(&t->lock);
}

/* 1 with *locs, *app (and for the imitation a copy of the code in *code) when the module is a known fragment module */
static int lookup(vkb_errata_unwrit *s, int imitate, VkShaderModule m, uint32_t *locs, uint64_t *app, uint32_t **code, size_t *size)
{
    table *t = &s->tab[imitate];
    uint64_t h = (uint64_t)(uintptr_t)m;
    int found = 0;
    pthread_mutex_lock(&t->lock);
    for (mod_rec *r = t->b[bucket(h)]; r; r = r->next)
        if (r->h == h) {
            found = 1, *locs = r->locs, *app = r->app;
            if (code && r->code && (*code = malloc(r->size))) memcpy(*code, r->code, r->size), *size = r->size;
            break;
        }
    pthread_mutex_unlock(&t->lock);
    return found;
}

static VkResult module_call(int imitate, VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out)
{
    vkb_errata_unwrit *s = state();
    VkResult r = (imitate ? s->imi_mod : s->fix_mod)(d, ci, a, out);
    if (r == VK_SUCCESS && ci && ci->pCode) record(s, imitate, *out, ci->pCode, ci->codeSize);
    return r;
}

static void dmodule_call(int imitate, VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a)
{
    vkb_errata_unwrit *s = state();
    if (m) forget(s, imitate, m);
    (imitate ? s->imi_dmod : s->fix_dmod)(d, m, a);
}

/* ---- pipelines ---- */

enum { P_SKIP, P_DYN, P_UNKNOWN, P_OK };

typedef struct shape {
    uint32_t need;  /* attachments made unwritten (the fix) / given zeros (the imitation) */
    uint32_t locs;  /* the fragment outputs' Locations */
    uint32_t natt;
    int nofs;
    uint64_t app;
    uint32_t *code; /* the imitation's: the fragment module's code (owned) */
    size_t size;
    VkShaderModuleCreateInfo *inl;
    uint32_t stage;
} shape;

static int has_dyn(const VkGraphicsPipelineCreateInfo *p, VkDynamicState want)
{
    const VkPipelineDynamicStateCreateInfo *d = p->pDynamicState;
    for (uint32_t i = 0; d && d->pDynamicStates && i < d->dynamicStateCount; i++)
        if (d->pDynamicStates[i] == want) return 1;
    return 0;
}

static int int_format(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_B8G8R8A8_UINT: case VK_FORMAT_B8G8R8A8_SINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2R10G10B10_UINT_PACK32: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R64_UINT: case VK_FORMAT_R64_SINT:
        return 1;
    default:
        return 0;
    }
}

/* What a pipeline's colour attachments get from its fragment shader: P_OK with sh->need (the attachments it may write that no
 * output covers), or why it is left alone. imitate: the imitation's view (only attachments it can give a float zero). */
static int classify(vkb_errata_unwrit *s, int imitate, const VkGraphicsPipelineCreateInfo *p, shape *sh)
{
    memset(sh, 0, sizeof(*sh));
    const VkPipelineColorBlendStateCreateInfo *cb = p->pColorBlendState;
    if ((p->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) || chain_find(p->pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) ||
        chain_find(p->pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR))
        return P_SKIP;
    if (!cb || !cb->attachmentCount || !cb->pAttachments || !p->pStages || p->stageCount > MAX_STAGES) return P_SKIP;
    if (p->pRasterizationState && p->pRasterizationState->rasterizerDiscardEnable &&
        !has_dyn(p, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE))
        return P_SKIP;
    if (chain_find(p->pNext, VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR)) return P_SKIP;
    if (has_dyn(p, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT)) return P_DYN;
    sh->natt = cb->attachmentCount;
    int fs = -1;
    for (uint32_t k = 0; k < p->stageCount; k++)
        if (p->pStages[k].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs = (int)k;
    if (fs < 0) {
        if (imitate) return P_SKIP; /* nothing to give zeros with */
        sh->nofs = 1, sh->locs = 0;
    } else {
        const VkPipelineShaderStageCreateInfo *st = &p->pStages[fs];
        sh->stage = (uint32_t)fs;
        sh->inl = (VkShaderModuleCreateInfo *)chain_find(st->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        if (sh->inl && sh->inl->pCode) {
            int frag = 0;
            sh->locs = vkb_spv_out_locations(sh->inl->pCode, sh->inl->codeSize, &frag);
            sh->app = vkb_spv_app_hash(sh->inl->pCode, sh->inl->codeSize);
            if (imitate && (sh->code = malloc(sh->inl->codeSize))) memcpy(sh->code, sh->inl->pCode, sh->inl->codeSize), sh->size = sh->inl->codeSize;
        } else if (!st->module || !lookup(s, imitate, st->module, &sh->locs, &sh->app, imitate ? &sh->code : NULL, &sh->size)) {
            return P_UNKNOWN;
        }
    }
    const VkPipelineRenderingCreateInfo *ri = p->renderPass ? NULL : chain_find(p->pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    for (uint32_t i = 0; i < cb->attachmentCount && i < MAX_ATT; i++) {
        const VkPipelineColorBlendAttachmentState *a = &cb->pAttachments[i];
        if (sh->locs >> i & 1) continue;
        if (imitate) {
            if (!a->colorWriteMask || !ri || i >= ri->colorAttachmentCount || !ri->pColorAttachmentFormats ||
                ri->pColorAttachmentFormats[i] == VK_FORMAT_UNDEFINED || int_format(ri->pColorAttachmentFormats[i]))
                continue;
        } else if (!a->colorWriteMask && !a->blendEnable) {
            continue;
        }
        sh->need |= 1u << i;
    }
    if (!sh->need) free(sh->code), sh->code = NULL;
    return P_OK;
}

static void shape_text(const VkGraphicsPipelineCreateInfo *p, const shape *sh, char *buf, size_t cap)
{
    size_t o = 0;
    o += (size_t)snprintf(buf + o, cap - o, "{");
    for (uint32_t i = 0; i < MAX_ATT && o < cap; i++)
        if (sh->need >> i & 1) o += (size_t)snprintf(buf + o, cap - o, "%s%u", o > 1 ? "," : "", i);
    const VkPipelineRenderingCreateInfo *ri = p->renderPass ? NULL : chain_find(p->pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    if (o < cap) o += (size_t)snprintf(buf + o, cap - o, "} of %u [", sh->natt);
    if (p->renderPass) {
        if (o < cap) o += (size_t)snprintf(buf + o, cap - o, "render pass");
    } else if (ri) {
        for (uint32_t i = 0; i < ri->colorAttachmentCount && ri->pColorAttachmentFormats && o < cap; i++)
            o += (size_t)snprintf(buf + o, cap - o, "%s%u", i ? "," : "fmt ", (unsigned)ri->pColorAttachmentFormats[i]);
        if (o < cap && ri->depthAttachmentFormat) o += (size_t)snprintf(buf + o, cap - o, " d%u", (unsigned)ri->depthAttachmentFormat);
    }
    if (o < cap) o += (size_t)snprintf(buf + o, cap - o, "] masks");
    for (uint32_t i = 0; i < sh->natt && i < MAX_ATT && o < cap; i++)
        o += (size_t)snprintf(buf + o, cap - o, "%s%x%s", i ? "," : " ", p->pColorBlendState->pAttachments[i].colorWriteMask,
                              p->pColorBlendState->pAttachments[i].blendEnable ? "b" : "");
    if (o < cap) {
        if (sh->nofs)
            snprintf(buf + o, cap - o, "; no fragment shader");
        else
            snprintf(buf + o, cap - o, "; fragment module h-%016llx (Locations 0x%x)", (unsigned long long)sh->app, sh->locs);
    }
}

/* each distinct shape once (the first LOG_INFO_MAX at info level) */
static void log_shape(vkb_errata_unwrit *s, const VkGraphicsPipelineCreateInfo *p, const shape *sh)
{
    const VkPipelineRenderingCreateInfo *ri = p->renderPass ? NULL : chain_find(p->pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    uint64_t k = 1469598103934665603ull;
#define MIX(v) (k = (k ^ (uint64_t)(v)) * 1099511628211ull)
    MIX(sh->need), MIX(sh->natt), MIX(sh->app), MIX(sh->nofs), MIX(p->renderPass != VK_NULL_HANDLE);
    for (uint32_t i = 0; ri && ri->pColorAttachmentFormats && i < ri->colorAttachmentCount; i++) MIX(ri->pColorAttachmentFormats[i]);
    if (ri) MIX(ri->depthAttachmentFormat);
#undef MIX
    if (!k) k = 1;
    int fresh = 1;
    pthread_mutex_lock(&s->shape_lock);
    unsigned b = (unsigned)(k % SHAPES);
    for (unsigned j = 0; j < SHAPES; j++) {
        uint64_t *slot = &s->shapes[(b + j) % SHAPES];
        if (*slot == k) { fresh = 0; break; }
        if (!*slot) { *slot = k; break; }
    }
    pthread_mutex_unlock(&s->shape_lock);
    if (!fresh) return;
    unsigned long n = __atomic_fetch_add(&s->logged, 1, __ATOMIC_RELAXED);
    if (n >= LOG_INFO_MAX && vkb_log_level() < VKB_LOG_DEBUG) return;
    char t[512];
    shape_text(p, sh, t, sizeof(t));
    vkb_log(n < LOG_INFO_MAX ? VKB_LOG_INFO : VKB_LOG_DEBUG, "errata: unwritten_rt: colour attachment(s) %s: no output -> write mask 0, blend off%s", t,
            n == LOG_INFO_MAX - 1 ? " (further shapes at debug level)" : "");
}

static VkResult gfx_fix(vkb_errata_unwrit *s, VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                        const VkAllocationCallbacks *a, VkPipeline *out)
{
    uint32_t nchg = 0, natt = 0;
    shape sh;
    for (uint32_t i = 0; i < n; i++) {
        int r = classify(s, 0, &ci[i], &sh);
        if (r == P_DYN) __atomic_add_fetch(&s->dyn_left, 1, __ATOMIC_RELAXED);
        if (r == P_UNKNOWN) __atomic_add_fetch(&s->unknown_left, 1, __ATOMIC_RELAXED);
        if (r == P_OK && sh.need) nchg++, natt += sh.natt < MAX_ATT ? sh.natt : MAX_ATT;
    }
    if (!nchg) return s->fix_gfx(d, c, n, ci, a, out); /* the app's create info itself: byte-identical */
    VkGraphicsPipelineCreateInfo *cc = malloc(n * sizeof(*cc));
    VkPipelineColorBlendStateCreateInfo *cbs = malloc(nchg * sizeof(*cbs));
    VkPipelineColorBlendAttachmentState *att = malloc((natt ? natt : 1) * sizeof(*att));
    if (!cc || !cbs || !att) {
        free(cc), free(cbs), free(att);
        VKB_WARN("errata: unwritten_rt: out of memory; %u pipeline(s) made as they were", nchg);
        return s->fix_gfx(d, c, n, ci, a, out);
    }
    memcpy(cc, ci, n * sizeof(*cc));
    uint32_t kc = 0, ka = 0;
    unsigned long before = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (classify(s, 0, &ci[i], &sh) != P_OK || !sh.need) continue;
        const VkPipelineColorBlendStateCreateInfo *cb = ci[i].pColorBlendState;
        uint32_t na = cb->attachmentCount < MAX_ATT ? cb->attachmentCount : MAX_ATT;
        if (cb->attachmentCount > MAX_ATT) continue; /* (never: more than 32 colour attachments) */
        cbs[kc] = *cb;
        memcpy(att + ka, cb->pAttachments, na * sizeof(*att));
        for (uint32_t j = 0; j < na; j++)
            if (sh.need >> j & 1) att[ka + j].colorWriteMask = 0, att[ka + j].blendEnable = VK_FALSE;
        cbs[kc].pAttachments = att + ka;
        cc[i].pColorBlendState = &cbs[kc];
        kc++, ka += na;
        __atomic_add_fetch(&s->atts, (unsigned long)__builtin_popcount(sh.need), __ATOMIC_RELAXED);
        if (sh.nofs) __atomic_add_fetch(&s->nofs, 1, __ATOMIC_RELAXED);
        before = __atomic_fetch_add(&s->pipelines, 1, __ATOMIC_RELAXED);
        log_shape(s, &ci[i], &sh);
        unsigned long now = before + 1;
        if (!(now & (now - 1)))
            VKB_INFO("errata: unwritten_rt: %lu pipeline(s) so far, %lu colour attachment(s) with no fragment output made unwritten",
                     now, __atomic_load_n(&s->atts, __ATOMIC_RELAXED));
    }
    VkResult res = s->fix_gfx(d, c, n, cc, a, out);
    free(cc), free(cbs), free(att);
    return res;
}

static VkResult gfx_imitate(vkb_errata_unwrit *s, VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                            const VkAllocationCallbacks *a, VkPipeline *out)
{
    VkGraphicsPipelineCreateInfo *cc = NULL;
    VkPipelineShaderStageCreateInfo *ss = NULL;
    VkShaderModule temp[64] = {0};
    struct { VkShaderModuleCreateInfo *inl; const uint32_t *code; size_t size; uint32_t *nc; } inls[64];
    uint32_t nt = 0, ni = 0;
    shape sh;
    for (uint32_t i = 0; i < n && nt < 64 && ni < 64; i++) {
        if (classify(s, 1, &ci[i], &sh) != P_OK || !sh.need || !sh.code) {
            free(sh.code);
            continue;
        }
        uint32_t *nc = NULL;
        size_t ns = 0;
        int r = vkb_spv_add_zero_outputs(sh.code, sh.size, sh.need, &nc, &ns);
        free(sh.code);
        if (r != 1) continue;
        if (!cc) {
            cc = malloc(n * sizeof(*cc)), ss = malloc((size_t)n * MAX_STAGES * sizeof(*ss));
            if (!cc || !ss) {
                free(nc);
                break;
            }
            memcpy(cc, ci, n * sizeof(*cc));
        }
        __atomic_add_fetch(&s->imitated, 1, __ATOMIC_RELAXED);
        VKB_WARN("errata: unwritten_rt imitation: colour attachment(s) mask 0x%x get 0 from fragment module h-%016llx (the G925's zeros)",
                 sh.need, (unsigned long long)sh.app);
        if (sh.inl) {
            inls[ni].inl = sh.inl, inls[ni].code = sh.inl->pCode, inls[ni].size = sh.inl->codeSize, inls[ni].nc = nc;
            sh.inl->pCode = nc, sh.inl->codeSize = ns;
            ni++;
            continue;
        }
        VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, ns, nc};
        VkResult mr = s->imi_mod(d, &mci, NULL, &temp[nt]);
        free(nc);
        if (mr != VK_SUCCESS) continue;
        VkPipelineShaderStageCreateInfo *dst = ss + (size_t)i * MAX_STAGES;
        memcpy(dst, ci[i].pStages, ci[i].stageCount * sizeof(*dst));
        dst[sh.stage].module = temp[nt++];
        cc[i].pStages = dst;
    }
    VkResult res = cc ? s->imi_gfx(d, c, n, cc, a, out) : s->imi_gfx(d, c, n, ci, a, out);
    for (uint32_t k = 0; k < ni; k++) inls[k].inl->pCode = inls[k].code, inls[k].inl->codeSize = inls[k].size, free(inls[k].nc);
    for (uint32_t k = 0; k < nt; k++) s->imi_dmod(d, temp[k], NULL);
    free(cc), free(ss);
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL uw_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                            VkShaderModule *out)
{
    return module_call(0, d, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL uwi_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                             VkShaderModule *out)
{
    return module_call(1, d, ci, a, out);
}

static VKAPI_ATTR void VKAPI_CALL uw_DestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) { dmodule_call(0, d, m, a); }

static VKAPI_ATTR void VKAPI_CALL uwi_DestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) { dmodule_call(1, d, m, a); }

static VKAPI_ATTR VkResult VKAPI_CALL uw_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                 const VkAllocationCallbacks *a, VkPipeline *out)
{
    return gfx_fix(state(), d, c, n, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL uwi_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                  const VkAllocationCallbacks *a, VkPipeline *out)
{
    return gfx_imitate(state(), d, c, n, ci, a, out);
}

static vkb_errata_unwrit *get_state(vkb_errata_dev *e)
{
    if (!e->unwrit && (e->unwrit = calloc(1, sizeof(*e->unwrit)))) {
        for (int i = 0; i < 2; i++) pthread_mutex_init(&e->unwrit->tab[i].lock, NULL);
        pthread_mutex_init(&e->unwrit->shape_lock, NULL);
    }
    return e->unwrit;
}

static int hookable(vkb_srv_table *t)
{
    return t->real.vkCreateShaderModule && t->real.vkDestroyShaderModule && t->real.vkCreateGraphicsPipelines;
}

void vkb_errata_unwrit_install(vkb_srv_table *t, vkb_errata_dev *e)
{
    vkb_errata_unwrit *s = get_state(e);
    if (!s || !hookable(t)) return;
    s->fix_mod = t->real.vkCreateShaderModule;
    s->fix_dmod = t->real.vkDestroyShaderModule;
    s->fix_gfx = t->real.vkCreateGraphicsPipelines;
    if (!s->imi_mod) s->imi_mod = s->fix_mod, s->imi_dmod = s->fix_dmod, s->imi_gfx = s->fix_gfx;
    ERRATA_HOOK(t, vkCreateShaderModule, uw_CreateShaderModule);
    ERRATA_HOOK(t, vkDestroyShaderModule, uw_DestroyShaderModule);
    ERRATA_HOOK(t, vkCreateGraphicsPipelines, uw_CreateGraphicsPipelines);
    if (!e->probe) __atomic_store_n(&last_state, s, __ATOMIC_RELEASE);
}

void vkb_errata_unwrit_imitate(vkb_srv_table *t, vkb_errata_dev *e)
{
    vkb_errata_unwrit *s = get_state(e);
    if (!s || !hookable(t)) return;
    s->imi_mod = t->real.vkCreateShaderModule;
    s->imi_dmod = t->real.vkDestroyShaderModule;
    s->imi_gfx = t->real.vkCreateGraphicsPipelines;
    if (!s->fix_mod) s->fix_mod = s->imi_mod, s->fix_dmod = s->imi_dmod, s->fix_gfx = s->imi_gfx;
    ERRATA_HOOK(t, vkCreateShaderModule, uwi_CreateShaderModule);
    ERRATA_HOOK(t, vkDestroyShaderModule, uwi_DestroyShaderModule);
    ERRATA_HOOK(t, vkCreateGraphicsPipelines, uwi_CreateGraphicsPipelines);
    if (!e->probe) __atomic_store_n(&last_state, s, __ATOMIC_RELEASE);
}

void vkb_errata_unwrit_destroy(vkb_srv_table *t, vkb_errata_dev *e)
{
    vkb_errata_unwrit *s = e->unwrit;
    if (!s) return;
    if ((e->on >> VKB_ERRATUM_UNWRITTEN_RT & 1) && !e->probe)
        VKB_INFO("errata: unwritten_rt: device %u: %lu pipeline(s), %lu colour attachment(s) with no fragment output made unwritten "
                 "(%lu pipeline(s) with no fragment shader); left as they were: %lu with a dynamic write mask, %lu with a fragment "
                 "module not seen made",
                 t->id, s->pipelines, s->atts, s->nofs, s->dyn_left, s->unknown_left);
    if ((e->imitated >> VKB_ERRATUM_UNWRITTEN_RT & 1) && !e->probe)
        VKB_INFO("errata: unwritten_rt: device %u: the imitation gave zeros in %lu pipeline(s)", t->id, s->imitated);
    for (int i = 0; i < 2; i++)
        for (unsigned k = 0; k < BUCKETS; k++)
            for (mod_rec *r = s->tab[i].b[k], *nx; r; r = nx) {
                nx = r->next;
                free(r->code);
                free(r);
            }
    memset(s->tab, 0, sizeof(s->tab));
    for (int i = 0; i < 2; i++) pthread_mutex_init(&s->tab[i].lock, NULL);
    e->unwrit = NULL;
    if (e->probe || __atomic_load_n(&last_state, __ATOMIC_ACQUIRE) != s) free(s);
}
