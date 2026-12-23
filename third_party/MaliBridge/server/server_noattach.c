/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * noattach: a dynamic rendering with NO attachments reaches the driver at the size its draws use.
 *
 * What was shown (Mali-G925, Witcher 3 DX12 fights): every fight stutter came with the
 * GPU finishing millions of extra fragment tasks in whole multiples of 16.78 M = 16384 x 16384 x 256 / (64 x 64): vkd3d-proton
 * begins the rendering of a draw with no render target and no depth view at the device's maximum framebuffer size and layer
 * count (command.c recompute_fb_size starts at maxFramebufferWidth/Height/Layers and only shrinks to bound views), and a tiler
 * walks every tile of renderArea x layers in the fragment job although only the scissor's tiles get fragments (~120-150 ms a
 * pass at ~1 GHz). Rasterization never leaves the scissor, so the area outside it holds nothing to shade or store.
 *
 * The fix, beneath pv_suspend (it sees whole passes): an attachment-less rendering (no colour view, no depth or stencil view,
 * viewMask 0, no pNext, not suspending/resuming, no secondary contents) is begun at layerCount 1 with renderArea = the union of
 * the command buffer's scissors (inside the app's area; 1x1 when the command buffer has set none yet, since no draw can run
 * without one). A scissor set inside it that the area does not hold ends and begins it again at the union (no attachments:
 * nothing is loaded or stored, dynamic state and bound pipelines stay). Back to the app's own area and layers for the rest of
 * the rendering (one restart) when a graphics pipeline that may draw outside the scissor union or on another layer is bound
 * (static scissor, a stage writing Layer or ViewportIndex, a stage we could not read: libraries, inline or identifier stages, a
 * pipeline we never saw made), and before a query or transform feedback is begun inside it (those must stay in one rendering).
 * Every draw's fragments are the ones the app's rendering would have had (host/noattach_test.sh: counts equal on and off).
 *
 * Secondary contents (11-29, Overwatch on the G720 tablet: DXVK begins UAV-only passes at 16384x16384 with
 * VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT, ~6 a second at ~60 ms each = 46-51 % of GPU time, all left as asked here
 * before): such a rendering holds only vkCmdExecuteCommands, and each secondary it executes is already recorded, with its own
 * dynamic state (a secondary inherits no viewport or scissor; VK_NV_inherited_viewport_scissor: that secondary is not read).
 * Nothing reaches the driver at its vkCmdBeginRendering: the primary's commands inside it (vkCmdExecuteCommands, vkCmdBegin/EndQuery
 * and the indexed forms) are queued, and at its vkCmdEndRendering it is begun once, the queue sent in order, and ended: at 1 layer and
 * the union of every scissor the executed secondaries set while recorded (any index, inside the app's area), or EXACTLY as asked
 * when one of them bound a pipeline that may draw outside its scissors or on another layer (the rules above), executes others
 * itself (nested), inherits the viewport/scissor, or was not recorded through us, or when a query other than occlusion is begun in
 * it (an occlusion query counts samples, which only fragments make, all inside the scissors: the same result at the clamped area).
 * No restart ever, so the 'as asked' case costs nothing over sending it as it came (device round 1, 11-29: the earlier 1x1-then-
 * restart form added a pass to every rendering it gave back, and Overwatch's all went back). One with nothing queued is not sent.
 * Transform feedback begun in it: what is queued goes as asked at once and the rest passes through. Commands of the primary we do not
 * queue (state, labels, timestamps from layers above) reach the driver before the begin: none of them may draw, and a rendering with
 * no attachments has nothing they could depend on. A pipeline with rasterizer discard statically on makes no fragment (round 2 on
 * the G720 tablet: every Overwatch one was such, 'static scissor' only because Vulkan lets those leave out viewport state): safe, and it
 * adds nothing to the area (a rendering of only those reaches the driver at 1x1; its transform feedback, queries and storage writes
 * of earlier stages do not depend on the area). Renderings with SUSPENDING/RESUMING or other flags besides secondary contents:
 * as asked (on Mali pv_suspend, above us, makes suspended chains whole first). The renderArea is not part of a secondary's
 * inheritance (VkCommandBufferInheritanceRenderingInfo has none), so the secondaries stay valid. VKBRIDGE_NOATTACH_SECONDARY=0:
 * secondary contents left as asked (as before 11-29) while the clamp stays on for the rest; a live switch too (<cache dir>/live, read
 * at each such vkCmdBeginRendering: one launch can ABAB it at one spot, server_live.c).
 * A rendering counts as attachment-less with a shading-rate attachment struct of imageView NULL in pNext too (vkd3d-proton chains one
 * into every rendering on GPUs with attachmentFragmentShadingRate: G925; test80 never clamped there); any other pNext: sent as asked.
 * A line every 10 s per device while such renderings come: how many, clamped, left and why (the flags split: suspending, resuming,
 * secondary contents; 11-29, Overwatch on the G720 tablet left 59 a 10 s for 'suspend/resume or secondary').
 * On by default on Mali (Arm's driver and vendor 0x13B5, pv_suspend's rule; Maleoon and other GPUs untouched: no change on
 * working devices); VKBRIDGE_NOATTACH_CLAMP=1 turns it on anywhere, =0 off. Lines: the first clamp per process, a device's totals at its end; the report's row.
 * Our own code from the Vulkan specification.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAXC 8          /* colour attachments (all without a view) kept for a restart */
#define MAXS 16         /* scissors tracked per command buffer */
#define CB_SLOTS 8192   /* command buffer records (open addressing, evicted when full: an evicted record = scissor unknown) */
#define CB_PROBE 8

/* low byte: what decides (P_SAFE alone = may be clamped); P_UNREAD comes with one of the P_U_* reasons (why it was not read); the high
 * byte only describes the pipeline for the first give-back line */
enum { P_SAFE = 1, P_STATIC_SCISSOR = 2, P_LAYER = 4, P_UNREAD = 8, P_U_NOTSEEN = 16, P_U_LIB = 32, P_U_STAGE = 64, P_U_NESTED = 128,
       P_I_DYNSC = 0x100, P_I_VPSTATE = 0x200, P_I_DYNVP = 0x400, P_I_INLINE = 0x800, P_I_DISCARD = 0x1000, P_I_DYNDISCARD = 0x2000,
       P_I_XFB = 0x4000 };
#define P_DECIDE 0xff
#define P_IS_SAFE(f) (((f) & P_DECIDE) == P_SAFE)
enum { K_LAYER, K_STATIC, K_UNREAD, K_QUERY, K_SECUNREAD, K_NOTSEEN, K_LIB, K_STAGE, K_NESTED, K_SECQUERY, K_COUNT };
static const char *const kept_names[K_COUNT] = {"Layer/viewport pipeline", "static scissor", "unread pipeline", "query or xfb",
                                                "secondary not recorded through us", "pipeline never seen made", "pipeline library",
                                                "stage not read", "nested execute or inherited scissor", "non-occlusion query or xfb in "
                                                "a secondary-contents rendering"};
/* the primary's queued commands inside a rendering of secondary contents (sent at its end, in order) */
enum { OP_EXEC, OP_BQ, OP_BQI, OP_EQ, OP_EQI };
typedef struct { uint8_t kind; VkQueryPool pool; uint32_t q, idx, first, n; VkQueryControlFlags f; } qop;

typedef struct {
    VkCommandBuffer cb;
    uint32_t dev;            /* table id */
    int tracked;             /* begun since we saw it: its scissor state is known */
    uint32_t nsc;            /* scissors set so far (indices 0..nsc-1 valid) */
    VkRect2D sc[MAXS];
    uint16_t pipe_flags;     /* the bound graphics pipeline's flags (0: none bound / unknown) */
    int open;                /* inside an attachment-less rendering we clamped */
    VkRenderingInfo app;     /* the app's rendering (pColorAttachments -> col, pNext -> vrs or NULL) */
    VkRenderingFragmentShadingRateAttachmentInfoKHR vrs; /* its shading-rate struct with no view (vkd3d on G925), pNext NULL */
    int has_vrs;
    VkRenderingAttachmentInfo col[MAXC], dep, sten; /* copies: the app's structs are gone after its call returns */
    VkRect2D sent;           /* the area the driver has now */
    int sec;                 /* the open rendering's contents are secondaries: nothing sent yet, the primary's commands queued */
    int sec_bad;             /* -1, or the reason (K_*) it goes to the driver as asked at its end */
    int qany;                /* the union of the executed secondaries' scissors so far */
    int64_t qx0, qy0, qx1, qy1;
    qop *ops;                /* queued commands (malloc'd; freed by rec_clear) */
    uint32_t nops, capops;
    VkCommandBuffer *secl;   /* the queued executes' secondaries */
    uint32_t nsecl, capsecl;
    /* as a recorded secondary: the union of every scissor set (any index) and what makes it unreadable */
    int uany;
    int64_t ux0, uy0, ux1, uy1;
    uint16_t ever;           /* P_* flags of every graphics pipeline bound that is not P_SAFE; P_UNREAD|P_U_NESTED for nested executes, inherited scissor */
    uint64_t bad_pipe;       /* the first such pipeline (for the give-back line) */
    uint16_t bad_flags;
} cbrec;

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static cbrec *cbs;
static int on_dev[VKB_MAX_TABLES];
static PFN_vkBeginCommandBuffer n_begincb[VKB_MAX_TABLES];
static PFN_vkCmdBeginRendering n_begin[VKB_MAX_TABLES];
static PFN_vkCmdEndRendering n_end[VKB_MAX_TABLES];
static PFN_vkCmdSetScissor n_sc[VKB_MAX_TABLES];
static PFN_vkCmdSetScissorWithCount n_scwc[VKB_MAX_TABLES];
static PFN_vkCmdBindPipeline n_bind[VKB_MAX_TABLES];
static PFN_vkCmdBeginQuery n_bq[VKB_MAX_TABLES];
static PFN_vkCmdBeginQueryIndexedEXT n_bqi[VKB_MAX_TABLES];
static PFN_vkCmdBeginTransformFeedbackEXT n_bxfb[VKB_MAX_TABLES];
static PFN_vkCmdExecuteCommands n_exec[VKB_MAX_TABLES];
static PFN_vkCmdEndQuery n_eq[VKB_MAX_TABLES];
static PFN_vkCmdEndQueryIndexedEXT n_eqi[VKB_MAX_TABLES];
static PFN_vkCreateQueryPool n_cqp[VKB_MAX_TABLES];
static PFN_vkDestroyQueryPool n_dqp[VKB_MAX_TABLES];
static uint64_t n_sec_empty[VKB_MAX_TABLES];
static int said_back;
static int sec_on[VKB_MAX_TABLES]; /* secondary contents clamped (VKBRIDGE_NOATTACH_SECONDARY, default on with the clamp) */
static uint64_t n_sec_clamped[VKB_MAX_TABLES], w_sec_clamped[VKB_MAX_TABLES], w_k[VKB_MAX_TABLES][K_COUNT];
static int said_sec;
static PFN_vkCreateShaderModule n_csm[VKB_MAX_TABLES];
static PFN_vkDestroyShaderModule n_dsm[VKB_MAX_TABLES];
static PFN_vkCreateGraphicsPipelines n_cgp[VKB_MAX_TABLES];
static PFN_vkDestroyPipeline n_dp[VKB_MAX_TABLES];

/* per device totals */
static uint64_t n_clamped[VKB_MAX_TABLES], n_restart[VKB_MAX_TABLES], n_kept[VKB_MAX_TABLES][K_COUNT], n_skip_flags[VKB_MAX_TABLES],
    n_skip_unknown[VKB_MAX_TABLES], n_all;
/* the 10-s line (a fix that never fires shows in one log): renderings shaped attachment-less (no views, no multiview) and those left
 * as asked for their pNext (a struct other than a shading-rate attachment with no view), with the totals at the last line */
static uint64_t n_shaped[VKB_MAX_TABLES], n_skip_pnext[VKB_MAX_TABLES];
static uint64_t w_shaped[VKB_MAX_TABLES], w_clamped[VKB_MAX_TABLES], w_pnext[VKB_MAX_TABLES], w_flags[VKB_MAX_TABLES], w_unknown[VKB_MAX_TABLES],
    w_kept[VKB_MAX_TABLES], w_fsr[VKB_MAX_TABLES];
/* the renderings left for their flags, by flag (one rendering may count under two): suspending, resuming, secondary contents */
static uint64_t n_f_susp[VKB_MAX_TABLES], n_f_res[VKB_MAX_TABLES], n_f_sec[VKB_MAX_TABLES], w_f_susp[VKB_MAX_TABLES], w_f_res[VKB_MAX_TABLES],
    w_f_sec[VKB_MAX_TABLES];
static double w_last[VKB_MAX_TABLES];
static uint32_t max_w[VKB_MAX_TABLES], max_h[VKB_MAX_TABLES], max_l[VKB_MAX_TABLES];
static int said;

/* ------------------------------------------------------------------ small handle sets (lk held) */
typedef struct { uint64_t *k; uint16_t *v; size_t cap, n; } hset;
static hset modules; /* modules writing Layer (1) or with transform feedback (2), unreadable ones (0x80) */
static hset pipes;   /* every pipeline made through us -> P_* flags */
static hset qpools;  /* every query pool made through us -> its VkQueryType + 1 */

static size_t hidx(uint64_t k, size_t cap) { k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; return (size_t)k & (cap - 1); }
static int hput(hset *s, uint64_t k, uint16_t v)
{
    if (!k) return 0;
    if ((s->n + 1) * 2 > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 1024;
        uint64_t *nk = calloc(nc, sizeof(*nk));
        uint16_t *nv = calloc(nc, sizeof(*nv));
        if (!nk || !nv) { free(nk); free(nv); return -1; }
        for (size_t i = 0; i < s->cap; i++)
            if (s->k[i] && s->k[i] != UINT64_MAX) {
                size_t j = hidx(s->k[i], nc);
                while (nk[j]) j = (j + 1) & (nc - 1);
                nk[j] = s->k[i];
                nv[j] = s->v[i];
            }
        free(s->k); free(s->v);
        s->k = nk; s->v = nv; s->cap = nc;
        size_t live = 0;
        for (size_t i = 0; i < nc; i++) live += nk[i] != 0;
        s->n = live;
    }
    size_t j = hidx(k, s->cap), tomb = SIZE_MAX;
    while (s->k[j]) {
        if (s->k[j] == k) { s->v[j] = v; return 0; }
        if (s->k[j] == UINT64_MAX && tomb == SIZE_MAX) tomb = j;
        j = (j + 1) & (s->cap - 1);
    }
    if (tomb != SIZE_MAX) j = tomb; else s->n++;
    s->k[j] = k;
    s->v[j] = v;
    return 0;
}
static int hget(const hset *s, uint64_t k, uint16_t *v)
{
    if (!s->cap || !k) return 0;
    size_t j = hidx(k, s->cap);
    while (s->k[j]) {
        if (s->k[j] == k) { *v = s->v[j]; return 1; }
        j = (j + 1) & (s->cap - 1);
    }
    return 0;
}
static void hdel(hset *s, uint64_t k)
{
    if (!s->cap || !k) return;
    size_t j = hidx(k, s->cap);
    while (s->k[j]) {
        if (s->k[j] == k) { s->k[j] = UINT64_MAX; return; } /* tombstone: probe chains stay whole */
        j = (j + 1) & (s->cap - 1);
    }
}

/* ------------------------------------------------------------------ command buffer records (lk held) */
/* a record emptied (its queue freed) */
static void rec_clear(cbrec *r)
{
    free(r->ops);
    free(r->secl);
    memset(r, 0, sizeof(*r));
}

static cbrec *cb_get(VkCommandBuffer cb, int make)
{
    if (!cbs && !(cbs = calloc(CB_SLOTS, sizeof(*cbs)))) return NULL;
    size_t h = hidx((uint64_t)(uintptr_t)cb, CB_SLOTS), empty = SIZE_MAX;
    for (int i = 0; i < CB_PROBE; i++) {
        cbrec *r = &cbs[(h + (size_t)i) & (CB_SLOTS - 1)];
        if (r->cb == cb) return r;
        if (!r->cb && empty == SIZE_MAX) empty = (h + (size_t)i) & (CB_SLOTS - 1);
    }
    if (!make) return NULL;
    cbrec *r = &cbs[empty != SIZE_MAX ? empty : h]; /* full: the home slot's record is let go (its buffer's scissor unknown) */
    rec_clear(r);
    r->cb = cb;
    return r;
}

/* ------------------------------------------------------------------ SPIR-V: a non-fragment stage writing Layer / ViewportIndex */
/* 1: a non-fragment stage writes Layer/ViewportIndex, | 2: transform feedback (Xfb mode); -1: unreadable */
static int spv_writes_layer(const uint32_t *w, size_t words)
{
    if (!w || words < 5 || w[0] != 0x07230203u) return -1; /* unreadable */
    int nonfrag = 0, layer = 0, xfb = 0;
    for (size_t i = 5; i < words;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > words) return -1;
        if (op == 16 && len >= 3 && w[i + 2] == 11) xfb = 2;                                            /* OpExecutionMode Xfb */
        if (op == 15 && len >= 3 && w[i + 1] != 4) nonfrag = 1;                                         /* OpEntryPoint, model != Fragment */
        if (op == 71 && len >= 4 && w[i + 2] == 11 && (w[i + 3] == 9 || w[i + 3] == 10)) layer = 1;     /* OpDecorate BuiltIn Layer/ViewportIndex */
        if (op == 72 && len >= 5 && w[i + 3] == 11 && (w[i + 4] == 9 || w[i + 4] == 10)) layer = 1;     /* OpMemberDecorate */
        i += len;
    }
    return (nonfrag && layer) | xfb;
}

/* ------------------------------------------------------------------ hooks */
/* the calling device's table id; a call with no current table (a layer's own thread) takes the first device we are on: the
 * next functions are the driver's (same entry points for every device of one driver) */
static uint32_t tid(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->id < VKB_MAX_TABLES && on_dev[t->id]) return t->id;
    for (uint32_t i = 0; i < VKB_MAX_TABLES; i++)
        if (on_dev[i]) return i;
    return t && t->id < VKB_MAX_TABLES ? t->id : 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL na_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *al, VkShaderModule *m)
{
    uint32_t id = tid();
    VkResult r = n_csm[id] ? n_csm[id](d, ci, al, m) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS && ci && m) {
        int lw = spv_writes_layer(ci->pCode, ci->codeSize / 4);
        if (lw) {
            pthread_mutex_lock(&lk);
            hput(&modules, (uint64_t)(uintptr_t)*m, lw > 0 ? (uint16_t)lw : 0x80); /* 1 Layer, 2 xfb, 0x80 unreadable */
            pthread_mutex_unlock(&lk);
        }
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL na_DestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *al)
{
    uint32_t id = tid();
    if (m) {
        pthread_mutex_lock(&lk);
        hdel(&modules, (uint64_t)(uintptr_t)m);
        pthread_mutex_unlock(&lk);
    }
    if (n_dsm[id]) n_dsm[id](d, m, al);
}

static uint16_t pipe_flags(const VkGraphicsPipelineCreateInfo *ci)
{
    uint16_t f = P_SAFE;
    int dyn_sc = 0;
    if (ci->pDynamicState)
        for (uint32_t i = 0; i < ci->pDynamicState->dynamicStateCount; i++) {
            VkDynamicState s = ci->pDynamicState->pDynamicStates[i];
            if (s == VK_DYNAMIC_STATE_SCISSOR || s == VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT) dyn_sc = 1;
            if (s == VK_DYNAMIC_STATE_VIEWPORT || s == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) f |= P_I_DYNVP;
            if (s == VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE) f |= P_I_DYNDISCARD;
        }
    if (dyn_sc) f |= P_I_DYNSC;
    if (ci->pViewportState) f |= P_I_VPSTATE;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR || b->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT)
            f |= P_UNREAD | P_U_LIB;
    if (!dyn_sc && ci->pViewportState) f |= P_STATIC_SCISSOR; /* no dynamic scissor: the pipeline's own rectangles */
    if (!dyn_sc && !ci->pViewportState && !(f & P_UNREAD)) f |= P_STATIC_SCISSOR; /* none given: nothing to bound it by */
    for (uint32_t i = 0; i < ci->stageCount && ci->pStages; i++) {
        const VkPipelineShaderStageCreateInfo *st = &ci->pStages[i];
        if (st->stage == VK_SHADER_STAGE_FRAGMENT_BIT) continue;
        if (st->module) {
            uint16_t v = 0;
            if (hget(&modules, (uint64_t)(uintptr_t)st->module, &v))
                f |= (v & 0x80) ? (P_UNREAD | P_U_STAGE) : (uint16_t)(((v & 1) ? P_LAYER : 0) | ((v & 2) ? P_I_XFB : 0));
            continue;
        }
        f |= P_I_INLINE;
        const VkShaderModuleCreateInfo *inl = NULL;
        for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) inl = (const void *)b;
        int lw = inl ? spv_writes_layer(inl->pCode, inl->codeSize / 4) : -1;
        if (lw) f |= lw < 0 ? (P_UNREAD | P_U_STAGE) : (uint16_t)(((lw & 1) ? P_LAYER : 0) | ((lw & 2) ? P_I_XFB : 0));
    }
    /* rasterizer discard on, statically (not a dynamic state): no fragment at all, whatever its stages or scissor (stream output /
     * vertex-only work: DXVK's on Overwatch, 11-29 round 2: no viewport state, no dynamic scissor = what Vulkan allows only with
     * static discard). Safe for the clamp, nothing to add to the area; a library's rasterization state is not ours to read. */
    if (!(f & (P_I_DYNDISCARD | P_U_LIB)) && ci->pRasterizationState && ci->pRasterizationState->rasterizerDiscardEnable)
        f = (uint16_t)(P_SAFE | P_I_DISCARD | (f & ~P_DECIDE));
    return f;
}

static VKAPI_ATTR VkResult VKAPI_CALL na_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                 const VkAllocationCallbacks *al, VkPipeline *out)
{
    uint32_t id = tid();
    VkResult r = n_cgp[id] ? n_cgp[id](d, c, n, ci, al, out) : VK_ERROR_INITIALIZATION_FAILED;
    if (ci && out) {
        pthread_mutex_lock(&lk);
        for (uint32_t i = 0; i < n; i++)
            if (out[i]) hput(&pipes, (uint64_t)(uintptr_t)out[i], pipe_flags(&ci[i]));
        pthread_mutex_unlock(&lk);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL na_DestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *al)
{
    uint32_t id = tid();
    if (p) {
        pthread_mutex_lock(&lk);
        hdel(&pipes, (uint64_t)(uintptr_t)p);
        pthread_mutex_unlock(&lk);
    }
    if (n_dp[id]) n_dp[id](d, p, al);
}

static VKAPI_ATTR VkResult VKAPI_CALL na_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    uint32_t id = tid();
    pthread_mutex_lock(&lk);
    cbrec *r = cb_get(cb, 1);
    if (r) {
        rec_clear(r);
        r->cb = cb;
        r->dev = id;
        r->tracked = 1;
        if (bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) && bi->pInheritanceInfo)
            for (const VkBaseInStructure *b = bi->pInheritanceInfo->pNext; b; b = b->pNext)
                if (b->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_VIEWPORT_SCISSOR_INFO_NV &&
                    ((const VkCommandBufferInheritanceViewportScissorInfoNV *)b)->viewportScissor2D)
                    r->ever |= P_UNREAD | P_U_NESTED; /* its scissor is the primary's: not read */
    }
    pthread_mutex_unlock(&lk);
    return n_begincb[id] ? n_begincb[id](cb, bi) : VK_ERROR_INITIALIZATION_FAILED;
}

/* no attachment views, no multiview (pNext not looked at) */
static int shaped(const VkRenderingInfo *ri)
{
    if (!ri || ri->viewMask || ri->colorAttachmentCount > MAXC) return 0;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++)
        if (ri->pColorAttachments[i].imageView) return 0;
    if (ri->pDepthAttachment && ri->pDepthAttachment->imageView) return 0;
    if (ri->pStencilAttachment && ri->pStencilAttachment->imageView) return 0;
    return 1;
}

/* pNext of a shaped rendering: nothing, or ONE shading-rate attachment struct with imageView NULL (vkd3d-proton chains it into every
 * rendering on GPUs with attachmentFragmentShadingRate, view NULL when the app set no shading-rate image: command.c 3b5dd10
 * :23339-23351; a NULL view is no shading-rate image). Anything else: the rendering is sent as asked. *vrs gets a copy (pNext NULL). */
static int pnext_ok(const VkRenderingInfo *ri, VkRenderingFragmentShadingRateAttachmentInfoKHR *vrs, int *has_vrs)
{
    *has_vrs = 0;
    for (const VkBaseInStructure *p = (const VkBaseInStructure *)ri->pNext; p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR || *has_vrs) return 0;
        const VkRenderingFragmentShadingRateAttachmentInfoKHR *v = (const VkRenderingFragmentShadingRateAttachmentInfoKHR *)p;
        if (v->imageView) return 0;
        *vrs = *v;
        vrs->pNext = NULL;
        *has_vrs = 1;
    }
    return 1;
}

/* every 10 s per device while attachment-less renderings come: how many came, were clamped, were left and why; the line goes into
 * msg (lk held), printed by the caller after letting lk go; 1 = msg filled */
static int ten_s(uint32_t id, char *msg, size_t cap)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec + ts.tv_nsec / 1e9;
    if (!w_last[id]) w_last[id] = now;
    if (now - w_last[id] < 10.0) return 0;
    uint64_t kept = 0;
    for (int k = 0; k < K_COUNT; k++) kept += n_kept[id][k];
    char why[400];
    size_t wl = 0;
    why[0] = 0;
    for (int k = 0; k < K_COUNT && wl < sizeof(why); k++)
        if (n_kept[id][k] - w_k[id][k])
            wl += (size_t)snprintf(why + wl, sizeof(why) - wl, "%s%s %llu", wl ? ", " : " (", kept_names[k], (unsigned long long)(n_kept[id][k] - w_k[id][k]));
    if (wl && wl < sizeof(why) - 1) why[wl++] = ')', why[wl] = 0;
    memcpy(w_k[id], n_kept[id], sizeof(w_k[id]));
    snprintf(msg, cap, "noattach: device %u, last %.0f s: %llu attachment-less rendering(s), %llu clamped (secondary contents %llu), left as asked: %llu for pNext, %llu suspend/resume "
             "or secondary (suspending %llu, resuming %llu, secondary contents %llu), %llu scissor unknown, %llu pipeline/query%s; null shading-rate structs left out (any rendering): %llu", id,
             now - w_last[id], (unsigned long long)(n_shaped[id] - w_shaped[id]),
             (unsigned long long)(n_clamped[id] - w_clamped[id]), (unsigned long long)(n_sec_clamped[id] - w_sec_clamped[id]),
             (unsigned long long)(n_skip_pnext[id] - w_pnext[id]),
             (unsigned long long)(n_skip_flags[id] - w_flags[id]), (unsigned long long)(n_f_susp[id] - w_f_susp[id]),
             (unsigned long long)(n_f_res[id] - w_f_res[id]), (unsigned long long)(n_f_sec[id] - w_f_sec[id]),
             (unsigned long long)(n_skip_unknown[id] - w_unknown[id]),
             (unsigned long long)(kept - w_kept[id]), why, (unsigned long long)(vkb_fsrstrip_stripped(id) - w_fsr[id]));
    w_fsr[id] = vkb_fsrstrip_stripped(id);
    w_shaped[id] = n_shaped[id], w_clamped[id] = n_clamped[id], w_pnext[id] = n_skip_pnext[id], w_flags[id] = n_skip_flags[id];
    w_unknown[id] = n_skip_unknown[id], w_kept[id] = kept, w_last[id] = now;
    w_f_susp[id] = n_f_susp[id], w_f_res[id] = n_f_res[id], w_f_sec[id] = n_f_sec[id], w_sec_clamped[id] = n_sec_clamped[id];
    return 1;
}

/* the union of the scissors set, inside the app's area; 1x1 at the area's corner when none was set */
static VkRect2D wanted(const cbrec *r)
{
    const VkRect2D a = r->app.renderArea;
    int64_t x0 = INT64_MAX, y0 = INT64_MAX, x1 = INT64_MIN, y1 = INT64_MIN;
    for (uint32_t i = 0; i < r->nsc; i++) {
        const VkRect2D *s = &r->sc[i];
        if (!s->extent.width || !s->extent.height) continue;
        if (s->offset.x < x0) x0 = s->offset.x;
        if (s->offset.y < y0) y0 = s->offset.y;
        if ((int64_t)s->offset.x + s->extent.width > x1) x1 = (int64_t)s->offset.x + s->extent.width;
        if ((int64_t)s->offset.y + s->extent.height > y1) y1 = (int64_t)s->offset.y + s->extent.height;
    }
    int64_t ax0 = a.offset.x, ay0 = a.offset.y, ax1 = ax0 + a.extent.width, ay1 = ay0 + a.extent.height;
    if (x0 == INT64_MAX) return (VkRect2D){a.offset, {1, 1}};
    if (x0 < ax0) x0 = ax0;
    if (y0 < ay0) y0 = ay0;
    if (x1 > ax1) x1 = ax1;
    if (y1 > ay1) y1 = ay1;
    if (x1 <= x0 || y1 <= y0) return (VkRect2D){a.offset, {1, 1}};
    return (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
}

static int holds(VkRect2D o, VkRect2D i)
{
    return i.offset.x >= o.offset.x && i.offset.y >= o.offset.y && (int64_t)i.offset.x + i.extent.width <= (int64_t)o.offset.x + o.extent.width &&
           (int64_t)i.offset.y + i.extent.height <= (int64_t)o.offset.y + o.extent.height;
}

/* the app's rendering from the record (lk held) */
static VkRenderingInfo app_info(cbrec *r)
{
    VkRenderingInfo app = r->app;
    app.pNext = r->has_vrs ? &r->vrs : NULL;
    app.pColorAttachments = r->app.colorAttachmentCount ? r->col : NULL;
    app.pDepthAttachment = r->app.pDepthAttachment ? &r->dep : NULL;
    app.pStencilAttachment = r->app.pStencilAttachment ? &r->sten : NULL;
    return app;
}

static int kept_reason(uint16_t f)
{
    return (f & P_LAYER) ? K_LAYER : (f & P_STATIC_SCISSOR) ? K_STATIC : (f & P_U_NOTSEEN) ? K_NOTSEEN : (f & P_U_LIB) ? K_LIB
         : (f & P_U_STAGE) ? K_STAGE : (f & P_U_NESTED) ? K_NESTED : K_UNREAD;
}

/* end the driver's rendering and begin it again at [area] / [layers] (lk NOT held: calls down) */
static void restart(uint32_t id, VkCommandBuffer cb, const VkRenderingInfo *app, VkRect2D area, uint32_t layers)
{
    VkRenderingInfo ri = *app;
    ri.renderArea = area;
    ri.layerCount = layers;
    n_end[id](cb);
    n_begin[id](cb, &ri);
}

/* the rest of this rendering at the app's own area and layers (one restart), for reason k */
static void give_back(uint32_t id, cbrec *r, int k)
{
    if (r->sec) { /* secondary contents: nothing sent yet; it goes as asked at its end (no restart, no extra pass) */
        if (r->sec_bad < 0) r->sec_bad = k;
        return;
    }
    VkRenderingInfo app = app_info(r);
    VkRenderingAttachmentInfo col[MAXC], dep = r->dep, sten = r->sten; /* the record may be reused once lk is let go */
    VkRenderingFragmentShadingRateAttachmentInfoKHR vrs = r->vrs;
    if (app.pNext) app.pNext = &vrs;
    memcpy(col, r->col, sizeof(col));
    if (app.pColorAttachments) app.pColorAttachments = col;
    if (app.pDepthAttachment) app.pDepthAttachment = &dep;
    if (app.pStencilAttachment) app.pStencilAttachment = &sten;
    r->open = 0;
    n_kept[id][k]++;
    VkCommandBuffer cb = r->cb;
    pthread_mutex_unlock(&lk);
    restart(id, cb, &app, app.renderArea, app.layerCount);
    pthread_mutex_lock(&lk);
}

static VKAPI_ATTR void VKAPI_CALL na_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    uint32_t id = tid();
    if (!n_begin[id]) return;
    if (!shaped(ri)) { n_begin[id](cb, ri); return; }
    VkRenderingFragmentShadingRateAttachmentInfoKHR vrs;
    int has_vrs;
    const VkRenderingFlags no = VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT | VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
    char msg[1024];
    pthread_mutex_lock(&lk);
    n_shaped[id]++;
    int say = ten_s(id, msg, sizeof(msg));
    pthread_mutex_unlock(&lk);
    if (say) VKB_INFO("%s", msg);
    pthread_mutex_lock(&lk);
    if (!pnext_ok(ri, &vrs, &has_vrs)) {
        n_skip_pnext[id]++;
        pthread_mutex_unlock(&lk);
        n_begin[id](cb, ri);
        return;
    }
    cbrec *r = cb_get(cb, 0);
    if (ri->flags == VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT && vkb_live_get(VKB_LIVE_NOATTACH_SECONDARY, sec_on[id]) &&
        n_exec[id] && r) {
        /* contents in secondaries: nothing reaches the driver until its end; the primary's commands inside it are queued
         * (na_CmdExecuteCommands, queries) and sent then, at the union of the executed secondaries' scissors or as asked */
        uint32_t w = ri->renderArea.extent.width, h = ri->renderArea.extent.height, l = ri->layerCount;
        if ((uint64_t)w * h * l > (uint64_t)max_w[id] * max_h[id] * max_l[id]) max_w[id] = w, max_h[id] = h, max_l[id] = l;
        r->app = *ri;
        r->app.pNext = NULL;
        r->vrs = has_vrs ? vrs : (VkRenderingFragmentShadingRateAttachmentInfoKHR){0};
        r->has_vrs = has_vrs;
        for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) r->col[i] = ri->pColorAttachments[i];
        if (ri->pDepthAttachment) r->dep = *ri->pDepthAttachment;
        if (ri->pStencilAttachment) r->sten = *ri->pStencilAttachment;
        r->sent = ri->renderArea;
        r->open = 1;
        r->sec = 1;
        r->sec_bad = -1;
        r->qany = 0;
        r->nops = r->nsecl = 0;
        pthread_mutex_unlock(&lk);
        return;
    }
    if (ri->flags & no) {
        n_skip_flags[id]++;
        if (ri->flags & VK_RENDERING_SUSPENDING_BIT) n_f_susp[id]++;
        if (ri->flags & VK_RENDERING_RESUMING_BIT) n_f_res[id]++;
        if (ri->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) n_f_sec[id]++;
        pthread_mutex_unlock(&lk);
        n_begin[id](cb, ri);
        return;
    }
    uint32_t w = ri->renderArea.extent.width, h = ri->renderArea.extent.height, l = ri->layerCount;
    if ((uint64_t)w * h * l > (uint64_t)max_w[id] * max_h[id] * max_l[id]) max_w[id] = w, max_h[id] = h, max_l[id] = l;
    if (!r || !r->tracked) { /* its scissor unknown (a record let go): as the app asked */
        n_skip_unknown[id]++;
        pthread_mutex_unlock(&lk);
        n_begin[id](cb, ri);
        return;
    }
    if (r->pipe_flags && !P_IS_SAFE(r->pipe_flags)) { /* a pipeline already bound that may draw outside the scissor or on a layer */
        n_kept[id][(r->pipe_flags & P_LAYER) ? K_LAYER : (r->pipe_flags & P_STATIC_SCISSOR) ? K_STATIC : K_UNREAD]++;
        pthread_mutex_unlock(&lk);
        n_begin[id](cb, ri);
        return;
    }
    r->app = *ri;
    r->app.pNext = NULL; /* app_info() points it at the copy */
    r->vrs = has_vrs ? vrs : (VkRenderingFragmentShadingRateAttachmentInfoKHR){0};
    r->has_vrs = has_vrs;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) r->col[i] = ri->pColorAttachments[i];
    if (ri->pDepthAttachment) r->dep = *ri->pDepthAttachment;
    if (ri->pStencilAttachment) r->sten = *ri->pStencilAttachment;
    r->sent = wanted(r);
    r->open = 1;
    r->sec = 0;
    r->nops = r->nsecl = 0;
    n_clamped[id]++;
    uint64_t all = ++n_all;
    VkRenderingInfo out = *ri;
    out.renderArea = r->sent;
    out.layerCount = 1;
    pthread_mutex_unlock(&lk);
    if (all == 1 && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        VKB_INFO("noattach: an attachment-less rendering of %ux%ux%u reached the driver as %ux%ux1 (VKBRIDGE_NOATTACH_CLAMP=0 turns it off)", w, h, l,
                 out.renderArea.extent.width, out.renderArea.extent.height);
    n_begin[id](cb, &out);
}

static void sec_flush(uint32_t id, cbrec *r, int at_end);

static VKAPI_ATTR void VKAPI_CALL na_CmdEndRendering(VkCommandBuffer cb)
{
    uint32_t id = tid();
    pthread_mutex_lock(&lk);
    cbrec *r = cb_get(cb, 0);
    if (r && r->open && r->sec) {
        sec_flush(id, r, 1); /* sends begin, the queue and the end (or nothing for an empty one); lk let go inside */
        pthread_mutex_unlock(&lk);
        return;
    }
    if (r) r->open = 0, r->sec = 0;
    pthread_mutex_unlock(&lk);
    if (n_end[id]) n_end[id](cb);
}

/* after a scissor change: grow the driver's area when it no longer holds the union (lk held on entry and exit) */
static void grow(uint32_t id, cbrec *r)
{
    if (!r->open || r->sec) return; /* secondary contents: the primary's scissor draws nothing there */
    VkRect2D want = wanted(r);
    if (holds(r->sent, want)) return;
    /* the new area holds the old one too (draws already recorded stay inside) */
    VkRect2D u = r->sent;
    int64_t x0 = u.offset.x < want.offset.x ? u.offset.x : want.offset.x, y0 = u.offset.y < want.offset.y ? u.offset.y : want.offset.y;
    int64_t x1 = (int64_t)u.offset.x + u.extent.width, y1 = (int64_t)u.offset.y + u.extent.height;
    if ((int64_t)want.offset.x + want.extent.width > x1) x1 = (int64_t)want.offset.x + want.extent.width;
    if ((int64_t)want.offset.y + want.extent.height > y1) y1 = (int64_t)want.offset.y + want.extent.height;
    r->sent = (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
    n_restart[id]++;
    VkRenderingInfo app = app_info(r);
    VkRenderingAttachmentInfo col[MAXC], dep = r->dep, sten = r->sten;
    VkRenderingFragmentShadingRateAttachmentInfoKHR vrs = r->vrs;
    if (app.pNext) app.pNext = &vrs;
    memcpy(col, r->col, sizeof(col));
    if (app.pColorAttachments) app.pColorAttachments = col;
    if (app.pDepthAttachment) app.pDepthAttachment = &dep;
    if (app.pStencilAttachment) app.pStencilAttachment = &sten;
    VkRect2D area = r->sent;
    VkCommandBuffer cb = r->cb;
    pthread_mutex_unlock(&lk);
    restart(id, cb, &app, area, 1);
    pthread_mutex_lock(&lk);
}

static void set_sc(cbrec *r, uint32_t first, uint32_t count, const VkRect2D *s)
{
    for (uint32_t i = 0; i < count; i++) { /* every rectangle, for this command buffer as a secondary */
        if (!s[i].extent.width || !s[i].extent.height) continue;
        int64_t x0 = s[i].offset.x, y0 = s[i].offset.y, x1 = x0 + s[i].extent.width, y1 = y0 + s[i].extent.height;
        if (!r->uany) r->ux0 = x0, r->uy0 = y0, r->ux1 = x1, r->uy1 = y1, r->uany = 1;
        if (x0 < r->ux0) r->ux0 = x0;
        if (y0 < r->uy0) r->uy0 = y0;
        if (x1 > r->ux1) r->ux1 = x1;
        if (y1 > r->uy1) r->uy1 = y1;
    }
    for (uint32_t i = 0; i < count && first + i < MAXS; i++) r->sc[first + i] = s[i];
    if (first + count > r->nsc) r->nsc = first + count > MAXS ? MAXS : first + count;
}

static VKAPI_ATTR void VKAPI_CALL na_CmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D *s)
{
    uint32_t id = tid();
    if (n_sc[id]) n_sc[id](cb, first, count, s);
    pthread_mutex_lock(&lk);
    cbrec *r = cb_get(cb, 0);
    if (r && s) {
        if (first + count > MAXS) r->tracked = 0; /* more than we keep: unknown from now on */
        set_sc(r, first, count, s);
        if (!r->tracked && r->open) give_back(id, r, K_UNREAD);
        else grow(id, r);
    }
    pthread_mutex_unlock(&lk);
}

static VKAPI_ATTR void VKAPI_CALL na_CmdSetScissorWithCount(VkCommandBuffer cb, uint32_t count, const VkRect2D *s)
{
    uint32_t id = tid();
    if (n_scwc[id]) n_scwc[id](cb, count, s);
    pthread_mutex_lock(&lk);
    cbrec *r = cb_get(cb, 0);
    if (r && s) {
        if (count > MAXS) r->tracked = 0;
        r->nsc = 0;
        set_sc(r, 0, count, s);
        if (!r->tracked && r->open) give_back(id, r, K_UNREAD);
        else grow(id, r);
    }
    pthread_mutex_unlock(&lk);
}

static VKAPI_ATTR void VKAPI_CALL na_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    uint32_t id = tid();
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        pthread_mutex_lock(&lk);
        cbrec *r = cb_get(cb, 0);
        if (r) {
            uint16_t f = 0;
            if (!hget(&pipes, (uint64_t)(uintptr_t)p, &f)) f = P_UNREAD | P_U_NOTSEEN; /* never seen made: not read */
            r->pipe_flags = f;
            if (!P_IS_SAFE(f)) {
                if (!r->bad_pipe) r->bad_pipe = (uint64_t)(uintptr_t)p, r->bad_flags = f;
                r->ever |= f & P_DECIDE & ~P_SAFE;
            }
            if (r->open && !P_IS_SAFE(f)) give_back(id, r, kept_reason(f));
        }
        pthread_mutex_unlock(&lk);
    }
    if (n_bind[id]) n_bind[id](cb, bp, p);
}


/* queue one command of the primary inside a rendering of secondary contents (lk held); 0: out of memory */
static int q_op(cbrec *r, qop o)
{
    if (r->nops == r->capops) {
        uint32_t nc = r->capops ? r->capops * 2 : 8;
        qop *n = realloc(r->ops, nc * sizeof(*n));
        if (!n) return 0;
        r->ops = n, r->capops = nc;
    }
    r->ops[r->nops++] = o;
    return 1;
}

/* the first time a rendering of secondary contents goes as asked: why (lk held; the line printed by the caller) */
static int say_back(cbrec *r, int k, const cbrec *q, uint32_t i, uint32_t n, VkCommandBuffer s, char *msg, size_t cap)
{
    if (said_back) return 0;
    said_back = 1;
    if (q || s)
        snprintf(msg, cap, "noattach: first secondary-contents rendering left as asked: %s; secondary %u of %u (%p) %s, flags 0x%x; its first "
                 "unsafe pipeline 0x%llx (%s), flags 0x%x (dynamic scissor %s, viewport state given %s, dynamic viewport %s, inline stage %s, "
                 "library %s, stage not read %s, Layer writer %s, static scissor %s, rasterizer discard %s, transform feedback %s)", kept_names[k],
                 i + 1, n, (void *)s,
                 q ? "recorded through us" : "NOT recorded through us", q ? q->ever : 0, q ? (unsigned long long)q->bad_pipe : 0ULL,
                 !q || !q->bad_pipe ? "none" : (q->bad_flags & P_U_NOTSEEN) ? "NEVER seen made by vkCreateGraphicsPipelines" : "made through our hook",
                 q ? q->bad_flags : 0, q && (q->bad_flags & P_I_DYNSC) ? "yes" : "no", q && (q->bad_flags & P_I_VPSTATE) ? "yes" : "no",
                 q && (q->bad_flags & P_I_DYNVP) ? "yes" : "no", q && (q->bad_flags & P_I_INLINE) ? "yes" : "no",
                 q && (q->bad_flags & P_U_LIB) ? "yes" : "no", q && (q->bad_flags & P_U_STAGE) ? "yes" : "no",
                 q && (q->bad_flags & P_LAYER) ? "yes" : "no", q && (q->bad_flags & P_STATIC_SCISSOR) ? "yes" : "no",
                 q && (q->bad_flags & P_I_DYNDISCARD) ? "dynamic" : q && (q->bad_flags & P_I_DISCARD) ? "static on" : "static off",
                 q && (q->bad_flags & P_I_XFB) ? "yes" : "no");
    else
        snprintf(msg, cap, "noattach: first secondary-contents rendering left as asked: %s (a command of the primary inside it)", kept_names[k]);
    (void)r;
    return 1;
}

/* inside a rendering of secondary contents: the executed secondaries' scissors join the union, or one of them marks the rendering
 * 'as asked'; the execute is queued, nothing reaches the driver before the rendering's end */
static VKAPI_ATTR void VKAPI_CALL na_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *secs)
{
    uint32_t id = tid();
    char msg[900];
    int say = 0;
    pthread_mutex_lock(&lk);
    cbrec *r = cb_get(cb, 0);
    if (r) r->ever |= P_UNREAD | P_U_NESTED; /* as a secondary itself (nested executes): not read */
    if (r && r->open && r->sec && secs) {
        for (uint32_t i = 0; i < n && r->sec_bad < 0; i++) {
            cbrec *q = cb_get(secs[i], 0);
            if (!q) { r->sec_bad = K_SECUNREAD; say = say_back(r, K_SECUNREAD, NULL, i, n, secs[i], msg, sizeof(msg)); break; }
            if (q->ever) { r->sec_bad = kept_reason(q->ever); say = say_back(r, r->sec_bad, q, i, n, secs[i], msg, sizeof(msg)); break; }
            if (!q->uany) continue;
            if (!r->qany) r->qx0 = q->ux0, r->qy0 = q->uy0, r->qx1 = q->ux1, r->qy1 = q->uy1, r->qany = 1;
            if (q->ux0 < r->qx0) r->qx0 = q->ux0;
            if (q->uy0 < r->qy0) r->qy0 = q->uy0;
            if (q->ux1 > r->qx1) r->qx1 = q->ux1;
            if (q->uy1 > r->qy1) r->qy1 = q->uy1;
        }
        int ok = 1;
        if (r->nsecl + n > r->capsecl) {
            uint32_t nc = r->capsecl ? r->capsecl : 16;
            while (nc < r->nsecl + n) nc *= 2;
            VkCommandBuffer *nl = realloc(r->secl, nc * sizeof(*nl));
            if (nl) r->secl = nl, r->capsecl = nc;
            else ok = 0;
        }
        if (ok && q_op(r, (qop){OP_EXEC, VK_NULL_HANDLE, 0, 0, r->nsecl, n, 0})) {
            memcpy(r->secl + r->nsecl, secs, n * sizeof(*secs));
            r->nsecl += n;
            pthread_mutex_unlock(&lk);
            if (say) VKB_INFO("%s", msg);
            return;
        }
        /* out of memory: what is queued goes now as asked, then this execute as it is */
        if (r->sec_bad < 0) r->sec_bad = K_SECUNREAD;
        sec_flush(id, r, 0);
    }
    pthread_mutex_unlock(&lk);
    if (say) VKB_INFO("%s", msg);
    if (n_exec[id]) n_exec[id](cb, n, secs);
}

/* send a rendering of secondary contents (lk held on entry and exit, let go inside): begun at the union of the executed secondaries'
 * scissors (inside the app's area; 1x1 when they set none) or as asked when sec_bad says so, the queued commands in order, and at
 * the end (at_end) its end. A rendering with nothing queued is not sent at all (no attachments: nothing to load, store or draw).
 * at_end 0: begun and the queue sent, the rest of the rendering passes through as asked. */
static void sec_flush(uint32_t id, cbrec *r, int at_end)
{
    VkRenderingInfo app = app_info(r);
    VkRenderingAttachmentInfo col[MAXC], dep = r->dep, sten = r->sten;
    VkRenderingFragmentShadingRateAttachmentInfoKHR vrs = r->vrs;
    if (app.pNext) app.pNext = &vrs;
    memcpy(col, r->col, sizeof(col));
    if (app.pColorAttachments) app.pColorAttachments = col;
    if (app.pDepthAttachment) app.pDepthAttachment = &dep;
    if (app.pStencilAttachment) app.pStencilAttachment = &sten;
    uint32_t nops = r->nops;
    qop *ops = r->ops;
    VkCommandBuffer *secl = r->secl;
    r->ops = NULL, r->secl = NULL, r->nops = r->capops = r->nsecl = r->capsecl = 0; /* ours now (freed below) */
    VkCommandBuffer cb = r->cb;
    VkRenderingInfo out = app;
    char msg[400];
    int say = 0, send = 1;
    if (r->sec_bad >= 0 || !at_end) {
        n_kept[id][r->sec_bad >= 0 ? r->sec_bad : K_SECQUERY]++;
    } else if (!nops) {
        send = 0;
        n_sec_empty[id]++;
    } else {
        const VkRect2D a = r->app.renderArea;
        int64_t ax0 = a.offset.x, ay0 = a.offset.y, ax1 = ax0 + a.extent.width, ay1 = ay0 + a.extent.height;
        int64_t x0 = r->qx0, y0 = r->qy0, x1 = r->qx1, y1 = r->qy1;
        if (x0 < ax0) x0 = ax0;
        if (y0 < ay0) y0 = ay0;
        if (x1 > ax1) x1 = ax1;
        if (y1 > ay1) y1 = ay1;
        out.renderArea = r->qany && x1 > x0 && y1 > y0 ? (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}
                                                       : (VkRect2D){a.offset, {1, 1}};
        out.layerCount = 1;
        n_sec_clamped[id]++;
        n_clamped[id]++;
        if (!said_sec) {
            said_sec = 1;
            say = 1;
            snprintf(msg, sizeof(msg), "noattach: an attachment-less rendering of %ux%ux%u with secondary contents reached the driver as "
                     "%ux%ux1 at (%d,%d) (VKBRIDGE_NOATTACH_SECONDARY=0 or VKBRIDGE_NOATTACH_CLAMP=0 turns it off)", a.extent.width,
                     a.extent.height, r->app.layerCount, out.renderArea.extent.width, out.renderArea.extent.height, out.renderArea.offset.x,
                     out.renderArea.offset.y);
        }
    }
    r->sent = out.renderArea;
    r->open = 0;
    r->sec = 0;
    pthread_mutex_unlock(&lk);
    if (say) VKB_INFO("%s", msg);
    if (send) {
        n_begin[id](cb, &out);
        for (uint32_t i = 0; i < nops; i++) {
            const qop *o = &ops[i];
            switch (o->kind) {
            case OP_EXEC: if (n_exec[id]) n_exec[id](cb, o->n, secl + o->first); break;
            case OP_BQ: if (n_bq[id]) n_bq[id](cb, o->pool, o->q, o->f); break;
            case OP_BQI: if (n_bqi[id]) n_bqi[id](cb, o->pool, o->q, o->f, o->idx); break;
            case OP_EQ: if (n_eq[id]) n_eq[id](cb, o->pool, o->q); break;
            case OP_EQI: if (n_eqi[id]) n_eqi[id](cb, o->pool, o->q, o->idx); break;
            }
        }
        if (at_end) n_end[id](cb);
    }
    free(ops);
    free(secl);
    pthread_mutex_lock(&lk);
}

/* a query or transform feedback begun inside: the rendering must not be split after it -> back to the app's size first */
static void before_scope(VkCommandBuffer cb)
{
    uint32_t id = tid();
    pthread_mutex_lock(&lk);
    cbrec *r = cb_get(cb, 0);
    if (r && r->open) give_back(id, r, K_QUERY);
    pthread_mutex_unlock(&lk);
}

/* a query command of the primary inside a rendering of secondary contents: queued (1), in order with the executes. An occlusion
 * query counts samples that pass, and samples come only from fragments, all inside the scissors the clamp holds: its result is the
 * same at the clamped area. Any other query type: the rendering goes as asked (still queued, same order). Out of memory: 0. */
static int q_query(uint32_t id, VkCommandBuffer cb, qop o, int begin)
{
    int queued = 0;
    char msg[900];
    int say = 0;
    pthread_mutex_lock(&lk);
    cbrec *r = cb_get(cb, 0);
    if (r && r->open && r->sec) {
        if (begin) {
            uint16_t ty = 0;
            if (!(hget(&qpools, (uint64_t)o.pool, &ty) && ty == VK_QUERY_TYPE_OCCLUSION + 1) && r->sec_bad < 0) {
                r->sec_bad = K_SECQUERY;
                say = say_back(r, K_SECQUERY, NULL, 0, 0, VK_NULL_HANDLE, msg, sizeof(msg));
            }
        }
        if (q_op(r, o)) queued = 1;
        else {
            if (r->sec_bad < 0) r->sec_bad = K_SECQUERY;
            sec_flush(id, r, 0);
        }
    }
    pthread_mutex_unlock(&lk);
    if (say) VKB_INFO("%s", msg);
    return queued;
}

static VKAPI_ATTR void VKAPI_CALL na_CmdBeginQuery(VkCommandBuffer cb, VkQueryPool qp, uint32_t q, VkQueryControlFlags f)
{
    uint32_t id = tid();
    if (q_query(id, cb, (qop){OP_BQ, qp, q, 0, 0, 0, f}, 1)) return;
    before_scope(cb);
    if (n_bq[id]) n_bq[id](cb, qp, q, f);
}

static VKAPI_ATTR void VKAPI_CALL na_CmdBeginQueryIndexedEXT(VkCommandBuffer cb, VkQueryPool qp, uint32_t q, VkQueryControlFlags f, uint32_t i)
{
    uint32_t id = tid();
    if (q_query(id, cb, (qop){OP_BQI, qp, q, i, 0, 0, f}, 1)) return;
    before_scope(cb);
    if (n_bqi[id]) n_bqi[id](cb, qp, q, f, i);
}

static VKAPI_ATTR void VKAPI_CALL na_CmdEndQuery(VkCommandBuffer cb, VkQueryPool qp, uint32_t q)
{
    uint32_t id = tid();
    if (q_query(id, cb, (qop){OP_EQ, qp, q, 0, 0, 0, 0}, 0)) return;
    if (n_eq[id]) n_eq[id](cb, qp, q);
}

static VKAPI_ATTR void VKAPI_CALL na_CmdEndQueryIndexedEXT(VkCommandBuffer cb, VkQueryPool qp, uint32_t q, uint32_t i)
{
    uint32_t id = tid();
    if (q_query(id, cb, (qop){OP_EQI, qp, q, i, 0, 0, 0}, 0)) return;
    if (n_eqi[id]) n_eqi[id](cb, qp, q, i);
}

/* transform feedback begun in the primary inside a rendering of secondary contents: what is queued goes now, as asked, and the rest
 * of the rendering passes through (no restart: the same calls the app made) */
static VKAPI_ATTR void VKAPI_CALL na_CmdBeginTransformFeedbackEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o)
{
    uint32_t id = tid();
    pthread_mutex_lock(&lk);
    cbrec *r = cb_get(cb, 0);
    if (r && r->open && r->sec) {
        if (r->sec_bad < 0) r->sec_bad = K_SECQUERY;
        sec_flush(id, r, 0);
    }
    pthread_mutex_unlock(&lk);
    before_scope(cb);
    if (n_bxfb[id]) n_bxfb[id](cb, first, n, b, o);
}

static VKAPI_ATTR VkResult VKAPI_CALL na_CreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *al, VkQueryPool *qp)
{
    uint32_t id = tid();
    VkResult r = n_cqp[id] ? n_cqp[id](d, ci, al, qp) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS && ci && qp && *qp) {
        pthread_mutex_lock(&lk);
        hput(&qpools, (uint64_t)*qp, (uint16_t)(ci->queryType + 1));
        pthread_mutex_unlock(&lk);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL na_DestroyQueryPool(VkDevice d, VkQueryPool qp, const VkAllocationCallbacks *al)
{
    uint32_t id = tid();
    if (qp) {
        pthread_mutex_lock(&lk);
        hdel(&qpools, (uint64_t)qp);
        pthread_mutex_unlock(&lk);
    }
    if (n_dqp[id]) n_dqp[id](d, qp, al);
}

/* ------------------------------------------------------------------ install / end */
#define HOOK(field, store, fn) do { store[t->id] = t->dt.field; if (store[t->id]) t->dt.field = t->real.field = fn; } while (0)

void vkb_noattach_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !t->dt.vkCmdBeginRendering || !t->dt.vkCmdEndRendering || !t->dt.vkBeginCommandBuffer ||
        !t->dt.vkCmdBindPipeline || !t->dt.vkCmdSetScissor || !t->dt.vkCreateGraphicsPipelines || !t->dt.vkCreateShaderModule)
        return;
    const char *v = vkb_srv_env("VKBRIDGE_NOATTACH_CLAMP");
    if (v && *v && !strcmp(v, "0")) {
        VKB_INFO("noattach: off on device %u (VKBRIDGE_NOATTACH_CLAMP=0): renderings without attachments reach the driver at the app's size", t->id);
        return;
    }
    if (!(v && *v)) { /* the default: Mali only */
        VkPhysicalDeviceProperties pp;
        memset(&pp, 0, sizeof(pp));
        if (t->real.vkGetPhysicalDeviceProperties) t->real.vkGetPhysicalDeviceProperties(t->physical, &pp);
        if (!(vkb_driver_id(&t->real, t->physical, t->api_version) == VK_DRIVER_ID_ARM_PROPRIETARY && pp.vendorID == 0x13B5u)) return;
    }
    pthread_mutex_lock(&lk);
    n_clamped[t->id] = n_restart[t->id] = n_skip_flags[t->id] = n_skip_unknown[t->id] = 0;
    n_shaped[t->id] = n_skip_pnext[t->id] = w_shaped[t->id] = w_clamped[t->id] = w_pnext[t->id] = w_flags[t->id] = w_unknown[t->id] = 0;
    w_kept[t->id] = w_fsr[t->id] = 0;
    n_f_susp[t->id] = n_f_res[t->id] = n_f_sec[t->id] = w_f_susp[t->id] = w_f_res[t->id] = w_f_sec[t->id] = 0;
    n_sec_clamped[t->id] = w_sec_clamped[t->id] = n_sec_empty[t->id] = 0;
    memset(w_k[t->id], 0, sizeof(w_k[t->id]));
    const char *sv = vkb_srv_env("VKBRIDGE_NOATTACH_SECONDARY");
    sec_on[t->id] = !(sv && *sv && !strcmp(sv, "0"));
    w_last[t->id] = 0;
    memset(n_kept[t->id], 0, sizeof(n_kept[t->id]));
    max_w[t->id] = max_h[t->id] = max_l[t->id] = 0;
    pthread_mutex_unlock(&lk);
    HOOK(vkBeginCommandBuffer, n_begincb, na_BeginCommandBuffer);
    HOOK(vkCmdBeginRendering, n_begin, na_CmdBeginRendering);
    HOOK(vkCmdEndRendering, n_end, na_CmdEndRendering);
    HOOK(vkCmdSetScissor, n_sc, na_CmdSetScissor);
    HOOK(vkCmdSetScissorWithCount, n_scwc, na_CmdSetScissorWithCount);
    HOOK(vkCmdBindPipeline, n_bind, na_CmdBindPipeline);
    HOOK(vkCmdBeginQuery, n_bq, na_CmdBeginQuery);
    HOOK(vkCmdBeginQueryIndexedEXT, n_bqi, na_CmdBeginQueryIndexedEXT);
    HOOK(vkCmdBeginTransformFeedbackEXT, n_bxfb, na_CmdBeginTransformFeedbackEXT);
    HOOK(vkCmdExecuteCommands, n_exec, na_CmdExecuteCommands);
    HOOK(vkCmdEndQuery, n_eq, na_CmdEndQuery);
    HOOK(vkCmdEndQueryIndexedEXT, n_eqi, na_CmdEndQueryIndexedEXT);
    HOOK(vkCreateQueryPool, n_cqp, na_CreateQueryPool);
    HOOK(vkDestroyQueryPool, n_dqp, na_DestroyQueryPool);
    if (!sec_on[t->id]) VKB_INFO("noattach: secondary contents left as asked on device %u (VKBRIDGE_NOATTACH_SECONDARY=0)", t->id);
    vkb_live_start(); /* VKBRIDGE_NOATTACH_SECONDARY is live: <cache dir>/live flips it within a launch (ABAB at one spot) */
    HOOK(vkCreateShaderModule, n_csm, na_CreateShaderModule);
    HOOK(vkDestroyShaderModule, n_dsm, na_DestroyShaderModule);
    HOOK(vkCreateGraphicsPipelines, n_cgp, na_CreateGraphicsPipelines);
    HOOK(vkDestroyPipeline, n_dp, na_DestroyPipeline);
    on_dev[t->id] = 1;
}

void vkb_noattach_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !on_dev[t->id]) return;
    on_dev[t->id] = 0;
    uint32_t id = t->id;
    pthread_mutex_lock(&lk);
    for (size_t i = 0; cbs && i < CB_SLOTS; i++)
        if (cbs[i].cb && cbs[i].dev == id) rec_clear(&cbs[i]);
    uint64_t c = n_clamped[id], rs = n_restart[id], sf = n_skip_flags[id], su = n_skip_unknown[id], sp = n_skip_pnext[id], k[K_COUNT];
    uint64_t fs = n_f_susp[id], fr = n_f_res[id], fc = n_f_sec[id], scl = n_sec_clamped[id], sem = n_sec_empty[id];
    memcpy(k, n_kept[id], sizeof(k));
    uint32_t w = max_w[id], h = max_h[id], l = max_l[id];
    pthread_mutex_unlock(&lk);
    if (!c && !sf && !su && !sp && !scl && !sem) {
        int any = 0;
        for (int i = 0; i < K_COUNT; i++) any |= k[i] != 0;
        if (!any) return;
    }
    VKB_INFO("noattach: device %u: %llu rendering(s) clamped (largest app size %ux%ux%u), %llu restart(s) on a grown scissor; secondary contents: %llu clamped, %llu empty not sent; back to the "
             "app's size: %s %llu, %s %llu, %s %llu, %s %llu, %s %llu, %s %llu, %s %llu, %s %llu, %s %llu, %s %llu; not clamped: suspend/resume/secondary %llu (suspending %llu, resuming %llu, secondary contents %llu), scissor unknown %llu, pNext %llu",
             id, (unsigned long long)c, w, h, l, (unsigned long long)rs, (unsigned long long)scl, (unsigned long long)sem, kept_names[K_LAYER], (unsigned long long)k[K_LAYER], kept_names[K_STATIC],
             (unsigned long long)k[K_STATIC], kept_names[K_UNREAD], (unsigned long long)k[K_UNREAD], kept_names[K_QUERY],
             (unsigned long long)k[K_QUERY], kept_names[K_SECUNREAD], (unsigned long long)k[K_SECUNREAD], kept_names[K_NOTSEEN],
             (unsigned long long)k[K_NOTSEEN], kept_names[K_LIB], (unsigned long long)k[K_LIB], kept_names[K_STAGE], (unsigned long long)k[K_STAGE],
             kept_names[K_NESTED], (unsigned long long)k[K_NESTED], kept_names[K_SECQUERY], (unsigned long long)k[K_SECQUERY], (unsigned long long)sf, (unsigned long long)fs, (unsigned long long)fr, (unsigned long long)fc,
             (unsigned long long)su, (unsigned long long)sp);
}

/* the report's row: renderings clamped so far in the process (-1: never installed) */
int vkb_noattach_report(uint64_t *clamped, uint64_t *restarts)
{
    int any = 0;
    uint64_t c = 0, rs = 0;
    pthread_mutex_lock(&lk);
    for (int i = 0; i < VKB_MAX_TABLES; i++) {
        any |= on_dev[i];
        c += n_clamped[i];
        rs += n_restart[i];
    }
    pthread_mutex_unlock(&lk);
    *clamped = c;
    *restarts = rs;
    (void)any; /* installed everywhere by default: a row only once something was clamped */
    return c ? 1 : -1;
}
