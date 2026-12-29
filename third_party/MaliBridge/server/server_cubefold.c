/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * cubefold: single-pass cube-map geometry shaders drawn as multiview, without the geometry stage.
 *
 * What was shown (Mali-G925, Lies of P's D3D11 title): 86 % of the GPU's time in 128x128
 * depth cube passes, 44.7 ms each, ~3 a frame, 6.4 fps: Unreal's one-pass point-light shadows draw every mesh through a geometry
 * shader that writes the triangle into all six faces (Layer = face), and Mali has no geometry hardware (the driver emulates it).
 *
 * The fix, outermost on a device (the handles here are the client's, as in the command streams):
 *   vkCreateGraphicsPipelines   a pipeline with such a geometry stage is made as asked (the app's handle, unchanged for every layer
 *                               beneath) and, when spirv_cubefold.c proves the fold exact, once more as a twin: the vertex shader
 *                               that runs the geometry shader's per-vertex code for face ViewIndex, no geometry stage, view mask
 *                               (1 << K) - 1. A z-plane cull is dropped only with depth clipping on (no depth clamp, no clip-off).
 *   the command stream          before a command buffer replays (server_conn.c), its plan from its own stream: a secondary that
 *                               inherits dynamic rendering, and every rendering, goes multiview when every draw in it draws a folded
 *                               pipeline (same K), nothing in it counts queries or timestamps or transform feedback, and every
 *                               vkCmdClearAttachments rect covers layers 0..K-1. A rendering of secondaries goes multiview when
 *                               every secondary it executes is multiview (their plans exist: they ended earlier); mixed: split
 *                               into parts at the boundaries (later parts load, every part stores).
 *   vkBeginCommandBuffer / vkCmdBeginRendering   the view mask set; vkCmdBindPipeline   the twin bound inside a multiview part;
 *   vkCmdClearAttachments       layers 0..K-1 -> layer 0 of every view; vkCmdExecuteCommands   the split.
 *   vkCreateDescriptorSetLayout bindings visible to the geometry stage are made visible to the vertex stage too (the folded code
 *                               reads them there; the stage bits are invisible to the app).
 * Default on wherever multiview could be turned on at vkCreateDevice (it is required in Vulkan 1.1); VKBRIDGE_CUBE_FOLD=0 off.
 * Cost for everything else: one look for a geometry stage per pipeline create and the stage bits of layouts; the command-buffer
 * hooks and the stream scan start with the first folded pipeline.
 * Lines: each folded / refused pipeline (the first 16), the first multiview rendering, a device's totals at its end.
 * Our own code from the Vulkan and SPIR-V specifications.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"
#include "spirv_cubefold.h"
#include "vkb_gen.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CF_SPLIT 0x80000000u
#define MAXRUN 64

enum { CLIP_ON, CLIP_OFF, CLIP_DYN, CLAMP_DYN };

typedef struct cf_pipe {
    VkPipeline app, mv;
    uint32_t k;
    uint32_t clip;  /* CLIP_ON; CLIP_DYN / CLAMP_DYN: a face cull tests z planes and depth clipping is dynamic state, checked per draw */
    struct cf_pipe *next;
} cf_pipe;

typedef struct cf_cb {
    VkCommandBuffer cb;
    uint32_t dev;
    uint32_t sec_k;          /* a secondary drawn as multiview with this many views */
    uint32_t nrend, *rend;   /* the plan of each rendering it begins: 0, K, or CF_SPLIT */
    uint32_t cursor;         /* the next rendering */
    uint32_t mode;           /* views of the rendering (or secondary) being recorded, 0: as asked */
    VkPipeline bound;        /* the app's graphics pipeline bound last */
    /* a split rendering: the app's info kept, begun part by part at vkCmdExecuteCommands */
    int split, part_open, parts;
    uint32_t part_mode;
    VkRenderingInfo app;
    VkRenderingAttachmentInfo col[8], dep, sten;
    struct cf_cb *next;
} cf_cb;

typedef struct cf_dev {
    vkb_srv_table *t;
    int on, live, layout_refused;
    uint32_t max_views;
    PFN_vkCreateGraphicsPipelines cgp;
    PFN_vkCreateShaderModule csm;
    PFN_vkDestroyShaderModule dsm;
    PFN_vkDestroyPipeline dp;
    PFN_vkCreateDescriptorSetLayout cdsl;
    PFN_vkBeginCommandBuffer begin;
    PFN_vkCmdBeginRendering br;
    PFN_vkCmdEndRendering er;
    PFN_vkCmdBindPipeline bind;
    PFN_vkCmdExecuteCommands exec;
    PFN_vkCmdClearAttachments clear;
    PFN_vkFreeCommandBuffers free_cbs;
    uint64_t mods_seen;
    uint64_t folded, refused, mv_rend, mv_sec, split, kept_mixed, said;
} cf_dev;

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static cf_dev *devs[VKB_MAX_TABLES];
int vkb_cubefold_live[VKB_MAX_TABLES];
#define PB 1024
static cf_pipe *pipes[PB];
#define CB 4096
static cf_cb *cbs[CB];
/* the client's shader modules' code (a reference into the shared code store, no copy), for the stages a fold reads */
typedef struct cf_mod {
    VkShaderModule m;
    uint32_t dev;
    vkb_code *code;
    struct cf_mod *next;
} cf_mod;
#define MB 4096
static cf_mod *mods[MB];

static unsigned hk(uint64_t k, unsigned n)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (unsigned)k & (n - 1);
}

static cf_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < VKB_MAX_TABLES ? devs[t->id] : NULL;
}

/* The command-buffer hooks are in the table from the device's creation (no entry is written while other threads call through
 * it); until the device's first fold each is this one relaxed load and the call beneath. */
static inline int cf_idle(const cf_dev *d) { return !__atomic_load_n(&d->live, __ATOMIC_RELAXED); }

/* under lk */
static const cf_pipe *pipe_find(VkPipeline p)
{
    for (cf_pipe *r = pipes[hk((uint64_t)(uintptr_t)p, PB)]; r; r = r->next)
        if (r->app == p) return r;
    return NULL;
}

static cf_cb *cb_find(VkCommandBuffer c)
{
    for (cf_cb *r = cbs[hk((uint64_t)(uintptr_t)c, CB)]; r; r = r->next)
        if (r->cb == c) return r;
    return NULL;
}

static void cb_drop(VkCommandBuffer c)
{
    cf_cb **pp = &cbs[hk((uint64_t)(uintptr_t)c, CB)];
    while (*pp && (*pp)->cb != c) pp = &(*pp)->next;
    cf_cb *r = *pp;
    if (!r) return;
    *pp = r->next;
    free(r->rend);
    free(r);
}

static uint32_t mask_of(uint32_t k) { return k >= 32 ? 0xffffffffu : (1u << k) - 1; }

/* ------------------------------------------------------------------ pipelines */

static int has_dyn(const VkGraphicsPipelineCreateInfo *ci, VkDynamicState s)
{
    if (!ci->pDynamicState) return 0;
    for (uint32_t i = 0; i < ci->pDynamicState->dynamicStateCount; i++)
        if (ci->pDynamicState->pDynamicStates[i] == s) return 1;
    return 0;
}

/* Depth clipping of a pipeline (VK_EXT_depth_clip_enable: without its struct, clipping is !depthClampEnable; with it, the struct says,
 * whatever the clamp): CLIP_ON, CLIP_OFF, or dynamic (CLIP_DYN: vkCmdSetDepthClipEnableEXT decides; CLAMP_DYN: no struct and a dynamic
 * clamp, vkCmdSetDepthClampEnableEXT decides). A dropped z-plane cull is exact only with clipping on at the draw: with it off, a
 * culled triangle in front of the near plane is drawn at depth 0 and one beyond the far plane at 1 (clamped), and LoP's culls test both. */
static uint32_t depth_clip(const VkGraphicsPipelineCreateInfo *ci, char *how, size_t hn)
{
    const VkPipelineRasterizationStateCreateInfo *rs = ci->pRasterizationState;
    int st = -1;
    for (const VkBaseInStructure *b = rs ? rs->pNext : NULL; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT)
            st = ((const VkPipelineRasterizationDepthClipStateCreateInfoEXT *)b)->depthClipEnable != 0;
    int dclip = has_dyn(ci, VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT), dclamp = has_dyn(ci, VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT);
    snprintf(how, hn, "clamp %d%s, clip struct %s%s", rs ? (int)rs->depthClampEnable : -1, dclamp ? " (dynamic)" : "",
             st < 0 ? "none" : st ? "on" : "off", dclip ? ", clip dynamic" : "");
    if (!rs) return CLIP_OFF;
    if (dclip) return CLIP_DYN;
    if (st >= 0) return st ? CLIP_ON : CLIP_OFF;
    if (dclamp) return CLAMP_DYN;
    return rs->depthClampEnable ? CLIP_OFF : CLIP_ON;
}

static void say_refused(cf_dev *d, VkPipeline p, const char *why)
{
    d->refused++;
    if (__atomic_add_fetch(&d->said, 1, __ATOMIC_RELAXED) <= 16)
        VKB_INFO("cube fold: pipeline %p left as it is: %s", (void *)p, why);
}

static void go_live(cf_dev *d);

/* a stage's SPIR-V: the client's module as this layer saw it made, or inline */
static int stage_code(cf_dev *d, const VkPipelineShaderStageCreateInfo *st, const uint32_t **code, size_t *size, vkb_code **ref)
{
    (void)d;
    if (st->module) {
        vkb_code *c = NULL;
        pthread_mutex_lock(&lk);
        for (cf_mod *r = mods[hk((uint64_t)(uintptr_t)st->module, MB)]; r; r = r->next)
            if (r->m == st->module) c = vkb_code_ref(r->code);
        pthread_mutex_unlock(&lk);
        if (!c) return 0;
        *ref = c;
        *code = vkb_code_words(c);
        *size = vkb_code_size(c);
        return 1;
    }
    for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            *code = ((const VkShaderModuleCreateInfo *)b)->pCode;
            *size = ((const VkShaderModuleCreateInfo *)b)->codeSize;
            return 1;
        }
    return 0;
}

static void try_fold(cf_dev *d, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci, VkPipeline app)
{
    int vs = -1, gs = -1, fs = -1;
    for (uint32_t s = 0; s < ci->stageCount; s++) {
        VkShaderStageFlagBits st = ci->pStages[s].stage;
        if (st == VK_SHADER_STAGE_VERTEX_BIT) vs = (int)s;
        else if (st == VK_SHADER_STAGE_GEOMETRY_BIT) gs = (int)s;
        else if (st == VK_SHADER_STAGE_FRAGMENT_BIT) fs = (int)s;
        else return say_refused(d, app, "a tessellation stage");
    }
    if (vs < 0) return;
    if (d->layout_refused) return say_refused(d, app, "a descriptor set layout refused the vertex stage bit");
    if (ci->renderPass) return say_refused(d, app, "a render pass object (not dynamic rendering)");
    if (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) return say_refused(d, app, "a pipeline library");
    VkPipelineRenderingCreateInfo *pri = NULL;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) pri = (VkPipelineRenderingCreateInfo *)b;
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) return say_refused(d, app, "pipeline libraries");
    }
    if (!pri || pri->viewMask) return say_refused(d, app, pri ? "already multiview" : "no VkPipelineRenderingCreateInfo");
    const VkSpecializationInfo *gspec = ci->pStages[gs].pSpecializationInfo;
    if (gspec && gspec->mapEntryCount) return say_refused(d, app, "geometry stage specialization constants");
    const uint32_t *vc = NULL, *gc = NULL, *fc = NULL;
    size_t vn = 0, gn = 0, fn = 0;
    vkb_code *refs[3] = {NULL, NULL, NULL};
    int got = stage_code(d, &ci->pStages[vs], &vc, &vn, &refs[0]) && stage_code(d, &ci->pStages[gs], &gc, &gn, &refs[1]) &&
              (fs < 0 || stage_code(d, &ci->pStages[fs], &fc, &fn, &refs[2]));
    vkb_cubefold_result r;
    size_t on = 0;
    uint32_t *code = got ? vkb_cubefold_vs(vc, vn, gc, gn, d->max_views, &on, &r) : NULL;
    uint32_t *fc_copy = NULL;
    size_t fn_copy = 0;
    if (code && fs >= 0 && (fc_copy = malloc(fn ? fn : 4))) memcpy(fc_copy, fc, fn), fn_copy = fn;
    for (int i = 0; i < 3; i++)
        if (refs[i]) vkb_code_unref(refs[i]);
    if (code && fs >= 0 && !fc_copy) {
        free(code);
        code = NULL;
        snprintf(r.why, sizeof(r.why), "out of memory");
    }
    if (!got) {
        char why[160];
        snprintf(why, sizeof(why), "shader code not at hand (modules %p %p; %llu modules seen made)", (void *)ci->pStages[vs].module,
                 (void *)ci->pStages[gs].module, (unsigned long long)d->mods_seen);
        return say_refused(d, app, why);
    }
    if (!code) {
        free(fc_copy);
        return say_refused(d, app, r.why);
    }
    char how[96];
    uint32_t clip = r.uses_z ? depth_clip(ci, how, sizeof(how)) : CLIP_ON;
    if (clip == CLIP_OFF) {
        free(code);
        char why[200];
        snprintf(why, sizeof(why), "depth clipping off (%s) and the face culls test the %s plane%s", how,
                 r.uses_z == 3 ? "near and far" : r.uses_z == 2 ? "far" : "near", r.uses_z == 3 ? "s" : "");
        return say_refused(d, app, why);
    }
    /* a fragment shader that reads Layer reads the view instead (the face the geometry shader wrote) */
    uint32_t *fcode = NULL;
    size_t fon = 0;
    if (fs >= 0 && !vkb_cubefold_fs_ok(fc_copy, fn_copy)) {
        fcode = vkb_cubefold_fs_layer(fc_copy, fn_copy, &fon);
        if (!fcode) {
            free(code);
            return say_refused(d, app, "the fragment shader reads ViewIndex, or Layer in a form not handled");
        }
    }
    free(fc_copy);
    VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, on, code};
    VkShaderModule mod = VK_NULL_HANDLE, fmod = VK_NULL_HANDLE;
    VkResult mr = d->csm(device, &mci, NULL, &mod);
    free(code);
    if (mr == VK_SUCCESS && fcode) {
        VkShaderModuleCreateInfo fci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, fon, fcode};
        if (d->csm(device, &fci, NULL, &fmod) != VK_SUCCESS) {
            d->dsm(device, mod, NULL);
            mr = VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    free(fcode);
    if (mr != VK_SUCCESS) return say_refused(d, app, "its vertex or fragment shader module refused");
    VkPipelineShaderStageCreateInfo st[3];
    uint32_t ns = 0;
    for (uint32_t s = 0; s < ci->stageCount; s++) {
        if ((int)s == gs) continue;
        st[ns] = ci->pStages[s];
        if ((int)s == vs) st[ns].module = mod, st[ns].pNext = NULL;
        if ((int)s == fs && fmod) st[ns].module = fmod, st[ns].pNext = NULL;
        ns++;
    }
    VkGraphicsPipelineCreateInfo twin = *ci;
    twin.stageCount = ns;
    twin.pStages = st;
    twin.flags &= ~(VkPipelineCreateFlags)(VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_DERIVATIVE_BIT);
    twin.basePipelineHandle = VK_NULL_HANDLE;
    twin.basePipelineIndex = -1;
    pri->viewMask = mask_of(r.k); /* the create info is the request's own copy: set for this call, put back after */
    VkPipeline mv = VK_NULL_HANDLE;
    VkResult pr = d->cgp(device, cache, 1, &twin, NULL, &mv);
    pri->viewMask = 0;
    d->dsm(device, mod, NULL);
    if (fmod) d->dsm(device, fmod, NULL);
    if (pr != VK_SUCCESS || !mv) return say_refused(d, app, "its multiview twin refused by the driver");
    cf_pipe *rec = calloc(1, sizeof(*rec));
    if (!rec) return;
    rec->app = app, rec->mv = mv, rec->k = r.k, rec->clip = clip;
    pthread_mutex_lock(&lk);
    unsigned h = hk((uint64_t)(uintptr_t)app, PB);
    rec->next = pipes[h];
    pipes[h] = rec;
    d->folded++;
    pthread_mutex_unlock(&lk);
    if (d->folded <= 16)
        VKB_INFO("cube fold: pipeline %p folded (%u faces as views, %u face cull(s) dropped%s%s): multiview twin %p", (void *)app, r.k, r.culled,
                 !r.uses_z ? "" : clip == CLIP_ON ? ", depth clip on" : clip == CLIP_DYN ? ", depth clip dynamic: checked per draw" :
                 ", depth clamp dynamic: checked per draw", fmod ? ", Layer read as the view" : "", (void *)mv);
    go_live(d);
}

static VKAPI_ATTR VkResult VKAPI_CALL cf_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                                const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *al,
                                                                VkPipeline *out)
{
    cf_dev *d = cur();
    /* The layers beneath edit create infos in place (stages swapped for rewritten modules, chains taken, vertex input
     * changed): a pipeline with a geometry stage is copied first (the wire encoder; decoded again for the twin). */
    vkb_enc *copies = NULL;
    for (uint32_t i = 0; i < n; i++) {
        int geom = 0;
        for (uint32_t s = 0; s < ci[i].stageCount; s++) geom |= ci[i].pStages[s].stage == VK_SHADER_STAGE_GEOMETRY_BIT;
        if (!geom || d->layout_refused) continue;
        if (!copies && !(copies = calloc(n, sizeof(*copies)))) break;
        vkb_enc_init(&copies[i]);
        vkb_enc_VkGraphicsPipelineCreateInfo(&copies[i], &ci[i]);
    }
    VkResult r = d->cgp(device, cache, n, ci, al, out);
    for (uint32_t i = 0; copies && i < n; i++) {
        if (copies[i].buf && !copies[i].oom && (r >= 0 || r == VK_ERROR_INITIALIZATION_FAILED) && out[i]) {
            vkb_arena arena;
            memset(&arena, 0, sizeof(arena));
            vkb_dec dd;
            vkb_dec_init(&dd, copies[i].buf, copies[i].len, &arena, NULL, 0);
            VkGraphicsPipelineCreateInfo c;
            memset(&c, 0, sizeof(c));
            vkb_dec_VkGraphicsPipelineCreateInfo(&dd, &c);
            if (!dd.err) try_fold(d, device, cache, &c, out[i]);
            else say_refused(d, out[i], "its create info could not be copied");
            vkb_arena_free(&arena);
        }
        vkb_enc_free(&copies[i]);
    }
    free(copies);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL cf_DestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks *al)
{
    cf_dev *d = cur();
    if (cf_idle(d)) return d->dp(device, p, al);
    VkPipeline mv = VK_NULL_HANDLE;
    if (p) {
        pthread_mutex_lock(&lk);
        cf_pipe **pp = &pipes[hk((uint64_t)(uintptr_t)p, PB)];
        while (*pp && (*pp)->app != p) pp = &(*pp)->next;
        cf_pipe *rec = *pp;
        if (rec) {
            *pp = rec->next;
            mv = rec->mv;
            free(rec);
        }
        pthread_mutex_unlock(&lk);
    }
    if (mv) d->dp(device, mv, NULL);
    d->dp(device, p, al);
}

static VKAPI_ATTR VkResult VKAPI_CALL cf_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *al,
                                                            VkShaderModule *out)
{
    cf_dev *d = cur();
    VkResult r = d->csm(device, ci, al, out);
    if (r != VK_SUCCESS || !*out || !ci->pCode || ci->codeSize < 20) return r;
    cf_mod *m = calloc(1, sizeof(*m));
    if (m) m->code = vkb_code_put(ci->pCode, ci->codeSize);
    if (!m || !m->code) {
        free(m);
        return r;
    }
    m->m = *out;
    m->dev = d->t->id;
    d->mods_seen++;
    pthread_mutex_lock(&lk);
    unsigned h = hk((uint64_t)(uintptr_t)*out, MB);
    m->next = mods[h];
    mods[h] = m;
    pthread_mutex_unlock(&lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL cf_DestroyShaderModule(VkDevice device, VkShaderModule mod, const VkAllocationCallbacks *al)
{
    cf_dev *d = cur();
    cf_mod *gone = NULL;
    if (mod) {
        pthread_mutex_lock(&lk);
        cf_mod **pp = &mods[hk((uint64_t)(uintptr_t)mod, MB)];
        while (*pp && (*pp)->m != mod) pp = &(*pp)->next;
        if ((gone = *pp)) *pp = gone->next;
        pthread_mutex_unlock(&lk);
    }
    if (gone) {
        vkb_code_unref(gone->code);
        free(gone);
    }
    d->dsm(device, mod, al);
}

static VKAPI_ATTR VkResult VKAPI_CALL cf_CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *ci,
                                                                  const VkAllocationCallbacks *al, VkDescriptorSetLayout *out)
{
    cf_dev *d = cur();
    int want = 0;
    for (uint32_t i = 0; i < ci->bindingCount; i++)
        want |= (ci->pBindings[i].stageFlags & VK_SHADER_STAGE_GEOMETRY_BIT) && !(ci->pBindings[i].stageFlags & VK_SHADER_STAGE_VERTEX_BIT);
    if (!want) return d->cdsl(device, ci, al, out);
    VkDescriptorSetLayoutBinding *b = malloc(ci->bindingCount * sizeof(*b));
    if (!b) return d->cdsl(device, ci, al, out);
    memcpy(b, ci->pBindings, ci->bindingCount * sizeof(*b));
    for (uint32_t i = 0; i < ci->bindingCount; i++)
        if (b[i].stageFlags & VK_SHADER_STAGE_GEOMETRY_BIT) b[i].stageFlags |= VK_SHADER_STAGE_VERTEX_BIT;
    VkDescriptorSetLayoutCreateInfo c2 = *ci;
    c2.pBindings = b;
    VkResult r = d->cdsl(device, &c2, al, out);
    free(b);
    if (r != VK_SUCCESS) {
        r = d->cdsl(device, ci, al, out);
        if (r == VK_SUCCESS && !d->layout_refused) {
            d->layout_refused = 1;
            VKB_WARN("cube fold: a descriptor set layout refused the vertex stage bit on its geometry bindings: no fold on device %u", d->t->id);
        }
    }
    return r;
}

/* ------------------------------------------------------------------ command buffers */

static void bind_for(cf_dev *d, VkCommandBuffer c, const cf_cb *r)
{
    /* under lk: the variant of the bound pipeline that this part draws with */
    if (!r->bound) return;
    const cf_pipe *p = pipe_find(r->bound);
    if (!p) return;
    d->bind(c, VK_PIPELINE_BIND_POINT_GRAPHICS, r->mode && r->mode == p->k ? p->mv : p->app);
}

static VKAPI_ATTR VkResult VKAPI_CALL cf_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi)
{
    cf_dev *d = cur();
    if (cf_idle(d)) return d->begin(c, bi);
    pthread_mutex_lock(&lk);
    cf_cb *r = cb_find(c);
    uint32_t k = 0;
    if (r) {
        r->cursor = 0, r->bound = VK_NULL_HANDLE, r->split = r->part_open = 0;
        r->mode = k = r->sec_k;
    }
    pthread_mutex_unlock(&lk);
    if (!k || !bi || !bi->pInheritanceInfo) return d->begin(c, bi);
    VkCommandBufferBeginInfo b2 = *bi;
    VkCommandBufferInheritanceInfo ii = *bi->pInheritanceInfo;
    VkCommandBufferInheritanceRenderingInfo iri;
    int found = 0;
    for (const VkBaseInStructure *s = ii.pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO) {
            iri = *(const VkCommandBufferInheritanceRenderingInfo *)s;
            found = 1;
        }
    if (!found || ((const VkBaseInStructure *)ii.pNext)->sType != VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO)
        return d->begin(c, bi); /* only the plain chain (the scan checked the same) */
    iri.viewMask = mask_of(k);
    ii.pNext = &iri;
    b2.pInheritanceInfo = &ii;
    return d->begin(c, &b2);
}

static void say_first(cf_dev *d, const char *what, uint32_t k)
{
    if (d->mv_rend + d->mv_sec == 1) VKB_INFO("cube fold: first %s drawn as multiview (%u views)", what, k);
}

static VKAPI_ATTR void VKAPI_CALL cf_CmdBeginRendering(VkCommandBuffer c, const VkRenderingInfo *ri)
{
    cf_dev *d = cur();
    if (cf_idle(d)) return d->br(c, ri);
    pthread_mutex_lock(&lk);
    cf_cb *r = cb_find(c);
    uint32_t plan = 0;
    if (r) {
        plan = r->cursor < r->nrend ? r->rend[r->cursor] : 0;
        r->cursor++;
        r->mode = 0;
        r->split = r->part_open = 0;
    }
    if (plan == CF_SPLIT) {
        /* begun part by part at vkCmdExecuteCommands */
        r->split = 1, r->parts = 0;
        r->app = *ri;
        uint32_t nc = ri->colorAttachmentCount < 8 ? ri->colorAttachmentCount : 8;
        if (nc) memcpy(r->col, ri->pColorAttachments, nc * sizeof(r->col[0]));
        r->app.colorAttachmentCount = nc;
        r->app.pColorAttachments = nc ? r->col : NULL;
        if (ri->pDepthAttachment) r->dep = *ri->pDepthAttachment, r->app.pDepthAttachment = &r->dep;
        if (ri->pStencilAttachment) r->sten = *ri->pStencilAttachment, r->app.pStencilAttachment = &r->sten;
        r->app.pNext = NULL; /* a renderings of secondaries with a chain is not planned split (scan) */
        d->split++;
        pthread_mutex_unlock(&lk);
        return;
    }
    if (!plan) {
        pthread_mutex_unlock(&lk);
        d->br(c, ri);
        if (r) {
            pthread_mutex_lock(&lk);
            bind_for(d, c, r);
            pthread_mutex_unlock(&lk);
        }
        return;
    }
    r->mode = plan;
    d->mv_rend++;
    say_first(d, "rendering", plan);
    pthread_mutex_unlock(&lk);
    VkRenderingInfo r2 = *ri;
    r2.viewMask = mask_of(plan);
    d->br(c, &r2);
    pthread_mutex_lock(&lk);
    bind_for(d, c, r);
    pthread_mutex_unlock(&lk);
}

static void part_begin(cf_dev *d, VkCommandBuffer c, cf_cb *r, uint32_t m)
{
    VkRenderingInfo ri = r->app;
    VkRenderingAttachmentInfo col[8], dep, sten;
    uint32_t nc = ri.colorAttachmentCount;
    memcpy(col, r->col, nc * sizeof(col[0]));
    dep = r->dep, sten = r->sten;
    for (uint32_t i = 0; i < nc; i++) {
        if (r->parts) col[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        col[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (ri.pDepthAttachment) {
        if (r->parts) dep.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        dep.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.pDepthAttachment = &dep;
    }
    if (ri.pStencilAttachment) {
        if (r->parts) sten.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        sten.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.pStencilAttachment = &sten;
    }
    ri.pColorAttachments = nc ? col : NULL;
    ri.viewMask = m ? mask_of(m) : 0;
    r->parts++;
    r->part_open = 1;
    r->part_mode = m;
    d->br(c, &ri);
}

static VKAPI_ATTR void VKAPI_CALL cf_CmdExecuteCommands(VkCommandBuffer c, uint32_t n, const VkCommandBuffer *list)
{
    cf_dev *d = cur();
    if (cf_idle(d)) return d->exec(c, n, list);
    pthread_mutex_lock(&lk);
    cf_cb *r = cb_find(c);
    if (!r || !r->split) {
        pthread_mutex_unlock(&lk);
        d->exec(c, n, list);
        return;
    }
    uint32_t i = 0;
    while (i < n) {
        const cf_cb *s = cb_find(list[i]);
        uint32_t m = s ? s->sec_k : 0, j = i + 1;
        while (j < n) {
            const cf_cb *s2 = cb_find(list[j]);
            if ((s2 ? s2->sec_k : 0) != m) break;
            j++;
        }
        if (!r->part_open || r->part_mode != m) {
            if (r->part_open) d->er(c);
            part_begin(d, c, r, m);
        }
        pthread_mutex_unlock(&lk);
        d->exec(c, j - i, list + i);
        pthread_mutex_lock(&lk);
        i = j;
    }
    pthread_mutex_unlock(&lk);
}

static VKAPI_ATTR void VKAPI_CALL cf_CmdEndRendering(VkCommandBuffer c)
{
    cf_dev *d = cur();
    if (cf_idle(d)) return d->er(c);
    pthread_mutex_lock(&lk);
    cf_cb *r = cb_find(c);
    if (r && r->split && !r->part_open) {
        /* nothing was executed: as the app asked */
        VkRenderingInfo ri = r->app;
        pthread_mutex_unlock(&lk);
        d->br(c, &ri);
        pthread_mutex_lock(&lk);
    }
    if (r) r->split = r->part_open = 0, r->mode = 0;
    pthread_mutex_unlock(&lk);
    d->er(c);
}

static VKAPI_ATTR void VKAPI_CALL cf_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p)
{
    cf_dev *d = cur();
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && !cf_idle(d)) {
        pthread_mutex_lock(&lk);
        cf_cb *r = cb_find(c);
        if (r) {
            r->bound = p;
            const cf_pipe *f = r->mode ? pipe_find(p) : NULL;
            if (f && f->k == r->mode) p = f->mv;
        }
        pthread_mutex_unlock(&lk);
    }
    d->bind(c, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL cf_CmdClearAttachments(VkCommandBuffer c, uint32_t na, const VkClearAttachment *a, uint32_t nr, const VkClearRect *rc)
{
    cf_dev *d = cur();
    if (cf_idle(d)) return d->clear(c, na, a, nr, rc);
    pthread_mutex_lock(&lk);
    cf_cb *r = cb_find(c);
    uint32_t m = r ? r->mode : 0;
    pthread_mutex_unlock(&lk);
    if (!m || !nr) {
        d->clear(c, na, a, nr, rc);
        return;
    }
    VkClearRect *r2 = malloc(nr * sizeof(*r2));
    if (!r2) return d->clear(c, na, a, nr, rc);
    for (uint32_t i = 0; i < nr; i++) r2[i] = rc[i], r2[i].baseArrayLayer = 0, r2[i].layerCount = 1; /* every view's layer */
    d->clear(c, na, a, nr, r2);
    free(r2);
}

static VKAPI_ATTR void VKAPI_CALL cf_FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t n, const VkCommandBuffer *l)
{
    cf_dev *d = cur();
    if (cf_idle(d)) return d->free_cbs(device, pool, n, l);
    pthread_mutex_lock(&lk);
    for (uint32_t i = 0; i < n; i++)
        if (l[i]) cb_drop(l[i]);
    pthread_mutex_unlock(&lk);
    d->free_cbs(device, pool, n, l);
}

/* ------------------------------------------------------------------ the stream scan */

typedef struct seg {
    uint32_t k;          /* views of the folded pipelines drawn (0 none yet) */
    uint32_t folded, plain;
    int bad;             /* queries, timestamps, xfb, nested work, a partial clear, two Ks */
    uint32_t clear_l;    /* layer count of the clears (0 none) */
    /* a rendering of secondaries */
    int contents_sec;
    uint32_t n_mv, n_plain, sec_k;
    uint32_t layers;
    int eligible;
} seg;

static uint32_t seg_k(const seg *s)
{
    if (s->contents_sec) {
        if (!s->n_mv) return 0;
        return s->n_plain ? CF_SPLIT : s->sec_k;
    }
    if (s->bad || !s->folded || s->plain || !s->k || (s->clear_l && s->clear_l != s->k)) return 0;
    if (!s->eligible || s->layers < s->k) return 0;
    return s->k;
}

static uint64_t kept_clip_off; /* draws left to the geometry stage: depth clipping not on at the draw (all devices, the end line) */

/* clip/clamp: the command buffer's last vkCmdSetDepthClipEnableEXT / vkCmdSetDepthClampEnableEXT (-1: not set in this stream) */
static void seg_draw(seg *s, VkPipeline bound, int clip, int clamp)
{
    const cf_pipe *p = bound ? pipe_find(bound) : NULL;
    if (p && ((p->clip == CLIP_DYN && clip != 1) || (p->clip == CLAMP_DYN && clamp != 0))) {
        kept_clip_off++;
        p = NULL; /* drawn as asked: with its geometry stage */
    }
    if (!p) {
        s->plain++;
        return;
    }
    if (s->k && s->k != p->k) s->bad = 1;
    s->k = p->k;
    s->folded++;
}

void vkb_cubefold_scan(vkb_srv_table *t, VkCommandBuffer cbh, const uint8_t *s, size_t len, struct vkb_arena *arena)
{
    if (!t || t->id >= VKB_MAX_TABLES || !devs[t->id]) return;
    cf_dev *d = devs[t->id];
    seg sec, rend;
    memset(&sec, 0, sizeof(sec));
    memset(&rend, 0, sizeof(rend));
    int inherit = 0, in_rend = 0, any = 0;
    uint32_t plan[256], nplan = 0;
    VkPipeline bound = VK_NULL_HANDLE;
    int dclip = -1, dclamp = -1; /* dynamic state is the command buffer's own: unknown until set in it */
    pthread_mutex_lock(&lk);
    for (size_t pos = 0; s && pos + 8 <= len;) {
        uint32_t id, n;
        memcpy(&id, s + pos, 4);
        memcpy(&n, s + pos + 4, 4);
        pos += 8;
        if (n > len - pos) break;
        vkb_dec bd;
        vkb_dec_init(&bd, s + pos, n, arena, NULL, 0);
        (void)vkb_dec_u64(&bd); /* the command buffer */
        seg *g = in_rend ? &rend : inherit ? &sec : NULL;
        switch (id) {
        case VKB_CMD_vkBeginCommandBuffer: {
            VkCommandBufferBeginInfo bi;
            memset(&bi, 0, sizeof(bi));
            if (vkb_dec_u8(&bd) && vkb_dec_u32(&bd) == 1) vkb_dec_VkCommandBufferBeginInfo(&bd, &bi);
            const VkCommandBufferInheritanceInfo *ii = bi.pInheritanceInfo;
            if (!bd.err && (bi.flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) && ii && !ii->renderPass && ii->pNext &&
                ((const VkBaseInStructure *)ii->pNext)->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO &&
                !((const VkBaseInStructure *)ii->pNext)->pNext && !((const VkCommandBufferInheritanceRenderingInfo *)ii->pNext)->viewMask) {
                inherit = 1;
                sec.eligible = 1;
                sec.layers = 0xffffffffu; /* the executing rendering's: checked there */
            }
            break;
        }
        case VKB_CMD_vkCmdBeginRendering: {
            VkRenderingInfo ri;
            memset(&ri, 0, sizeof(ri));
            if (vkb_dec_u8(&bd) && vkb_dec_u32(&bd) == 1) vkb_dec_VkRenderingInfo(&bd, &ri);
            if (inherit) sec.bad = 1;
            memset(&rend, 0, sizeof(rend));
            in_rend = 1;
            rend.layers = ri.layerCount;
            rend.contents_sec = !bd.err && (ri.flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
            rend.eligible = !bd.err && !ri.viewMask && !(ri.flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT)) &&
                            (!ri.pNext || rend.contents_sec == 0);
            if (rend.contents_sec && ri.pNext) rend.eligible = 0;
            if (ri.colorAttachmentCount > 8) rend.eligible = 0;
            break;
        }
        case VKB_CMD_vkCmdEndRendering:
            if (in_rend) {
                uint32_t k = seg_k(&rend);
                if (rend.contents_sec && k && !rend.eligible) {
                    /* its secondaries are multiview already: drawn so anyway (logged) */
                    VKB_ONCE(VKB_LOG_WARN, "cube fold: a rendering of multiview secondaries with suspend/resume, a chain or a view mask: drawn as multiview anyway (logged once)");
                }
                if (nplan < 256) plan[nplan++] = k;
                any |= k != 0;
                in_rend = 0;
            }
            break;
        case VKB_CMD_vkCmdSetDepthClipEnableEXT: case VKB_CMD_vkCmdSetDepthClampEnableEXT: {
            VkBool32 on = 0;
            vkb_dec_bytes(&bd, &on, sizeof(on));
            if (!bd.err) *(id == VKB_CMD_vkCmdSetDepthClipEnableEXT ? &dclip : &dclamp) = on != 0;
            break;
        }
        case VKB_CMD_vkCmdBindPipeline: {
            uint32_t bp;
            uint64_t p;
            vkb_dec_bytes(&bd, &bp, sizeof(bp));
            vkb_dec_bytes(&bd, &p, sizeof(p));
            if (!bd.err && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) bound = (VkPipeline)(uintptr_t)p;
            break;
        }
        case VKB_CMD_vkCmdDraw: case VKB_CMD_vkCmdDrawIndexed: case VKB_CMD_vkCmdDrawIndirect: case VKB_CMD_vkCmdDrawIndexedIndirect:
        case VKB_CMD_vkCmdDrawIndirectCount: case VKB_CMD_vkCmdDrawIndexedIndirectCount: case VKB_CMD_vkCmdDrawIndirectByteCountEXT:
        case VKB_CMD_vkCmdDrawMultiEXT: case VKB_CMD_vkCmdDrawMultiIndexedEXT:
            if (g) seg_draw(g, bound, dclip, dclamp);
            break;
        case VKB_CMD_vkCmdClearAttachments: {
            uint32_t na, nr;
            vkb_dec_bytes(&bd, &na, sizeof(na));
            if (vkb_dec_u8(&bd)) {
                uint32_t m = vkb_dec_u32(&bd);
                (void)vkb_dec_raw_view(&bd, (size_t)m * sizeof(VkClearAttachment));
            }
            vkb_dec_bytes(&bd, &nr, sizeof(nr));
            const VkClearRect *rc = NULL;
            uint32_t m = 0;
            if (vkb_dec_u8(&bd)) {
                m = vkb_dec_u32(&bd);
                rc = (const VkClearRect *)vkb_dec_raw_view(&bd, (size_t)m * sizeof(VkClearRect));
            }
            if (!g) break;
            if (bd.err || !rc) {
                g->bad = 1;
                break;
            }
            for (uint32_t i = 0; i < m; i++) {
                if (rc[i].baseArrayLayer || (g->clear_l && g->clear_l != rc[i].layerCount)) g->bad = 1;
                g->clear_l = rc[i].layerCount;
            }
            break;
        }
        case VKB_CMD_vkCmdExecuteCommands: {
            uint32_t cnt;
            vkb_dec_bytes(&bd, &cnt, sizeof(cnt));
            if (!g) break;
            if (!g->contents_sec || !vkb_dec_u8(&bd)) {
                g->bad = 1;
                break;
            }
            uint32_t m = vkb_dec_u32(&bd);
            for (uint32_t i = 0; i < m && !bd.err; i++) {
                const cf_cb *sc = cb_find((VkCommandBuffer)(uintptr_t)vkb_dec_u64(&bd));
                uint32_t k = sc ? sc->sec_k : 0;
                if (!k) g->n_plain++;
                else if (g->sec_k && g->sec_k != k) g->n_plain++; /* two Ks: the second as plain parts would be wrong; counted as mixed */
                else g->sec_k = k, g->n_mv++;
            }
            break;
        }
        case VKB_CMD_vkCmdBeginQuery: case VKB_CMD_vkCmdBeginQueryIndexedEXT: case VKB_CMD_vkCmdWriteTimestamp:
        case VKB_CMD_vkCmdWriteTimestamp2: case VKB_CMD_vkCmdBeginTransformFeedbackEXT: case VKB_CMD_vkCmdBeginConditionalRenderingEXT:
            if (g) g->bad = 1;
            break;
        default:
            break;
        }
        pos += ((size_t)n + 7) & ~(size_t)7;
    }
    uint32_t sk = inherit ? seg_k(&sec) : 0;
    any |= sk != 0;
    cf_cb *r = cb_find(cbh);
    if (!any) {
        if (r) cb_drop(cbh);
    } else {
        if (!r) {
            r = calloc(1, sizeof(*r));
            if (r) {
                r->cb = cbh;
                unsigned h = hk((uint64_t)(uintptr_t)cbh, CB);
                r->next = cbs[h];
                cbs[h] = r;
            }
        }
        if (r) {
            free(r->rend);
            r->rend = nplan ? malloc(nplan * sizeof(uint32_t)) : NULL;
            r->nrend = r->rend ? nplan : 0;
            if (r->rend) memcpy(r->rend, plan, nplan * sizeof(uint32_t));
            r->dev = t->id;
            r->sec_k = sk;
            r->cursor = 0, r->mode = 0, r->bound = VK_NULL_HANDLE, r->split = r->part_open = 0;
            if (sk) {
                d->mv_sec++;
                say_first(d, "secondary command buffer", sk);
            }
        }
    }
    pthread_mutex_unlock(&lk);
}

/* ------------------------------------------------------------------ install / end */

static void go_live(cf_dev *d)
{
    /* the hooks are in the table already (vkb_cubefold_device_init): only the flags change here */
    if (__atomic_exchange_n(&d->live, 1, __ATOMIC_ACQ_REL)) return;
    __atomic_store_n(&vkb_cubefold_live[d->t->id], 1, __ATOMIC_RELEASE);
    VKB_INFO("cube fold: device %u live: command buffers planned from their streams from now on", d->t->id);
}

int vkb_cubefold_wanted(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_CUBE_FOLD");
    return !(v && *v && !strcmp(v, "0"));
}

void vkb_cubefold_device_init(vkb_srv_table *t, int multiview_on)
{
    if (!t || t->id >= VKB_MAX_TABLES || !t->is_device) return;
    vkb_cubefold_live[t->id] = 0;
    if (!vkb_cubefold_wanted()) {
        VKB_INFO("cube fold: off on device %u (VKBRIDGE_CUBE_FOLD=0)", t->id);
        return;
    }
    if (!multiview_on) {
        VKB_INFO("cube fold: off on device %u (multiview not on)", t->id);
        return;
    }
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateGraphicsPipelines || !dt->vkCreateShaderModule || !dt->vkDestroyShaderModule || !dt->vkCreateDescriptorSetLayout ||
        !dt->vkCmdBeginRendering || !dt->vkCmdEndRendering)
        return;
    cf_dev *d = calloc(1, sizeof(*d));
    if (!d) return;
    d->t = t;
    d->max_views = 6;
    if (t->real.vkGetPhysicalDeviceProperties2) {
        VkPhysicalDeviceMultiviewProperties mvp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &mvp};
        t->real.vkGetPhysicalDeviceProperties2(t->physical, &p2);
        if (mvp.maxMultiviewViewCount) d->max_views = mvp.maxMultiviewViewCount;
    }
    d->cgp = dt->vkCreateGraphicsPipelines, d->csm = dt->vkCreateShaderModule, d->dsm = dt->vkDestroyShaderModule;
    d->cdsl = dt->vkCreateDescriptorSetLayout;
    d->dp = dt->vkDestroyPipeline;
    d->begin = dt->vkBeginCommandBuffer, d->br = dt->vkCmdBeginRendering, d->er = dt->vkCmdEndRendering, d->bind = dt->vkCmdBindPipeline;
    d->exec = dt->vkCmdExecuteCommands, d->clear = dt->vkCmdClearAttachments, d->free_cbs = dt->vkFreeCommandBuffers;
    if (!d->begin || !d->bind || !d->exec || !d->clear || !d->dp || !d->free_cbs) {
        free(d);
        return;
    }
    cf_dev *old = devs[t->id]; /* a destroyed device's record on this id */
    devs[t->id] = d; /* before the hooks: they find it through the table's id */
    free(old);
    /* every hook goes in now, while no other thread can call through this table (the client has no device handle yet) */
    dt->vkBeginCommandBuffer = cf_BeginCommandBuffer;
    dt->vkCmdBeginRendering = cf_CmdBeginRendering;
    dt->vkCmdEndRendering = cf_CmdEndRendering;
    dt->vkCmdBindPipeline = cf_CmdBindPipeline;
    dt->vkCmdExecuteCommands = cf_CmdExecuteCommands;
    dt->vkCmdClearAttachments = cf_CmdClearAttachments;
    dt->vkDestroyPipeline = cf_DestroyPipeline;
    dt->vkFreeCommandBuffers = cf_FreeCommandBuffers;
    dt->vkCreateGraphicsPipelines = cf_CreateGraphicsPipelines;
    dt->vkCreateDescriptorSetLayout = cf_CreateDescriptorSetLayout;
    dt->vkCreateShaderModule = cf_CreateShaderModule;
    dt->vkDestroyShaderModule = cf_DestroyShaderModule;
    d->on = 1;
    VKB_INFO("cube fold: on for device %u (up to %u views): cube-map geometry shaders proven foldable are drawn as multiview", t->id, d->max_views);
}

void vkb_cubefold_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !devs[t->id]) return;
    cf_dev *d = devs[t->id];
    __atomic_store_n(&vkb_cubefold_live[t->id], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&d->live, 0, __ATOMIC_RELEASE); /* a late call through the dying table passes straight through */
    pthread_mutex_lock(&lk);
    for (unsigned i = 0; i < CB; i++)
        for (cf_cb **pp = &cbs[i]; *pp;) {
            if ((*pp)->dev == t->id) {
                cf_cb *r = *pp;
                *pp = r->next;
                free(r->rend);
                free(r);
            } else {
                pp = &(*pp)->next;
            }
        }
    for (unsigned i = 0; i < MB; i++)
        for (cf_mod **pp = &mods[i]; *pp;) {
            if ((*pp)->dev == t->id) {
                cf_mod *m = *pp;
                *pp = m->next;
                vkb_code_unref(m->code);
                free(m);
            } else {
                pp = &(*pp)->next;
            }
        }
    pthread_mutex_unlock(&lk);
    if (d->folded || d->refused)
        VKB_INFO("cube fold: device %u: %llu pipeline(s) folded, %llu left as they are; multiview: %llu rendering(s), %llu secondar%s, %llu split; "
                 "%llu draw(s) kept on the geometry stage, server-wide: depth clipping off at the draw",
                 t->id, (unsigned long long)d->folded, (unsigned long long)d->refused, (unsigned long long)d->mv_rend,
                 (unsigned long long)d->mv_sec, d->mv_sec == 1 ? "y" : "ies", (unsigned long long)d->split,
                 (unsigned long long)__atomic_load_n(&kept_clip_off, __ATOMIC_RELAXED));
    /* the record stays (the dying table's hooks read it; a new device on this id replaces it), its counts start over */
    d->folded = d->refused = d->mv_rend = d->mv_sec = d->split = 0;
}
