/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Dual-source blending on a GPU without dualSrcBlend (Mali up to r44), drawn in two passes.
 * server_emu_compat.c reports the feature (DXVK 3 will not start without it, DXVK's feature level
 * 10_0 and Zink's OpenGL 3.3 need it) and, on its own, takes the second source's factors from the
 * first source. That is wrong for the usual shape, colour = src0 * Fs + dst * F(src1): a tinted
 * window (what is behind it multiplied by the tint, plus a faint reflection) comes out as
 * dst * src0, near black, with only the reflection on it. Sub-pixel text (dst * (1 - src1)) is
 * off the same way.
 *
 * How: such a pipeline is drawn twice, from two pipelines that need no second source:
 *   pass 1, a variant: dst = dst * F(src1). Its fragment shader is a copy whose second source
 *     (the output at Index 1) is the one at location 0 (the first moves to a location no
 *     attachment takes); its blend is src * ZERO + dst * F'(src) with F' the same factor on the
 *     first source, op ADD. A channel group (colour or alpha) whose factors do not use the second
 *     source keeps dst there (ZERO, ONE).
 *   pass 2, the app's own pipeline: src0 * Fs (op) dst * ONE for a group that used the second
 *     source; a group that did not keeps its blend. compat then drops the shader's second output.
 * For op ADD that is src0 * Fs + dst * F(src1) exactly; SUBTRACT (src0 * Fs - dst * F) and
 * REVERSE_SUBTRACT (dst * F - src0 * Fs) too, and MIN / MAX ignore the factors. The app's handle
 * stays the second pass, the fallback for any draw the split cannot take. A draw with it bound
 * binds the variant, draws, binds the app's pipeline and draws the same again (indirect draws
 * too: the same arguments are read twice). Depth, stencil, dynamic state and everything else
 * are the same in both passes, so state the app set before the draw holds for both.
 *
 * Differences from a GPU's own dual-source blending:
 *  - triangles of one draw that overlap: the GPU blends them one after the other, the split
 *    multiplies by all of them and then adds all of them (glass panes and text glyphs do not
 *    overlap within a draw; a self-overlapping draw shows the sum of its reflections);
 *  - the colour is written twice, rounded to the attachment's format in between (dst * F, then
 *    + src0 * Fs): one step of an 8-bit channel at most;
 *  - an occlusion query active over the draw counts its samples twice (zero stays zero, so a
 *    non-precise query or a predicate answers the same; a precise count doubles), and pipeline
 *    statistics count its invocations twice;
 *  - while transform feedback is active no pipeline may be bound (the API forbids it), so a draw
 *    there is drawn once, with the app's pipeline: src0 * Fs (op) dst, logged once per device.
 * Depth and stencil writes: the first pass writes neither, so the second pass tests against what
 * was there before the draw and writes as the app asked. Where they are static, the first pass is
 * built with the depth write off and stencil write masks 0 (ops KEEP); where the pipeline takes
 * the depth write enable or the stencil write mask at record time (VK_EXT_extended_dynamic_state,
 * which DXVK uses), the app's last value is kept per command buffer and the first pass sends
 * VK_FALSE / 0, the second sends the app's value again. Stencil ops set dynamically are covered by
 * the write mask.
 * Left to compat's approximation (logged once per device, with the process): a factor on the
 * first source's side that uses the second source (src0 * SRC1_ALPHA), a first-source factor that
 * reads the destination together with a second-source factor on the destination (in the colour,
 * a destination-alpha factor while the alpha is multiplied first), more than one attachment, blend
 * state set dynamically (VK_EXT_extended_dynamic_state3), alpha to coverage (the first pass would
 * take the coverage from the second source's alpha), a stage that writes storage memory or uses
 * atomics (it would run twice), pipeline libraries, a fragment shader not at hand, a non-solid
 * polygon mode (server_emu_polygon.c's variant). A group whose op is MIN or MAX ignores its
 * factors: they become ONE there and need no split.
 *
 * VKBRIDGE_DUALSRC_SPLIT=0 turns it off: compat's first-source approximation alone, as before.
 *
 * Cost: none until a pipeline blends with the second source (the wrappers pass straight through on
 * one flag). After it, a lookup per graphics pipeline bind, per draw and per dynamic depth write /
 * stencil write mask; such a pipeline compiles twice and each of its draws is drawn twice, with two
 * binds more (and two dynamic-state calls more where depth or stencil writes are dynamic and on):
 * Steam's browser text, a game's glass and translucency - few draws.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <stdlib.h>
#include <string.h>

#define MAX_STAGES 8

struct dual_info {
    int want;
    uint8_t dyn_dw, dyn_swm;                       /* depth write enable / stencil write mask set at record time */
    VkPipelineColorBlendAttachmentState first;     /* pass 1's blend */
    VkPipelineDepthStencilStateCreateInfo ds;      /* pass 1's depth and stencil (writes off where static) */
    int has_ds;
    VkPipelineShaderStageCreateInfo stages[MAX_STAGES];
    uint32_t nstages;
    VkShaderModule frag;                           /* pass 1's fragment shader (in the call's mods) */
};

typedef struct dual_rec {
    VkPipeline p, variant;
    uint8_t dyn_dw, dyn_swm;
    struct dual_rec *next;
} dual_rec;

typedef struct dual_dev {
    vkb_emu_device *e;
    pthread_mutex_t lock;
    int live;                 /* a variant exists: the wrappers look */
    int told_split, told_approx, told_once;
    dual_rec *b[256];
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCmdBindPipeline bind;
    PFN_vkCmdDraw draw;
    PFN_vkCmdDrawIndexed draw_idx;
    PFN_vkCmdDrawIndirect draw_ind;
    PFN_vkCmdDrawIndexedIndirect draw_idx_ind;
    PFN_vkCmdDrawIndirectCount draw_ind_cnt;
    PFN_vkCmdDrawIndexedIndirectCount draw_idx_ind_cnt;
    PFN_vkCmdDrawMultiEXT draw_multi;
    PFN_vkCmdDrawMultiIndexedEXT draw_multi_idx;
    PFN_vkCmdDrawIndirectByteCountEXT draw_byte_cnt;
    PFN_vkCmdSetDepthWriteEnable set_dw;
    PFN_vkCmdSetStencilWriteMask set_swm;
    PFN_vkCmdBeginTransformFeedbackEXT begin_xfb;
    PFN_vkCmdEndTransformFeedbackEXT end_xfb;
    uint64_t n_variants, n_draws, n_approx, n_once;
} dual_dev;

typedef struct dual_cb {
    VkPipeline app, variant; /* bound graphics pipeline, when it is split */
    uint8_t dyn_dw, dyn_swm; /* it takes the depth write enable / stencil write mask at record time */
    uint8_t dw_set, dw;      /* the app's last vkCmdSetDepthWriteEnable in this command buffer */
    uint8_t swm_set;         /* bit 0 front, bit 1 back: the app's last vkCmdSetStencilWriteMask */
    uint32_t swm[2];
    uint8_t xfb;             /* transform feedback active: no pipeline may be bound */
} dual_cb;

static dual_dev *ddev(void)
{
    vkb_emu_device *e = vkb_emu_cur();
    return e ? (dual_dev *)e->dual : NULL;
}

static int live(dual_dev *s) { return s && __atomic_load_n(&s->live, __ATOMIC_ACQUIRE); }

static unsigned ph(VkPipeline p)
{
    uint64_t k = (uint64_t)p;
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    return (unsigned)(k >> 56);
}

static void who(const dual_dev *s, const char **comm, int *pid)
{
    const vkb_srv_table *inst = s->e->dev ? s->e->dev->parent : NULL;
    *comm = inst && inst->proc ? inst->proc->comm : "?";
    *pid = inst && inst->proc ? inst->proc->pid : 0;
}

/* ------------------------------------------------------------------ pipelines */

size_t vkb_emu_dual_info_size(void) { return sizeof(dual_info); }

static int second(VkBlendFactor f)
{
    return f == VK_BLEND_FACTOR_SRC1_COLOR || f == VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR || f == VK_BLEND_FACTOR_SRC1_ALPHA ||
           f == VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
}

static int reads_dst(VkBlendFactor f)
{
    return f == VK_BLEND_FACTOR_DST_COLOR || f == VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR || f == VK_BLEND_FACTOR_DST_ALPHA ||
           f == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA || f == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
}

static int reads_dst_alpha(VkBlendFactor f)
{
    return f == VK_BLEND_FACTOR_DST_ALPHA || f == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA || f == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
}

static VkBlendFactor on_first(VkBlendFactor f)
{
    switch (f) {
    case VK_BLEND_FACTOR_SRC1_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case VK_BLEND_FACTOR_SRC1_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    default: return f;
    }
}

/* One channel group (src, dst, op): how the two passes take it. 0: it cannot be split; 1: pass 1
 * leaves it (dst kept); 2: pass 1 multiplies dst by the second source's factor. */
static int split_group(VkBlendFactor *src, VkBlendFactor *dst, VkBlendOp op, VkBlendFactor *p1_src, VkBlendFactor *p1_dst)
{
    *p1_src = VK_BLEND_FACTOR_ZERO;
    *p1_dst = VK_BLEND_FACTOR_ONE; /* pass 1 keeps dst */
    if (op != VK_BLEND_OP_ADD && op != VK_BLEND_OP_SUBTRACT && op != VK_BLEND_OP_REVERSE_SUBTRACT) {
        /* MIN / MAX ignore the factors: ONE, so nothing names the second source; advanced ops have none */
        if (op != VK_BLEND_OP_MIN && op != VK_BLEND_OP_MAX) return 0;
        if (second(*src)) *src = VK_BLEND_FACTOR_ONE;
        if (second(*dst)) *dst = VK_BLEND_FACTOR_ONE;
        return 1;
    }
    if (second(*src)) return 0;
    if (!second(*dst)) return 1;
    if (reads_dst(*src)) return 0; /* pass 2 would read the multiplied dst */
    *p1_dst = on_first(*dst);
    *dst = VK_BLEND_FACTOR_ONE;
    return 2;
}

static int has_dynamic(const VkGraphicsPipelineCreateInfo *ci, VkDynamicState d)
{
    if (!ci->pDynamicState) return 0;
    for (uint32_t i = 0; i < ci->pDynamicState->dynamicStateCount; i++)
        if (ci->pDynamicState->pDynamicStates[i] == d) return 1;
    return 0;
}

static void approx(dual_dev *s, const char *why)
{
    __atomic_add_fetch(&s->n_approx, 1, __ATOMIC_RELAXED);
    if (__atomic_fetch_add(&s->told_approx, 1, __ATOMIC_RELAXED)) return;
    const char *comm;
    int pid;
    who(s, &comm, &pid);
    VKB_WARN("emulation: dual-source blending by %s (pid %d) approximated with the first source (%s; logged once per device)", comm, pid,
             why);
}

void vkb_emu_dual_pipeline(vkb_emu_device *e, VkDevice device, VkGraphicsPipelineCreateInfo *ci, VkShaderModule *mods, uint32_t *nmods,
                           uint32_t cap, dual_info *out)
{
    memset(out, 0, sizeof(*out));
    dual_dev *s = e->dual;
    if (!s || !(e->flags & VKB_EMU_DUAL_SRC) || !ci->pColorBlendState || !ci->pColorBlendState->pAttachments) return;
    const VkPipelineColorBlendStateCreateInfo *cb = ci->pColorBlendState;
    int uses = 0;
    for (uint32_t i = 0; i < cb->attachmentCount; i++) {
        const VkPipelineColorBlendAttachmentState *a = &cb->pAttachments[i];
        uses |= a->blendEnable && (second(a->srcColorBlendFactor) || second(a->dstColorBlendFactor) || second(a->srcAlphaBlendFactor) ||
                                   second(a->dstAlphaBlendFactor));
    }
    if (!uses) return;
    if (cb->attachmentCount != 1) return approx(s, "more than one attachment");
    if (has_dynamic(ci, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT) || has_dynamic(ci, VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT) ||
        has_dynamic(ci, VK_DYNAMIC_STATE_COLOR_BLEND_ADVANCED_EXT))
        return approx(s, "blend state set dynamically");
    if (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) return approx(s, "a pipeline library");
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) return approx(s, "a pipeline linked from libraries");
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO &&
            (((const VkPipelineCreateFlags2CreateInfo *)b)->flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR))
            return approx(s, "a pipeline library");
    }
    if ((ci->pMultisampleState && ci->pMultisampleState->alphaToCoverageEnable) ||
        has_dynamic(ci, VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT))
        return approx(s, "alpha to coverage");
    if (ci->pRasterizationState &&
        (ci->pRasterizationState->rasterizerDiscardEnable || ci->pRasterizationState->polygonMode != VK_POLYGON_MODE_FILL))
        return approx(s, "rasterizer discard or a non-solid polygon mode");
    if (!ci->pStages || ci->stageCount > MAX_STAGES) return approx(s, "no stages at hand");
    VkPipelineColorBlendAttachmentState app = cb->pAttachments[0], first = app;
    int gc = split_group(&app.srcColorBlendFactor, &app.dstColorBlendFactor, app.colorBlendOp, &first.srcColorBlendFactor,
                         &first.dstColorBlendFactor);
    int ga = split_group(&app.srcAlphaBlendFactor, &app.dstAlphaBlendFactor, app.alphaBlendOp, &first.srcAlphaBlendFactor,
                         &first.dstAlphaBlendFactor);
    if (!gc || !ga) return approx(s, "a factor on the first source's side that uses the second source or reads the destination");
    /* pass 2's colour would read the destination alpha pass 1 multiplied */
    if (ga == 2 && reads_dst_alpha(app.srcColorBlendFactor)) return approx(s, "a colour factor reading the destination alpha");
    if (gc == 1 && ga == 1) {
        /* only MIN / MAX groups named the second source: exact with ONE there, one pass */
        *(VkPipelineColorBlendAttachmentState *)&cb->pAttachments[0] = app;
        return;
    }
    for (uint32_t i = 0; i < ci->stageCount; i++)
        if (vkb_emu_shader_stage_stores(e, &ci->pStages[i])) return approx(s, "a stage that writes storage memory (it would run twice)");
    first.colorBlendOp = first.alphaBlendOp = VK_BLEND_OP_ADD;
    first.blendEnable = VK_TRUE;
    int fs = -1;
    for (uint32_t i = 0; i < ci->stageCount; i++)
        if (ci->pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs = (int)i;
    VkShaderModule frag = fs >= 0 ? vkb_emu_shader_second_output_first(e, device, &ci->pStages[fs], mods, nmods, cap) : VK_NULL_HANDLE;
    if (!frag) return approx(s, "the fragment shader's second output not found");
    out->want = 1;
    out->first = first;
    out->frag = frag;
    out->nstages = ci->stageCount;
    out->dyn_dw = (uint8_t)has_dynamic(ci, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE);
    out->dyn_swm = (uint8_t)has_dynamic(ci, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK);
    if (ci->pDepthStencilState) {
        /* pass 1 writes no depth and no stencil: static here, at record time where dynamic */
        out->ds = *ci->pDepthStencilState;
        out->has_ds = 1;
        out->ds.depthWriteEnable = VK_FALSE;
        VkStencilOpState *f[2] = {&out->ds.front, &out->ds.back};
        for (int k = 0; k < 2; k++) {
            f[k]->failOp = f[k]->passOp = f[k]->depthFailOp = VK_STENCIL_OP_KEEP;
            f[k]->writeMask = 0;
        }
    }
    /* pass 2 is the app's pipeline: the server's own copy of its blend state, changed in place */
    *(VkPipelineColorBlendAttachmentState *)&cb->pAttachments[0] = app;
    if (!__atomic_fetch_add(&s->told_split, 1, __ATOMIC_RELAXED)) {
        const char *comm;
        int pid;
        who(s, &comm, &pid);
        VKB_INFO("emulation: dual-source blending by %s (pid %d): drawn in two passes, the second source's factor first (colour %d/%d op %d, "
                 "alpha %d/%d op %d; logged once per device)",
                 comm, pid, cb->pAttachments[0].srcColorBlendFactor, first.dstColorBlendFactor, app.colorBlendOp,
                 cb->pAttachments[0].srcAlphaBlendFactor, first.dstAlphaBlendFactor, app.alphaBlendOp);
    }
}

void vkb_emu_dual_created(vkb_emu_device *e, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci,
                          VkPipeline p, dual_info *info)
{
    dual_dev *s = e->dual;
    if (!info->want || !s) return;
    if (!p) return;
    /* the stages as the other rewrites left them, the fragment shader replaced by pass 1's */
    for (uint32_t i = 0; i < ci->stageCount && i < MAX_STAGES; i++) {
        info->stages[i] = ci->pStages[i];
        if (info->stages[i].stage != VK_SHADER_STAGE_FRAGMENT_BIT) continue;
        if (!info->stages[i].module) info->stages[i].pNext = NULL; /* its inline code: pass 1 has a module */
        info->stages[i].module = info->frag;
    }
    VkGraphicsPipelineCreateInfo v = *ci;
    v.stageCount = info->nstages;
    v.pStages = info->stages;
    VkPipelineColorBlendStateCreateInfo cb = *ci->pColorBlendState;
    cb.attachmentCount = 1;
    cb.pAttachments = &info->first;
    v.pColorBlendState = &cb;
    if (info->has_ds) v.pDepthStencilState = &info->ds;
    v.flags &= ~(VkPipelineCreateFlags)(VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT |
                                        VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT);
    v.basePipelineHandle = VK_NULL_HANDLE;
    v.basePipelineIndex = -1;
    VkPipeline variant = VK_NULL_HANDLE;
    VkResult r = vkb_emu_real()->vkCreateGraphicsPipelines(device, cache, 1, &v, NULL, &variant);
    dual_rec *rec = r == VK_SUCCESS && variant ? calloc(1, sizeof(*rec)) : NULL;
    if (!rec) {
        if (variant) vkb_emu_real()->vkDestroyPipeline(device, variant, NULL);
        VKB_WARN("emulation: dual-source blending: the first pass of pipeline %p failed (%d); its draws show the first source only",
                 (void *)p, r);
        __atomic_add_fetch(&s->n_approx, 1, __ATOMIC_RELAXED);
        return;
    }
    rec->p = p;
    rec->variant = variant;
    rec->dyn_dw = info->dyn_dw;
    rec->dyn_swm = info->dyn_swm;
    vkb_emu_divisor_alias(e, variant, p); /* pass 1 fetches its vertices as the app's pipeline does */
    pthread_mutex_lock(&s->lock);
    rec->next = s->b[ph(p)];
    s->b[ph(p)] = rec;
    s->n_variants++;
    pthread_mutex_unlock(&s->lock);
    __atomic_store_n(&s->live, 1, __ATOMIC_RELEASE);
}

static VkPipeline find_variant(dual_dev *s, VkPipeline p, uint8_t *dyn_dw, uint8_t *dyn_swm)
{
    pthread_mutex_lock(&s->lock);
    dual_rec *r = s->b[ph(p)];
    while (r && r->p != p) r = r->next;
    VkPipeline v = r ? r->variant : VK_NULL_HANDLE;
    *dyn_dw = r ? r->dyn_dw : 0;
    *dyn_swm = r ? r->dyn_swm : 0;
    pthread_mutex_unlock(&s->lock);
    return v;
}

static VKAPI_ATTR void VKAPI_CALL d_DestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks *pAllocator)
{
    dual_dev *s = ddev();
    if (p && live(s)) {
        pthread_mutex_lock(&s->lock);
        dual_rec **pp = &s->b[ph(p)];
        while (*pp && (*pp)->p != p) pp = &(*pp)->next;
        dual_rec *r = *pp;
        if (r) *pp = r->next;
        pthread_mutex_unlock(&s->lock);
        if (r) {
            vkb_emu_divisor_forget(s->e, r->variant);
            vkb_emu_real()->vkDestroyPipeline(device, r->variant, NULL);
        }
        free(r);
    }
    s->destroy_pipeline(device, p, pAllocator);
}

/* ------------------------------------------------------------------ command buffers */

static VKAPI_ATTR void VKAPI_CALL d_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    dual_dev *s = ddev();
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && live(s)) {
        uint8_t dw = 0, swm = 0;
        VkPipeline v = find_variant(s, p, &dw, &swm);
        dual_cb *c = vkb_emu_cb_dual(s->e, cb, v ? sizeof(dual_cb) : 0);
        if (c) {
            c->app = v ? p : VK_NULL_HANDLE;
            c->variant = v;
            c->dyn_dw = dw;
            c->dyn_swm = swm;
        }
    }
    s->bind(cb, bp, p);
}

/* The app's dynamic depth write enable and stencil write mask, kept for the first pass (which
 * turns them off) once a split pipeline exists. */
static VKAPI_ATTR void VKAPI_CALL d_CmdSetDepthWriteEnable(VkCommandBuffer cb, VkBool32 on)
{
    dual_dev *s = ddev();
    dual_cb *c = live(s) ? vkb_emu_cb_dual(s->e, cb, sizeof(dual_cb)) : NULL;
    if (c) {
        c->dw_set = 1;
        c->dw = on != VK_FALSE;
    }
    s->set_dw(cb, on);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdSetStencilWriteMask(VkCommandBuffer cb, VkStencilFaceFlags faces, uint32_t mask)
{
    dual_dev *s = ddev();
    dual_cb *c = live(s) ? vkb_emu_cb_dual(s->e, cb, sizeof(dual_cb)) : NULL;
    if (c) {
        if (faces & VK_STENCIL_FACE_FRONT_BIT) c->swm[0] = mask, c->swm_set |= 1;
        if (faces & VK_STENCIL_FACE_BACK_BIT) c->swm[1] = mask, c->swm_set |= 2;
    }
    s->set_swm(cb, faces, mask);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdBeginTransformFeedbackEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *bufs,
                                                                const VkDeviceSize *offs)
{
    dual_dev *s = ddev();
    dual_cb *c = live(s) ? vkb_emu_cb_dual(s->e, cb, sizeof(dual_cb)) : NULL;
    if (c) c->xfb = 1;
    s->begin_xfb(cb, first, n, bufs, offs);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdEndTransformFeedbackEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *bufs,
                                                              const VkDeviceSize *offs)
{
    dual_dev *s = ddev();
    dual_cb *c = live(s) ? vkb_emu_cb_dual(s->e, cb, 0) : NULL;
    if (c) c->xfb = 0;
    s->end_xfb(cb, first, n, bufs, offs);
}

static int dw_off(const dual_cb *c) { return c->dyn_dw && c->dw_set && c->dw; }
static int swm_off(const dual_cb *c) { return c->dyn_swm && c->swm_set == 3 && (c->swm[0] || c->swm[1]); }

/* The bound pipeline's split, or NULL: draw once as the app asked. The first pass is bound, with
 * no depth or stencil writes. */
static dual_cb *split(dual_dev *s, VkCommandBuffer cb)
{
    if (!live(s)) return NULL;
    dual_cb *c = vkb_emu_cb_dual(s->e, cb, 0);
    if (!c || !c->variant) return NULL;
    if (c->xfb) {
        __atomic_add_fetch(&s->n_once, 1, __ATOMIC_RELAXED);
        if (!__atomic_fetch_add(&s->told_once, 1, __ATOMIC_RELAXED)) {
            const char *comm;
            int pid;
            who(s, &comm, &pid);
            VKB_WARN("emulation: dual-source blending by %s (pid %d): a draw while transform feedback is active drawn once (no pipeline "
                     "may be bound there; its blend misses the second source's factor; logged once per device)",
                     comm, pid);
        }
        return NULL;
    }
    __atomic_add_fetch(&s->n_draws, 1, __ATOMIC_RELAXED);
    s->bind(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->variant);
    if (dw_off(c)) s->set_dw(cb, VK_FALSE);
    if (swm_off(c)) s->set_swm(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    return c;
}

/* The app's pipeline again, with the app's depth write enable and stencil write masks. */
static void second_pass(dual_dev *s, VkCommandBuffer cb, dual_cb *c)
{
    s->bind(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->app);
    if (dw_off(c)) s->set_dw(cb, VK_TRUE);
    if (swm_off(c)) {
        if (c->swm[0] == c->swm[1]) {
            s->set_swm(cb, VK_STENCIL_FACE_FRONT_AND_BACK, c->swm[0]);
        } else {
            s->set_swm(cb, VK_STENCIL_FACE_FRONT_BIT, c->swm[0]);
            s->set_swm(cb, VK_STENCIL_FACE_BACK_BIT, c->swm[1]);
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw(cb, vc, ic, fv, fi);
        second_pass(s, cb, c);
    }
    s->draw(cb, vc, ic, fv, fi);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDrawIndexed(VkCommandBuffer cb, uint32_t xc, uint32_t ic, uint32_t fx, int32_t vo, uint32_t fi)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw_idx(cb, xc, ic, fx, vo, fi);
        second_pass(s, cb, c);
    }
    s->draw_idx(cb, xc, ic, fx, vo, fi);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw_ind(cb, b, o, n, st);
        second_pass(s, cb, c);
    }
    s->draw_ind(cb, b, o, n, st);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw_idx_ind(cb, b, o, n, st);
        second_pass(s, cb, c);
    }
    s->draw_idx_ind(cb, b, o, n, st);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co,
                                                        uint32_t max, uint32_t st)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw_ind_cnt(cb, b, o, cbuf, co, max, st);
        second_pass(s, cb, c);
    }
    s->draw_ind_cnt(cb, b, o, cbuf, co, max, st);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                               VkDeviceSize co, uint32_t max, uint32_t st)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw_idx_ind_cnt(cb, b, o, cbuf, co, max, st);
        second_pass(s, cb, c);
    }
    s->draw_idx_ind_cnt(cb, b, o, cbuf, co, max, st);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDrawMultiEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawInfoEXT *d, uint32_t ic, uint32_t fi,
                                                   uint32_t st)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw_multi(cb, n, d, ic, fi, st);
        second_pass(s, cb, c);
    }
    s->draw_multi(cb, n, d, ic, fi, st);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDrawMultiIndexedEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawIndexedInfoEXT *d, uint32_t ic,
                                                          uint32_t fi, uint32_t st, const int32_t *vo)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw_multi_idx(cb, n, d, ic, fi, st, vo);
        second_pass(s, cb, c);
    }
    s->draw_multi_idx(cb, n, d, ic, fi, st, vo);
}

static VKAPI_ATTR void VKAPI_CALL d_CmdDrawIndirectByteCountEXT(VkCommandBuffer cb, uint32_t ic, uint32_t fi, VkBuffer b, VkDeviceSize o,
                                                               uint32_t co, uint32_t st)
{
    dual_dev *s = ddev();
    dual_cb *c = split(s, cb);
    if (c) {
        s->draw_byte_cnt(cb, ic, fi, b, o, co, st);
        second_pass(s, cb, c);
    }
    s->draw_byte_cnt(cb, ic, fi, b, o, co, st);
}

void vkb_emu_dual_install(vkb_srv_table *dev)
{
    vkb_emu_device *e = dev->emu;
    if (!(e->flags & VKB_EMU_DUAL_SRC)) return;
    const char *off = vkb_srv_env("VKBRIDGE_DUALSRC_SPLIT");
    if (off && !strcmp(off, "0")) {
        VKB_INFO("emulation: dual-source blending approximated with the first source (VKBRIDGE_DUALSRC_SPLIT=0)");
        return;
    }
    dual_dev *s = calloc(1, sizeof(*s));
    if (!s) return;
    s->e = e;
    pthread_mutex_init(&s->lock, NULL);
    vkb_dispatch *dt = &dev->dt;
#define TAKE(field, fn, slot)        \
    do {                             \
        s->slot = dt->field;         \
        if (s->slot) dt->field = fn; \
    } while (0)
    TAKE(vkDestroyPipeline, d_DestroyPipeline, destroy_pipeline);
    TAKE(vkCmdBindPipeline, d_CmdBindPipeline, bind);
    TAKE(vkCmdDraw, d_CmdDraw, draw);
    TAKE(vkCmdDrawIndexed, d_CmdDrawIndexed, draw_idx);
    TAKE(vkCmdDrawIndirect, d_CmdDrawIndirect, draw_ind);
    TAKE(vkCmdDrawIndexedIndirect, d_CmdDrawIndexedIndirect, draw_idx_ind);
    TAKE(vkCmdDrawIndirectCount, d_CmdDrawIndirectCount, draw_ind_cnt);
    TAKE(vkCmdDrawIndexedIndirectCount, d_CmdDrawIndexedIndirectCount, draw_idx_ind_cnt);
    TAKE(vkCmdDrawMultiEXT, d_CmdDrawMultiEXT, draw_multi);
    TAKE(vkCmdDrawMultiIndexedEXT, d_CmdDrawMultiIndexedEXT, draw_multi_idx);
    TAKE(vkCmdDrawIndirectByteCountEXT, d_CmdDrawIndirectByteCountEXT, draw_byte_cnt);
    TAKE(vkCmdSetDepthWriteEnable, d_CmdSetDepthWriteEnable, set_dw);
    TAKE(vkCmdSetStencilWriteMask, d_CmdSetStencilWriteMask, set_swm);
    TAKE(vkCmdBeginTransformFeedbackEXT, d_CmdBeginTransformFeedbackEXT, begin_xfb);
    TAKE(vkCmdEndTransformFeedbackEXT, d_CmdEndTransformFeedbackEXT, end_xfb);
#undef TAKE
    e->dual = s;
}

void vkb_emu_dual_uninstall(vkb_srv_table *dev)
{
    vkb_emu_device *e = dev->emu;
    dual_dev *s = e ? e->dual : NULL;
    if (!s) return;
    vkb_dispatch *dt = &dev->dt;
#define GIVE(field, fn, slot) \
    do {                      \
        if (dt->field == fn) dt->field = s->slot; \
    } while (0)
    GIVE(vkDestroyPipeline, d_DestroyPipeline, destroy_pipeline);
    GIVE(vkCmdBindPipeline, d_CmdBindPipeline, bind);
    GIVE(vkCmdDraw, d_CmdDraw, draw);
    GIVE(vkCmdDrawIndexed, d_CmdDrawIndexed, draw_idx);
    GIVE(vkCmdDrawIndirect, d_CmdDrawIndirect, draw_ind);
    GIVE(vkCmdDrawIndexedIndirect, d_CmdDrawIndexedIndirect, draw_idx_ind);
    GIVE(vkCmdDrawIndirectCount, d_CmdDrawIndirectCount, draw_ind_cnt);
    GIVE(vkCmdDrawIndexedIndirectCount, d_CmdDrawIndexedIndirectCount, draw_idx_ind_cnt);
    GIVE(vkCmdDrawMultiEXT, d_CmdDrawMultiEXT, draw_multi);
    GIVE(vkCmdDrawMultiIndexedEXT, d_CmdDrawMultiIndexedEXT, draw_multi_idx);
    GIVE(vkCmdDrawIndirectByteCountEXT, d_CmdDrawIndirectByteCountEXT, draw_byte_cnt);
    GIVE(vkCmdSetDepthWriteEnable, d_CmdSetDepthWriteEnable, set_dw);
    GIVE(vkCmdSetStencilWriteMask, d_CmdSetStencilWriteMask, set_swm);
    GIVE(vkCmdBeginTransformFeedbackEXT, d_CmdBeginTransformFeedbackEXT, begin_xfb);
    GIVE(vkCmdEndTransformFeedbackEXT, d_CmdEndTransformFeedbackEXT, end_xfb);
#undef GIVE
    if (s->n_variants || s->n_approx)
        VKB_INFO("emulation: dual-source blending: %llu pipeline(s) drawn in two passes (%llu draw(s)), %llu approximated, %llu draw(s) "
                 "drawn once under transform feedback",
                 (unsigned long long)s->n_variants, (unsigned long long)s->n_draws, (unsigned long long)s->n_approx,
                 (unsigned long long)s->n_once);
    for (int i = 0; i < 256; i++)
        while (s->b[i]) {
            dual_rec *rec = s->b[i];
            s->b[i] = rec->next;
            vkb_emu_divisor_forget(e, rec->variant);
            dev->real.vkDestroyPipeline(dev->device, rec->variant, NULL);
            free(rec);
        }
    pthread_mutex_destroy(&s->lock);
    free(s);
    e->dual = NULL;
}
