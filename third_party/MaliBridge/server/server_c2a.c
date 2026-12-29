/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * C2a: No Man's Sky's BC7 encoder draws write the native ASTC 4x4 block, and its copy into the BC texture goes straight into
 * the ASTC backing (VKBRIDGE_NMSENC_FUSE=1, off by default until the device gate).
 *
 * NMS compresses the textures it generates on the GPU: a fragment shader draws one BC7 block per texel into an
 * R32G32B32A32_UINT image, then vkCmdCopyImage puts those texels into the BC7 image. The bridge holds that image as ASTC 4x4
 * (server_emu_bcn.c) and took each such copy to a staging buffer and a transcode dispatch: ~88k small copies per world load on
 * a Mali-G720 tablet, 13-14.5 s of GPU time a load, each with its own staging copy, dispatch and barriers (the census
 * counter: NMS barriers every image right after its copy, so no batching helps).
 *
 * Here: server_nmsenc.c makes a 'fused twin' of the (unrolled) encoder module, our BC7 -> ASTC transcoder linked in after its
 * last store (byte-identical to encoder -> BC7 -> the shipped compute transcoder on lavapipe, host/nmsenc_test.sh). Every
 * graphics pipeline with that fragment shader gets two twins (BC_QUALITY, specialization constant 0, frozen to 0 and 1 into two
 * modules: no specialization info; the rest of the create info as the game's), made by a thread of the device from the kept
 * create info after the game's pipeline (until then its draws take today's path). When the game binds the encoder pipeline inside a render pass whose one
 * attachment is a view of a 16-byte-texel image (layer 0, one layer), the twin of the quality that level_quality's rule gives
 * for the area (4w x 4h texels >= 1024x1024: fast) is bound instead, and the target level is marked 'holds native ASTC at
 * q'. A copy from a marked level into a BC7 image held as ASTC 4x4 is then a plain copy (server_emu_bcn.c copy_blocks_in):
 * no staging, no dispatch, no scratch.
 *
 * Marks are per target level: the rectangles draws wrote (the pass area within viewport and scissor slot 0), newest last, each
 * with what it left (native at q0 / q1 from a twin, BC blocks from any other pipeline's draw or an attachment clear). Another
 * pipeline in the encoder's pass is bound and draws as the game made it; a copy region a twin's rectangle covers goes straight into
 * the backing, a region other draws left takes today's path. What stops it (per process, logged once, counted): a copy region of
 * texels both a twin and another pipeline wrote, a marked image used other than copied into a BC image (copy elsewhere, blit,
 * resolve, read back, named in a descriptor: server_emu_bcn.c's census hooks), a marked source copied into a BC image not held as
 * ASTC 4x4 (that one copy is skipped: the texture may be stale once). Not covered: secondary command buffers, layered targets,
 * pipeline libraries (no twin; counted).
 * One line in the BC copies cadence: twins made (ms), fused binds by quality, direct copies, quality at copy time other than
 * at the draw, fallbacks.
 */
#define _GNU_SOURCE
#include "server_c2a.h"
#include "server_nmsenc.h"
#include "nmsenc_xform.h"
#include "vkb_server.h"
#include "server_pipekeep.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define C2A_ENC_MAX 1024 /* encoder pipelines with twins (B1 on the X820, 12-06: 66 alive, a table of 64 left two without twins) */
#define C2A_MODS 64      /* encoder shader modules */
#define C2A_VIEWS 1024   /* views of 8/16-byte uint images */
#define C2A_FBS 1024
#define C2A_MARKS 256
#define C2A_CBS 256
#define C2A_RECTS 8      /* per target level: the areas draws wrote, newest last */
#define C2A_PST 4096     /* buckets: graphics pipelines' static viewport / scissor */
#define C2A_DYN 4096     /* direct-mapped: command buffers' dynamic viewport / scissor slot 0 */

typedef struct {
    VkPipeline orig, twin[2];
    uint64_t serial; /* which create of orig (a handle may come again after a destroy) */
} c2a_enc;

typedef struct {
    VkImageView view;
    VkImage image;
    uint32_t mip;
} c2a_view;

/* what one draw (or a pass with no draw that wrote its area) left in a rectangle of a target level */
typedef struct {
    VkRect2D r;
    int8_t q; /* 0 / 1: native ASTC blocks a twin drew at that quality; -1: BC blocks (another pipeline); -2: not known */
} c2a_rect;

typedef struct {
    VkImage image;
    uint8_t n[16];
    c2a_rect e[16][C2A_RECTS];
} c2a_mark;

/* a graphics pipeline's viewport / scissor slot 0 when they are not dynamic (C2A_PST buckets) */
typedef struct c2a_pst {
    struct c2a_pst *next;
    VkPipeline p;
    uint8_t has_vp, has_sc;
    VkRect2D vp, sc;
} c2a_pst;

typedef struct {
    VkCommandBuffer cb;
    uint8_t has_vp, has_sc;
    VkRect2D vp, sc;
} c2a_dyn;

typedef struct {
    VkCommandBuffer cb;
    const c2a_enc *bound; /* the encoder pipeline the game bound (NULL: another) */
    VkPipeline drv;       /* what the driver has bound */
    VkPipeline app;       /* what the game has bound */
    int in_pass, tgt_ok, fused_in_pass, q, draws, load_writes, other_bound;
    VkRect2D area;
    VkImage tgt;
    uint32_t mip;
} c2a_cb;

typedef struct vkb_c2a {
    pthread_mutex_t lk;
    vkb_srv_table *t;
    vkb_dispatch next;
    VkShaderModule fused_mod[2]; /* the fused twin with BC_QUALITY frozen to 0 / 1 */
    int fused_idx;          /* the encoder whose twin fused_mod is (-1: none made) */
    struct { VkShaderModule m; int idx; } mods[C2A_MODS];
    c2a_enc enc[C2A_ENC_MAX];
    uint32_t nenc;          /* atomic: entries used (dead ones have orig 0) */
    c2a_view views[C2A_VIEWS];
    struct { VkFramebuffer fb; VkImageView v; } fbs[C2A_FBS];
    c2a_mark marks[C2A_MARKS];
    c2a_cb cbs[C2A_CBS];
    uint32_t ncbs;          /* atomic: cb states alive */
    c2a_pst *pst[C2A_PST];
    c2a_dyn dyn[C2A_DYN];
    uint64_t serial;        /* under lk */
    vkb_pk *pk;             /* kept create infos of encoder pipelines until their twins are made */
    pthread_mutex_t jlk;    /* the twin thread's queue */
    pthread_cond_t jcv;
    struct c2a_job *jh, *jt;
    pthread_t jth;
    int jstarted, jstop;
} vkb_c2a;

static int g_off;                  /* atomic: fused picks off for the process */
static uint64_t g_cnt[C2A_COUNT];  /* atomic */
static uint64_t g_told[C2A_COUNT];
static double g_twin_ms;           /* under the device lock */
static int g_told_other;           /* atomic */
static const char *g_off_why;

static vkb_c2a *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t ? t->c2a : NULL;
}

void vkb_c2a_count(int what) { __atomic_add_fetch(&g_cnt[what], 1, __ATOMIC_RELAXED); }

void vkb_c2a_off(const char *why)
{
    if (__atomic_exchange_n(&g_off, 1, __ATOMIC_RELAXED)) return;
    g_off_why = why;
    vkb_c2a_count(C2A_FALLBACK);
    VKB_WARN("C2a (NMS encoder + our transcoder in one draw): off for the rest of the process: %s (the one texture involved may be wrong once)", why);
}

int vkb_c2a_is_off(void) { return __atomic_load_n(&g_off, __ATOMIC_RELAXED); }

/* ---- marks: per target level, the rectangles draws wrote (newest last) and what each left there */
static c2a_mark *mark_find(vkb_c2a *g, VkImage img, int add)
{
    c2a_mark *free_slot = NULL;
    for (uint32_t i = 0; i < C2A_MARKS; i++) {
        if (g->marks[i].image == img) return &g->marks[i];
        if (!g->marks[i].image && !free_slot) free_slot = &g->marks[i];
    }
    if (!add || !free_slot) return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->image = img;
    return free_slot;
}

static int rect_empty(VkRect2D r) { return !r.extent.width || !r.extent.height; }

static VkRect2D rect_and(VkRect2D a, VkRect2D b)
{
    int64_t x0 = a.offset.x > b.offset.x ? a.offset.x : b.offset.x, y0 = a.offset.y > b.offset.y ? a.offset.y : b.offset.y;
    int64_t ax1 = (int64_t)a.offset.x + a.extent.width, bx1 = (int64_t)b.offset.x + b.extent.width;
    int64_t ay1 = (int64_t)a.offset.y + a.extent.height, by1 = (int64_t)b.offset.y + b.extent.height;
    int64_t x1 = ax1 < bx1 ? ax1 : bx1, y1 = ay1 < by1 ? ay1 : by1;
    VkRect2D r = {{(int32_t)x0, (int32_t)y0}, {0, 0}};
    if (x1 > x0 && y1 > y0) r.extent = (VkExtent2D){(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)};
    return r;
}

static int rect_has(VkRect2D outer, VkRect2D in) /* in lies inside outer */
{
    return in.offset.x >= outer.offset.x && in.offset.y >= outer.offset.y &&
           (int64_t)in.offset.x + in.extent.width <= (int64_t)outer.offset.x + outer.extent.width &&
           (int64_t)in.offset.y + in.extent.height <= (int64_t)outer.offset.y + outer.extent.height;
}

static VkRect2D rect_join(VkRect2D a, VkRect2D b)
{
    int64_t x0 = a.offset.x < b.offset.x ? a.offset.x : b.offset.x, y0 = a.offset.y < b.offset.y ? a.offset.y : b.offset.y;
    int64_t ax1 = (int64_t)a.offset.x + a.extent.width, bx1 = (int64_t)b.offset.x + b.extent.width;
    int64_t ay1 = (int64_t)a.offset.y + a.extent.height, by1 = (int64_t)b.offset.y + b.extent.height;
    return (VkRect2D){{(int32_t)x0, (int32_t)y0}, {(uint32_t)((ax1 > bx1 ? ax1 : bx1) - x0), (uint32_t)((ay1 > by1 ? ay1 : by1) - y0)}};
}

/* a draw (or a writing pass) left q in r of the level: entries it covers whole go, it is appended; a full list collapses into one
 * 'not known' entry first (a copy that reads it then is mixed). BC entries on a level with no native one are not kept. */
static void mark_add(vkb_c2a *g, VkImage img, uint32_t mip, VkRect2D r, int q)
{
    if (mip >= 16 || rect_empty(r)) return;
    c2a_mark *m = mark_find(g, img, q >= 0);
    if (!m) return;
    c2a_rect *e = m->e[mip];
    uint32_t n = 0, native = q >= 0;
    for (uint32_t i = 0; i < m->n[mip]; i++)
        if (!rect_has(r, e[i].r)) e[n++] = e[i], native |= e[i].q != -1;
    if (!native) n = 0; /* BC everywhere it was drawn: as unmarked */
    if (n == C2A_RECTS) {
        VkRect2D all = e[0].r;
        for (uint32_t i = 1; i < n; i++) all = rect_join(all, e[i].r);
        e[0] = (c2a_rect){all, -2};
        n = 1;
    }
    if (native) e[n++] = (c2a_rect){r, (int8_t)q};
    m->n[mip] = (uint8_t)n;
}

/* what a copy of rectangle r of the level reads: 0 / 1 native blocks of that quality, -1 BC blocks only, -2 both (or not known) */
static int mark_read(vkb_c2a *g, VkImage img, uint32_t mip, VkRect2D r)
{
    c2a_mark *m = mip < 16 ? mark_find(g, img, 0) : NULL;
    if (!m) return -1;
    const c2a_rect *e = m->e[mip];
    int newer = 0, newer_q = 0, any_native = 0; /* newer entries touching r part of the way, and what they left (one value or -3: several) */
    for (int i = (int)m->n[mip] - 1; i >= 0; i--) {
        if (rect_empty(rect_and(e[i].r, r))) continue;
        if (rect_has(e[i].r, r)) /* the newest entry covering r whole: what it left, unless newer ones left something else in part */
            return newer && newer_q != e[i].q ? -2 : e[i].q < -1 ? -2 : e[i].q;
        newer_q = newer && newer_q != e[i].q ? -3 : e[i].q;
        newer = 1;
        any_native |= e[i].q != -1;
    }
    return any_native ? -2 : -1; /* only parts drawn: BC everywhere unless a twin drew one of them */
}

int vkb_c2a_marked_rect(VkImage img, uint32_t mip, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    vkb_c2a *g = cur();
    if (!g) return -1;
    pthread_mutex_lock(&g->lk);
    int q = mark_read(g, img, mip, (VkRect2D){{x, y}, {w, h}});
    pthread_mutex_unlock(&g->lk);
    return q;
}

int vkb_c2a_any_marked(VkImage img)
{
    vkb_c2a *g = cur();
    if (!g) return 0;
    pthread_mutex_lock(&g->lk);
    c2a_mark *m = mark_find(g, img, 0);
    int any = 0;
    for (int l = 0; m && l < 16; l++)
        for (uint32_t i = 0; i < m->n[l]; i++) any |= m->e[l][i].q != -1;
    pthread_mutex_unlock(&g->lk);
    return any;
}

/* ---- lookups (under lk) */
static const c2a_enc *enc_find(vkb_c2a *g, VkPipeline p)
{
    uint32_t n = __atomic_load_n(&g->nenc, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++)
        if (g->enc[i].orig == p) return &g->enc[i];
    return NULL;
}

static int mod_idx(vkb_c2a *g, VkShaderModule m)
{
    for (uint32_t i = 0; i < C2A_MODS; i++)
        if (g->mods[i].m == m) return g->mods[i].idx;
    return -1;
}

static const c2a_view *view_find(vkb_c2a *g, VkImageView v)
{
    for (uint32_t i = 0; v && i < C2A_VIEWS; i++)
        if (g->views[i].view == v) return &g->views[i];
    return NULL;
}

static c2a_cb *cb_find(vkb_c2a *g, VkCommandBuffer cb, int add)
{
    c2a_cb *free_slot = NULL;
    if (!add && !__atomic_load_n(&g->ncbs, __ATOMIC_RELAXED)) return NULL;
    for (uint32_t i = 0; i < C2A_CBS; i++) {
        if (g->cbs[i].cb == cb) return &g->cbs[i];
        if (!g->cbs[i].cb && !free_slot) free_slot = &g->cbs[i];
    }
    if (!add || !free_slot) return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->cb = cb;
    __atomic_add_fetch(&g->ncbs, 1, __ATOMIC_RELAXED);
    return free_slot;
}

static void cb_drop(vkb_c2a *g, c2a_cb *s)
{
    if (!s) return;
    s->cb = NULL;
    __atomic_sub_fetch(&g->ncbs, 1, __ATOMIC_RELAXED);
}

/* ---- the pick: the twin for the pass's area, or the game's pipeline */
static VkPipeline want(vkb_c2a *g, c2a_cb *s, int *q)
{
    *q = -1;
    if (!s->bound) return s->drv;
    if (!s->in_pass || !s->tgt_ok || vkb_c2a_is_off()) return s->bound->orig;
    int qq = vkb_emu_bcn_area_quality(s->area.extent.width, s->area.extent.height);
    if (qq < 0 || qq > 1 || !s->bound->twin[qq]) return s->bound->orig;
    *q = qq;
    return s->bound->twin[qq];
}

/* binds what the pick says (under lk; the bind itself after it); the target is marked by the draws (drawn) */
static VkPipeline settle(vkb_c2a *g, c2a_cb *s)
{
    (void)g;
    int q;
    VkPipeline p = want(g, s, &q);
    s->q = q;
    if (p == s->drv) return VK_NULL_HANDLE;
    s->drv = p;
    return p;
}

/* ---- the rectangle a draw writes: the pass's area within viewport and scissor slot 0 (the pipeline's static ones, else the
 * command buffer's dynamic ones; neither known: the whole area) */
static uint32_t hk(const void *p, uint32_t n) { uint64_t v = (uint64_t)(uintptr_t)p; v ^= v >> 29; v *= 0x9e3779b97f4a7c15ull; return (uint32_t)(v >> 40) % n; }

static const c2a_pst *pst_find(vkb_c2a *g, VkPipeline p)
{
    for (const c2a_pst *e = p ? g->pst[hk((const void *)p, C2A_PST)] : NULL; e; e = e->next)
        if (e->p == p) return e;
    return NULL;
}

static VkRect2D vp_rect(const VkViewport *v)
{
    float x0 = v->width < 0 ? v->x + v->width : v->x, y0 = v->height < 0 ? v->y + v->height : v->y;
    float x1 = x0 + (v->width < 0 ? -v->width : v->width), y1 = y0 + (v->height < 0 ? -v->height : v->height);
    int32_t ix0 = (int32_t)x0 - (x0 < 0 && (float)(int32_t)x0 != x0), iy0 = (int32_t)y0 - (y0 < 0 && (float)(int32_t)y0 != y0);
    int32_t ix1 = (int32_t)x1 + ((float)(int32_t)x1 != x1 && x1 > 0), iy1 = (int32_t)y1 + ((float)(int32_t)y1 != y1 && y1 > 0);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    return (VkRect2D){{ix0, iy0}, {ix1 > ix0 ? (uint32_t)(ix1 - ix0) : 0, iy1 > iy0 ? (uint32_t)(iy1 - iy0) : 0}};
}

static VkRect2D draw_rect(vkb_c2a *g, c2a_cb *s)
{
    VkRect2D r = s->area;
    const c2a_pst *st = pst_find(g, s->app);
    const c2a_dyn *dy = &g->dyn[hk(s->cb, C2A_DYN)];
    int dyn_ok = dy->cb == s->cb;
    if (st && st->has_vp) r = rect_and(r, st->vp);
    else if (dyn_ok && dy->has_vp) r = rect_and(r, dy->vp);
    if (st && st->has_sc) r = rect_and(r, st->sc);
    else if (dyn_ok && dy->has_sc) r = rect_and(r, dy->sc);
    return r;
}

/* a draw recorded (rects NULL) or attachments cleared (n rects) in cb: what it leaves in the target, kept per rectangle. Another
 * pipeline's draw runs as the game made it; its rectangle holds BC blocks (today's path for a copy of it). */
static void drawn(vkb_c2a *g, VkCommandBuffer cb, uint32_t n, const VkClearRect *rects)
{
    pthread_mutex_lock(&g->lk);
    c2a_cb *s = cb_find(g, cb, 0);
    if (s && s->in_pass && s->tgt_ok) {
        s->draws++;
        int twin = !rects && s->bound && s->q >= 0 && s->drv == s->bound->twin[s->q];
        if (twin) {
            if (!s->fused_in_pass) vkb_c2a_count(s->q ? C2A_BIND_Q1 : C2A_BIND_Q0);
            s->fused_in_pass = 1;
            mark_add(g, s->tgt, s->mip, draw_rect(g, s), s->q);
        } else {
            int note = s->fused_in_pass;
            for (uint32_t i = 0; rects && i < n; i++) mark_add(g, s->tgt, s->mip, rect_and(s->area, rects[i].rect), -1);
            VkRect2D r = rects ? s->area : draw_rect(g, s);
            if (!rects) mark_add(g, s->tgt, s->mip, r, -1);
            if (note) {
                vkb_c2a_count(C2A_OTHER_DRAWS);
                if (!__atomic_exchange_n(&g_told_other, 1, __ATOMIC_RELAXED))
                    VKB_INFO("C2a: another pipeline drew in an encoder target's pass after its fused twin (%s; %s at %d,%d %ux%u of the "
                             "%ux%u area): drawn as the game made it, that rectangle on today's path (logged once)",
                             rects ? "attachments cleared" : s->bound ? "an NMS BC7 encoder pipeline without twins" : "not the BC7 encoder",
                             rects ? "first rect" : "rectangle", r.offset.x, r.offset.y, r.extent.width, r.extent.height,
                             s->area.extent.width, s->area.extent.height);
            }
        }
    }
    pthread_mutex_unlock(&g->lk);
}

/* ---- hooks */
static VkResult VKAPI_CALL c2_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out)
{
    vkb_c2a *g = cur();
    VkResult r = g->next.vkCreateShaderModule(d, ci, a, out);
    if (r != VK_SUCCESS) return r;
    vkb_pk_module_created(g->pk, *out, ci); /* its code, for a kept encoder pipeline's twins */
    int idx = vkb_nmsenc_fused_index(g->t->id, ci->pCode, ci->codeSize); /* made by the rewrite just done beneath */
    if (idx >= 0) {
        pthread_mutex_lock(&g->lk);
        for (uint32_t i = 0; i < C2A_MODS; i++)
            if (!g->mods[i].m) {
                g->mods[i].m = *out, g->mods[i].idx = idx;
                break;
            }
        pthread_mutex_unlock(&g->lk);
    }
    return r;
}

static void VKAPI_CALL c2_DestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a)
{
    vkb_c2a *g = cur();
    if (m) {
        pthread_mutex_lock(&g->lk);
        for (uint32_t i = 0; i < C2A_MODS; i++)
            if (g->mods[i].m == m) g->mods[i].m = VK_NULL_HANDLE;
        pthread_mutex_unlock(&g->lk);
        vkb_pk_module_destroyed(g->pk, m);
    }
    g->next.vkDestroyShaderModule(d, m, a);
}

/* a kept create info names it: destroyed with the last of them (server_pipekeep.c) */
static void VKAPI_CALL c2_DestroyPipelineLayout(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks *a)
{
    vkb_c2a *g = cur();
    if (l && vkb_pk_layout_destroy(g->pk, l)) return;
    g->next.vkDestroyPipelineLayout(d, l, a);
}

static void VKAPI_CALL c2_DestroyRenderPass(VkDevice d, VkRenderPass rp, const VkAllocationCallbacks *a)
{
    vkb_c2a *g = cur();
    if (rp && vkb_pk_render_pass_destroy(g->pk, rp)) return;
    g->next.vkDestroyRenderPass(d, rp, a);
}

/* the encoder index of a pipeline's fragment stage (its module or inline code), -1 for none */
static int fs_encoder(vkb_c2a *g, const VkGraphicsPipelineCreateInfo *ci, uint32_t *stage)
{
    for (uint32_t s = 0; s < ci->stageCount; s++) {
        const VkPipelineShaderStageCreateInfo *st = &ci->pStages[s];
        if (st->stage != VK_SHADER_STAGE_FRAGMENT_BIT) continue;
        *stage = s;
        if (st->module) {
            pthread_mutex_lock(&g->lk);
            int idx = mod_idx(g, st->module);
            pthread_mutex_unlock(&g->lk);
            return idx;
        }
        for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                const VkShaderModuleCreateInfo *mi = (const void *)b;
                return vkb_nmsenc_fused_index(g->t->id, mi->pCode, mi->codeSize);
            }
        return -1;
    }
    return -1;
}

static int is_library(const VkGraphicsPipelineCreateInfo *ci)
{
    if (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) return 1;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR || b->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) return 1;
    return 0;
}

/* ---- twins, made in the background (B1 on the X820, 12-06: made in the game's vkCreateGraphicsPipelines, the first pair took
 * 3468 ms = a 4004 ms frame, the load's worst hitch). The game's create info is kept (server_pipekeep.c: encoded with its shaders'
 * code; its layout / render pass destroys held back while kept) before the call (the layers beneath change it in place), the
 * game's pipeline is made at once, and a thread of the device makes the two twins from the kept create info through the layers
 * beneath (no pipeline cache of the app's: the persistent one beneath takes them, so a later load finds them). Until both exist,
 * that encoder's draws take today's path. */
typedef struct c2a_job {
    struct c2a_job *next;
    VkPipeline orig;
    uint64_t serial;
    vkb_pk_ci *k;
    uint32_t fs;
    int idx;
} c2a_job;

/* the fused module frozen per quality (one pair per device: one BC7 encoder); 0, or -1 (logged once) */
static int fused_mods(vkb_c2a *g, int idx, VkShaderModule fm[2])
{
    pthread_mutex_lock(&g->lk);
    if (g->fused_idx != idx) {
        size_t bytes = 0;
        const uint32_t *code = g->fused_idx < 0 ? vkb_nmsenc_fused_code(idx, &bytes) : NULL;
        VkShaderModule m[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        char err[160] = "";
        for (uint32_t q = 0; code && q < 2; q++) {
            uint32_t *fz = NULL;
            size_t fb = 0;
            if (vkb_nmsenc_freeze(code, bytes, q, &fz, &fb, err, sizeof(err)) == 0) {
                VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, fb, fz};
                if (g->next.vkCreateShaderModule(g->t->device, &mi, NULL, &m[q]) != VK_SUCCESS) m[q] = VK_NULL_HANDLE;
                free(fz);
            }
        }
        if (!m[0] || !m[1]) {
            for (int q = 0; q < 2; q++)
                if (m[q]) g->next.vkDestroyShaderModule(g->t->device, m[q], NULL);
            pthread_mutex_unlock(&g->lk);
            VKB_ONCE(VKB_LOG_WARN, "C2a: the fused module could not be frozen per quality / made into shader modules (or a second encoder family): no twins (%s; logged once)", err);
            return -1;
        }
        g->fused_mod[0] = m[0], g->fused_mod[1] = m[1], g->fused_idx = idx;
    }
    fm[0] = g->fused_mod[0], fm[1] = g->fused_mod[1];
    pthread_mutex_unlock(&g->lk);
    return 0;
}

typedef struct { uint32_t fs; VkShaderModule m; } fs_swap;

static VkResult swap_fs(VkGraphicsPipelineCreateInfo *ci, vkb_arena *arena, void *ctx)
{
    (void)arena;
    const fs_swap *x = ctx;
    VkPipelineShaderStageCreateInfo *st = (VkPipelineShaderStageCreateInfo *)&ci->pStages[x->fs];
    st->module = x->m; /* the kept stage's fresh module is destroyed by vkb_pk_make, ours is not */
    st->pSpecializationInfo = NULL;
    ci->flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
    ci->basePipelineHandle = VK_NULL_HANDLE;
    ci->basePipelineIndex = -1;
    return VK_SUCCESS;
}

static void twin_job(vkb_c2a *g, c2a_job *j)
{
    VkShaderModule fm[2];
    VkPipeline tw[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    double ms = 0;
    if (fused_mods(g, j->idx, fm) == 0) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (uint32_t q = 0; q < 2; q++) {
            fs_swap x = {j->fs, fm[q]};
            if (vkb_pk_make(g->pk, j->k, swap_fs, &x, &tw[q]) != VK_SUCCESS) tw[q] = VK_NULL_HANDLE;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    }
    int kept = 0;
    if (tw[0] && tw[1]) {
        pthread_mutex_lock(&g->lk);
        uint32_t n = __atomic_load_n(&g->nenc, __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < n; i++)
            if (g->enc[i].orig == j->orig && g->enc[i].serial == j->serial) { /* still the game's: not destroyed meanwhile */
                g->enc[i].twin[0] = tw[0], g->enc[i].twin[1] = tw[1];
                g_twin_ms += ms;
                kept = 1;
                break;
            }
        pthread_mutex_unlock(&g->lk);
    } else if (!__atomic_load_n(&g->jstop, __ATOMIC_RELAXED)) { /* not the device's teardown refusing it */
        vkb_c2a_count(C2A_TWIN_SKIP);
        VKB_ONCE(VKB_LOG_WARN, "C2a: a twin pipeline was not made: none for that encoder pipeline, its draws take today's path (logged once)");
    }
    if (!kept)
        for (int q = 0; q < 2; q++)
            if (tw[q]) g->next.vkDestroyPipeline(g->t->device, tw[q], NULL);
    if (kept) {
        if (vkb_c2a_count_get(C2A_TWINS) < 4)
            VKB_INFO("C2a: NMS encoder pipeline twins made (BC_QUALITY 0 and 1) in %.0f ms, in the background (logged for the first few)", ms);
        vkb_c2a_count(C2A_TWINS);
    }
}

static void *twin_worker(void *arg)
{
    vkb_c2a *g = arg;
    vkb_srv_set_current_table(g->t); /* the layers beneath find the device by its table */
    pthread_mutex_lock(&g->jlk);
    for (;;) {
        while (!g->jh && !g->jstop) pthread_cond_wait(&g->jcv, &g->jlk);
        if (!g->jh) break; /* stopping, nothing queued */
        c2a_job *j = g->jh;
        g->jh = j->next;
        if (!g->jh) g->jt = NULL;
        int stop = g->jstop;
        pthread_mutex_unlock(&g->jlk);
        if (!stop) twin_job(g, j);
        vkb_pk_release(g->pk, j->k);
        free(j);
        pthread_mutex_lock(&g->jlk);
    }
    pthread_mutex_unlock(&g->jlk);
    return NULL;
}

/* the game's encoder pipeline made: an entry without twins (draws as the game's until they come) and a job for them */
static void queue_twins(vkb_c2a *g, VkPipeline orig, vkb_pk_ci *k, uint32_t fs, int idx)
{
    c2a_job *j = orig && k ? calloc(1, sizeof(*j)) : NULL;
    if (j) {
        pthread_mutex_lock(&g->lk);
        uint32_t n = __atomic_load_n(&g->nenc, __ATOMIC_RELAXED), slot = n;
        for (uint32_t i = 0; i < n; i++)
            if (!g->enc[i].orig) {
                slot = i;
                break;
            }
        if (slot < C2A_ENC_MAX) {
            g->enc[slot] = (c2a_enc){orig, {VK_NULL_HANDLE, VK_NULL_HANDLE}, ++g->serial};
            vkb_c2a_count(C2A_ENC_SEEN);
            if (slot == n) __atomic_store_n(&g->nenc, n + 1, __ATOMIC_RELEASE);
            *j = (c2a_job){NULL, orig, g->serial, k, fs, idx};
        }
        pthread_mutex_unlock(&g->lk);
        if (!j->k) {
            free(j), j = NULL;
            vkb_c2a_count(C2A_TWIN_SKIP);
            VKB_ONCE(VKB_LOG_WARN, "C2a: %d NMS encoder pipelines with twins alive: no twins for more (their draws take today's path; logged once)", C2A_ENC_MAX);
        }
    }
    if (!j) {
        if (k) vkb_pk_release(g->pk, k);
        return;
    }
    pthread_mutex_lock(&g->jlk);
    if (!g->jstarted && !g->jstop) g->jstarted = pthread_create(&g->jth, NULL, twin_worker, g) == 0;
    int queued = g->jstarted && !g->jstop;
    if (queued) {
        if (g->jt) g->jt->next = j;
        else g->jh = j;
        g->jt = j;
        pthread_cond_signal(&g->jcv);
    }
    pthread_mutex_unlock(&g->jlk);
    if (!queued) {
        vkb_pk_release(g->pk, k);
        free(j);
    }
}

/* a pipeline's static viewport / scissor slot 0 (read before the call: the layers beneath change a create info in place) */
static c2a_pst pst_of(const VkGraphicsPipelineCreateInfo *ci)
{
    c2a_pst e = {0};
    if (is_library(ci) || !ci->pViewportState) return e;
    int dvp = 0, dsc = 0;
    for (uint32_t i = 0; ci->pDynamicState && i < ci->pDynamicState->dynamicStateCount; i++) {
        VkDynamicState x = ci->pDynamicState->pDynamicStates[i];
        dvp |= x == VK_DYNAMIC_STATE_VIEWPORT || x == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT;
        dsc |= x == VK_DYNAMIC_STATE_SCISSOR || x == VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT;
    }
    const VkPipelineViewportStateCreateInfo *v = ci->pViewportState;
    if (!dvp && v->viewportCount && v->pViewports) e.has_vp = 1, e.vp = vp_rect(&v->pViewports[0]);
    if (!dsc && v->scissorCount && v->pScissors) e.has_sc = 1, e.sc = v->pScissors[0];
    return e;
}

static void pst_put(vkb_c2a *g, VkPipeline p, const c2a_pst *e)
{
    if (!p || !(e->has_vp || e->has_sc)) return;
    c2a_pst *x = malloc(sizeof(*x));
    if (!x) return;
    *x = *e;
    x->p = p;
    uint32_t b = hk((const void *)p, C2A_PST);
    pthread_mutex_lock(&g->lk);
    x->next = g->pst[b];
    g->pst[b] = x;
    pthread_mutex_unlock(&g->lk);
}

static VkResult VKAPI_CALL c2_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                      const VkAllocationCallbacks *a, VkPipeline *out)
{
    vkb_c2a *g = cur();
    c2a_pst pst_one, *pst = n <= 1 ? &pst_one : calloc(n, sizeof(*pst));
    for (uint32_t i = 0; pst && i < n; i++) pst[i] = pst_of(&ci[i]);
    int idx[16];
    uint32_t fs[16];
    vkb_pk_ci *k[16];
    int any = 0;
    for (uint32_t i = 0; i < n && i < 16; i++) {
        k[i] = NULL;
        idx[i] = vkb_c2a_is_off() ? -1 : fs_encoder(g, &ci[i], &fs[i]); /* before the call: the layers beneath change it in place */
        if (idx[i] < 0) continue;
        const VkPipelineShaderStageCreateInfo *st = &ci[i].pStages[fs[i]];
        if (st->pSpecializationInfo && st->pSpecializationInfo->mapEntryCount) { /* NMS gives none; ours is spec id 0 */
            vkb_c2a_count(C2A_TWIN_SKIP);
            VKB_ONCE(VKB_LOG_INFO, "C2a: an NMS encoder pipeline with its own specialization constants: no twin (logged once)");
            idx[i] = -1;
        } else if (is_library(&ci[i])) {
            vkb_c2a_count(C2A_TWIN_SKIP);
            VKB_ONCE(VKB_LOG_INFO, "C2a: an NMS encoder pipeline built from libraries: no twin (logged once)");
            idx[i] = -1;
        } else if (!(k[i] = vkb_pk_keep(g->pk, d, &ci[i]))) {
            vkb_c2a_count(C2A_TWIN_SKIP);
            VKB_ONCE(VKB_LOG_INFO, "C2a: an NMS encoder pipeline's create info could not be kept: no twin (logged once)");
            idx[i] = -1;
        }
        any |= idx[i] >= 0;
    }
    VkResult r = g->next.vkCreateGraphicsPipelines(d, cache, n, ci, a, out);
    for (uint32_t i = 0; pst && r >= 0 && i < n; i++) pst_put(g, out[i], &pst[i]);
    if (pst != &pst_one) free(pst);
    if (!any) return r;
    for (uint32_t i = 0; i < n && i < 16; i++)
        if (idx[i] >= 0) queue_twins(g, r >= 0 ? out[i] : VK_NULL_HANDLE, k[i], fs[i], idx[i]);
    return r;
}

static void VKAPI_CALL c2_DestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a)
{
    vkb_c2a *g = cur();
    VkPipeline tw[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    if (p) {
        pthread_mutex_lock(&g->lk);
        for (c2a_pst **pp = &g->pst[hk((const void *)p, C2A_PST)]; *pp; pp = &(*pp)->next)
            if ((*pp)->p == p) {
                c2a_pst *x = *pp;
                *pp = x->next;
                free(x);
                break;
            }
        for (uint32_t i = 0; i < C2A_CBS; i++)
            if (g->cbs[i].cb && g->cbs[i].app == p) g->cbs[i].app = VK_NULL_HANDLE;
        pthread_mutex_unlock(&g->lk);
    }
    if (p && __atomic_load_n(&g->nenc, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&g->lk);
        c2a_enc *e = (c2a_enc *)enc_find(g, p);
        if (e) {
            tw[0] = e->twin[0], tw[1] = e->twin[1];
            for (uint32_t i = 0; i < C2A_CBS; i++) /* no command buffer keeps a pointer to it */
                if (g->cbs[i].cb && g->cbs[i].bound == e) g->cbs[i].bound = NULL;
            *e = (c2a_enc){0};
        }
        pthread_mutex_unlock(&g->lk);
    }
    for (int q = 0; q < 2; q++)
        if (tw[q]) g->next.vkDestroyPipeline(d, tw[q], NULL);
    g->next.vkDestroyPipeline(d, p, a);
}

static VkResult VKAPI_CALL c2_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    vkb_c2a *g = cur();
    VkResult r = g->next.vkCreateImageView(d, ci, a, out);
    /* encoder targets for the BC7 twin: 16-byte uint texels, one level, layer 0 only */
    if (r == VK_SUCCESS && ci->format == VK_FORMAT_R32G32B32A32_UINT && ci->viewType == VK_IMAGE_VIEW_TYPE_2D &&
        ci->subresourceRange.levelCount == 1 && ci->subresourceRange.baseArrayLayer == 0 && ci->subresourceRange.layerCount == 1) {
        pthread_mutex_lock(&g->lk);
        for (uint32_t i = 0; i < C2A_VIEWS; i++)
            if (!g->views[i].view) {
                g->views[i] = (c2a_view){*out, ci->image, ci->subresourceRange.baseMipLevel};
                break;
            }
        pthread_mutex_unlock(&g->lk);
    }
    return r;
}

static void VKAPI_CALL c2_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{
    vkb_c2a *g = cur();
    if (v) {
        pthread_mutex_lock(&g->lk);
        for (uint32_t i = 0; i < C2A_VIEWS; i++)
            if (g->views[i].view == v) g->views[i].view = VK_NULL_HANDLE;
        for (uint32_t i = 0; i < C2A_FBS; i++)
            if (g->fbs[i].v == v) g->fbs[i].fb = VK_NULL_HANDLE, g->fbs[i].v = VK_NULL_HANDLE;
        pthread_mutex_unlock(&g->lk);
    }
    g->next.vkDestroyImageView(d, v, a);
}

static void VKAPI_CALL c2_DestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks *a)
{
    vkb_c2a *g = cur();
    if (img) {
        pthread_mutex_lock(&g->lk);
        c2a_mark *m = mark_find(g, img, 0);
        if (m) m->image = VK_NULL_HANDLE;
        pthread_mutex_unlock(&g->lk);
    }
    g->next.vkDestroyImage(d, img, a);
}

static VkResult VKAPI_CALL c2_CreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *a, VkFramebuffer *out)
{
    vkb_c2a *g = cur();
    VkResult r = g->next.vkCreateFramebuffer(d, ci, a, out);
    if (r == VK_SUCCESS && ci->attachmentCount == 1 && !(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT)) {
        pthread_mutex_lock(&g->lk);
        if (view_find(g, ci->pAttachments[0]))
            for (uint32_t i = 0; i < C2A_FBS; i++)
                if (!g->fbs[i].fb) {
                    g->fbs[i].fb = *out, g->fbs[i].v = ci->pAttachments[0];
                    break;
                }
        pthread_mutex_unlock(&g->lk);
    }
    return r;
}

static void VKAPI_CALL c2_DestroyFramebuffer(VkDevice d, VkFramebuffer fb, const VkAllocationCallbacks *a)
{
    vkb_c2a *g = cur();
    if (fb) {
        pthread_mutex_lock(&g->lk);
        for (uint32_t i = 0; i < C2A_FBS; i++)
            if (g->fbs[i].fb == fb) g->fbs[i].fb = VK_NULL_HANDLE, g->fbs[i].v = VK_NULL_HANDLE;
        pthread_mutex_unlock(&g->lk);
    }
    g->next.vkDestroyFramebuffer(d, fb, a);
}

static VkResult VKAPI_CALL c2_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    vkb_c2a *g = cur();
    pthread_mutex_lock(&g->lk);
    cb_drop(g, cb_find(g, cb, 0));
    c2a_dyn *dy = &g->dyn[hk(cb, C2A_DYN)];
    if (dy->cb == cb) dy->cb = NULL;
    pthread_mutex_unlock(&g->lk);
    return g->next.vkBeginCommandBuffer(cb, bi);
}

static void VKAPI_CALL c2_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    vkb_c2a *g = cur();
    if (bp != VK_PIPELINE_BIND_POINT_GRAPHICS || (!__atomic_load_n(&g->nenc, __ATOMIC_RELAXED) && !__atomic_load_n(&g->ncbs, __ATOMIC_RELAXED))) {
        g->next.vkCmdBindPipeline(cb, bp, p);
        return;
    }
    pthread_mutex_lock(&g->lk);
    const c2a_enc *e = enc_find(g, p);
    c2a_cb *s = cb_find(g, cb, e != NULL);
    VkPipeline bind = p;
    if (s) {
        /* another pipeline in the encoder's pass after the twin: bound as the game made it; its draws (drawn) keep their
         * rectangle on today's path. (c74cafaf turned C2a off here for the process: B1 on the X820, 12-06, 36 s into the load.) */
        if (!e && s->in_pass && s->tgt_ok && s->fused_in_pass) vkb_c2a_count(C2A_OTHER_BINDS);
        s->app = p;
        s->bound = e;
        s->drv = VK_NULL_HANDLE; /* the driver gets this bind either way */
        if (e) {
            bind = settle(g, s); /* drv was cleared: always the pipeline to bind */
        } else {
            s->drv = p;
            if (!s->in_pass && !s->tgt_ok) cb_drop(g, s);
        }
    }
    pthread_mutex_unlock(&g->lk);
    g->next.vkCmdBindPipeline(cb, bp, bind);
}

/* a render pass instance begins on `v` (NULL: not a target) with this area: the twin goes in if the encoder is bound */
static void pass_begin(vkb_c2a *g, VkCommandBuffer cb, VkImageView v, VkRect2D area, int secondary, int load_writes)
{
    if (!__atomic_load_n(&g->nenc, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&g->lk);
    const c2a_view *tv = secondary ? NULL : view_find(g, v);
    c2a_cb *s = cb_find(g, cb, tv != NULL);
    VkPipeline bind = VK_NULL_HANDLE;
    if (s) {
        s->in_pass = 1, s->fused_in_pass = 0, s->area = area, s->draws = 0, s->load_writes = load_writes;
        s->tgt_ok = tv != NULL;
        s->tgt = tv ? tv->image : VK_NULL_HANDLE, s->mip = tv ? tv->mip : 0;
        if (s->bound) bind = settle(g, s);
    }
    pthread_mutex_unlock(&g->lk);
    if (bind) g->next.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bind);
}

static void pass_end(vkb_c2a *g, VkCommandBuffer cb)
{
    if (!__atomic_load_n(&g->ncbs, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&g->lk);
    c2a_cb *s = cb_find(g, cb, 0);
    if (s) {
        if (s->tgt_ok && !s->draws && s->load_writes) mark_add(g, s->tgt, s->mip, s->area, -1); /* no draw, the area cleared / undefined */
        s->in_pass = 0, s->tgt_ok = 0, s->fused_in_pass = 0;
        if (!s->bound) cb_drop(g, s);
    }
    pthread_mutex_unlock(&g->lk);
}

static VkImageView fb_view(vkb_c2a *g, VkFramebuffer fb)
{
    VkImageView v = VK_NULL_HANDLE;
    pthread_mutex_lock(&g->lk);
    for (uint32_t i = 0; fb && i < C2A_FBS; i++)
        if (g->fbs[i].fb == fb) {
            v = g->fbs[i].v;
            break;
        }
    pthread_mutex_unlock(&g->lk);
    return v;
}

static void VKAPI_CALL c2_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c)
{
    vkb_c2a *g = cur();
    g->next.vkCmdBeginRenderPass(cb, bi, c);
    if (__atomic_load_n(&g->nenc, __ATOMIC_RELAXED)) pass_begin(g, cb, fb_view(g, bi->framebuffer), bi->renderArea, c == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS, 1);
}

static void VKAPI_CALL c2_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, const VkSubpassBeginInfo *si)
{
    vkb_c2a *g = cur();
    g->next.vkCmdBeginRenderPass2(cb, bi, si);
    if (__atomic_load_n(&g->nenc, __ATOMIC_RELAXED))
        pass_begin(g, cb, fb_view(g, bi->framebuffer), bi->renderArea, si && si->contents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS, 1);
}

static void VKAPI_CALL c2_CmdEndRenderPass(VkCommandBuffer cb)
{
    vkb_c2a *g = cur();
    g->next.vkCmdEndRenderPass(cb);
    pass_end(g, cb);
}

static void VKAPI_CALL c2_CmdEndRenderPass2(VkCommandBuffer cb, const VkSubpassEndInfo *ei)
{
    vkb_c2a *g = cur();
    g->next.vkCmdEndRenderPass2(cb, ei);
    pass_end(g, cb);
}

static void VKAPI_CALL c2_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    vkb_c2a *g = cur();
    g->next.vkCmdBeginRendering(cb, ri);
    if (__atomic_load_n(&g->nenc, __ATOMIC_RELAXED)) {
        int one = ri->colorAttachmentCount == 1 && !(ri->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT)) && ri->layerCount == 1;
        pass_begin(g, cb, one ? ri->pColorAttachments[0].imageView : VK_NULL_HANDLE, ri->renderArea,
                   (ri->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) != 0, !one || ri->pColorAttachments[0].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD);
    }
}

static void VKAPI_CALL c2_CmdEndRendering(VkCommandBuffer cb)
{
    vkb_c2a *g = cur();
    g->next.vkCmdEndRendering(cb);
    pass_end(g, cb);
}

/* dynamic viewport / scissor slot 0 per command buffer (direct-mapped; a slot taken by another command buffer = not known) */
static void dyn_set(vkb_c2a *g, VkCommandBuffer cb, const VkViewport *v, const VkRect2D *sc)
{
    pthread_mutex_lock(&g->lk);
    c2a_dyn *dy = &g->dyn[hk(cb, C2A_DYN)];
    if (dy->cb != cb) *dy = (c2a_dyn){cb, 0, 0, {{0, 0}, {0, 0}}, {{0, 0}, {0, 0}}};
    if (v) dy->has_vp = 1, dy->vp = vp_rect(v);
    if (sc) dy->has_sc = 1, dy->sc = *sc;
    pthread_mutex_unlock(&g->lk);
}

static void VKAPI_CALL c2_CmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport *v)
{
    vkb_c2a *g = cur();
    if (!first && n && __atomic_load_n(&g->nenc, __ATOMIC_RELAXED)) dyn_set(g, cb, v, NULL);
    g->next.vkCmdSetViewport(cb, first, n, v);
}

static void VKAPI_CALL c2_CmdSetViewportWithCount(VkCommandBuffer cb, uint32_t n, const VkViewport *v)
{
    vkb_c2a *g = cur();
    if (n && __atomic_load_n(&g->nenc, __ATOMIC_RELAXED)) dyn_set(g, cb, v, NULL);
    g->next.vkCmdSetViewportWithCount(cb, n, v);
}

static void VKAPI_CALL c2_CmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *r)
{
    vkb_c2a *g = cur();
    if (!first && n && __atomic_load_n(&g->nenc, __ATOMIC_RELAXED)) dyn_set(g, cb, NULL, r);
    g->next.vkCmdSetScissor(cb, first, n, r);
}

static void VKAPI_CALL c2_CmdSetScissorWithCount(VkCommandBuffer cb, uint32_t n, const VkRect2D *r)
{
    vkb_c2a *g = cur();
    if (n && __atomic_load_n(&g->nenc, __ATOMIC_RELAXED)) dyn_set(g, cb, NULL, r);
    g->next.vkCmdSetScissorWithCount(cb, n, r);
}

/* ---- draws: what each leaves in an encoder target (drawn) */
#define C2_DRAWN(cb) do { if (__atomic_load_n(&g->ncbs, __ATOMIC_RELAXED)) drawn(g, cb, 0, NULL); } while (0)
static void VKAPI_CALL c2_CmdDraw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDraw(cb, a, b, c, d); }
static void VKAPI_CALL c2_CmdDrawIndexed(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDrawIndexed(cb, a, b, c, d, e); }
static void VKAPI_CALL c2_CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDrawIndirect(cb, b, o, n, st); }
static void VKAPI_CALL c2_CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDrawIndexedIndirect(cb, b, o, n, st); }
static void VKAPI_CALL c2_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t m, uint32_t st)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDrawIndirectCount(cb, b, o, cbuf, co, m, st); }
static void VKAPI_CALL c2_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t m, uint32_t st)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDrawIndexedIndirectCount(cb, b, o, cbuf, co, m, st); }
static void VKAPI_CALL c2_CmdDrawMultiEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawInfoEXT *i, uint32_t ic, uint32_t fi, uint32_t st)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDrawMultiEXT(cb, n, i, ic, fi, st); }
static void VKAPI_CALL c2_CmdDrawMultiIndexedEXT(VkCommandBuffer cb, uint32_t n, const VkMultiDrawIndexedInfoEXT *i, uint32_t ic, uint32_t fi, uint32_t st, const int32_t *vo)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDrawMultiIndexedEXT(cb, n, i, ic, fi, st, vo); }
static void VKAPI_CALL c2_CmdDrawIndirectByteCountEXT(VkCommandBuffer cb, uint32_t ic, uint32_t fi, VkBuffer b, VkDeviceSize o, uint32_t co, uint32_t vs)
{ vkb_c2a *g = cur(); C2_DRAWN(cb); g->next.vkCmdDrawIndirectByteCountEXT(cb, ic, fi, b, o, co, vs); }
static void VKAPI_CALL c2_CmdClearAttachments(VkCommandBuffer cb, uint32_t na, const VkClearAttachment *at, uint32_t nr, const VkClearRect *r)
{
    vkb_c2a *g = cur();
    if (__atomic_load_n(&g->ncbs, __ATOMIC_RELAXED))
        for (uint32_t i = 0; i < na; i++)
            if (at[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
                drawn(g, cb, nr, r);
                break;
            }
    g->next.vkCmdClearAttachments(cb, na, at, nr, r);
}
#undef C2_DRAWN

uint64_t vkb_c2a_count_get(int what) { return __atomic_load_n(&g_cnt[what], __ATOMIC_RELAXED); }

void vkb_c2a_line(int end)
{
    uint64_t v[C2A_COUNT];
    int changed = 0;
    for (int i = 0; i < C2A_COUNT; i++) {
        v[i] = __atomic_load_n(&g_cnt[i], __ATOMIC_RELAXED);
        changed |= v[i] != g_told[i];
    }
    if (!changed && !(end && v[C2A_ENC_SEEN])) return;
    memcpy(g_told, v, sizeof(v));
    VKB_INFO("C2a%s: %llu encoder pipeline twin pairs (%.0f ms), %llu skipped; fused passes q0 %llu / q1 %llu; %llu copies straight into the "
             "ASTC backing (%llu regions), %llu with a quality other than the copy time's; %llu copies skipped (marked source, backing not "
             "ASTC 4x4); other pipelines in fused passes: %llu bound, %llu draws (their rectangles on today's path), %llu copies of texels "
             "both wrote; %llu encoder pipelines seen (twins queued at their creation); fused %s%s%s",
             end ? " so far" : " (running totals)", (unsigned long long)v[C2A_TWINS], g_twin_ms, (unsigned long long)v[C2A_TWIN_SKIP],
             (unsigned long long)v[C2A_BIND_Q0], (unsigned long long)v[C2A_BIND_Q1], (unsigned long long)v[C2A_COPY_DIRECT],
             (unsigned long long)v[C2A_COPY_REGIONS], (unsigned long long)v[C2A_QUALITY_OTHER], (unsigned long long)v[C2A_COPY_SKIPPED],
             (unsigned long long)v[C2A_OTHER_BINDS], (unsigned long long)v[C2A_OTHER_DRAWS], (unsigned long long)v[C2A_MIXED],
             (unsigned long long)v[C2A_ENC_SEEN],
             vkb_c2a_is_off() ? "OFF (" : "on", vkb_c2a_is_off() && g_off_why ? g_off_why : "", vkb_c2a_is_off() ? ")" : "");
}

void vkb_c2a_device_init(vkb_srv_table *t)
{
    if (!vkb_nmsenc_fuse_wanted()) return;
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateShaderModule || !dt->vkDestroyShaderModule || !dt->vkCreateGraphicsPipelines || !dt->vkDestroyPipeline ||
        !dt->vkCreateImageView || !dt->vkDestroyImageView || !dt->vkDestroyImage || !dt->vkCreateFramebuffer || !dt->vkDestroyFramebuffer ||
        !dt->vkBeginCommandBuffer || !dt->vkCmdBindPipeline || !dt->vkCmdBeginRenderPass || !dt->vkCmdEndRenderPass ||
        !dt->vkDestroyPipelineLayout || !dt->vkDestroyRenderPass)
        return;
    vkb_c2a *g = calloc(1, sizeof(*g));
    if (!g) return;
    pthread_mutex_init(&g->lk, NULL);
    pthread_mutex_init(&g->jlk, NULL);
    pthread_cond_init(&g->jcv, NULL);
    g->t = t;
    g->next = *dt;
    g->fused_idx = -1;
    if (!(g->pk = vkb_pk_create(&g->next))) {
        free(g);
        return;
    }
    t->c2a = g;
    dt->vkCreateShaderModule = c2_CreateShaderModule;
    dt->vkDestroyShaderModule = c2_DestroyShaderModule;
    dt->vkDestroyPipelineLayout = c2_DestroyPipelineLayout;
    dt->vkDestroyRenderPass = c2_DestroyRenderPass;
    dt->vkCreateGraphicsPipelines = c2_CreateGraphicsPipelines;
    dt->vkDestroyPipeline = c2_DestroyPipeline;
    dt->vkCreateImageView = c2_CreateImageView;
    dt->vkDestroyImageView = c2_DestroyImageView;
    dt->vkDestroyImage = c2_DestroyImage;
    dt->vkCreateFramebuffer = c2_CreateFramebuffer;
    dt->vkDestroyFramebuffer = c2_DestroyFramebuffer;
    dt->vkBeginCommandBuffer = c2_BeginCommandBuffer;
    dt->vkCmdBindPipeline = c2_CmdBindPipeline;
    dt->vkCmdBeginRenderPass = c2_CmdBeginRenderPass;
    dt->vkCmdEndRenderPass = c2_CmdEndRenderPass;
    if (dt->vkCmdBeginRenderPass2 && dt->vkCmdEndRenderPass2) {
        dt->vkCmdBeginRenderPass2 = c2_CmdBeginRenderPass2;
        dt->vkCmdEndRenderPass2 = c2_CmdEndRenderPass2;
    }
    if (dt->vkCmdBeginRendering && dt->vkCmdEndRendering) {
        dt->vkCmdBeginRendering = c2_CmdBeginRendering;
        dt->vkCmdEndRendering = c2_CmdEndRendering;
    }
#define HOOK(f) if (dt->vk##f) dt->vk##f = c2_##f
    HOOK(CmdSetViewport); HOOK(CmdSetViewportWithCount); HOOK(CmdSetScissor); HOOK(CmdSetScissorWithCount);
    HOOK(CmdDraw); HOOK(CmdDrawIndexed); HOOK(CmdDrawIndirect); HOOK(CmdDrawIndexedIndirect); HOOK(CmdDrawIndirectCount);
    HOOK(CmdDrawIndexedIndirectCount); HOOK(CmdDrawMultiEXT); HOOK(CmdDrawMultiIndexedEXT); HOOK(CmdDrawIndirectByteCountEXT);
    HOOK(CmdClearAttachments);
#undef HOOK
    VKB_INFO("C2a: device %u: NMS encoder draws may write native ASTC blocks (VKBRIDGE_NMSENC_FUSE=1)", t->id);
}

/* the twin thread stopped before anything beneath goes (server_instance.c: first in the device's teardown): the twin it is
 * making finishes, the queue is dropped; no new job starts it again */
void vkb_c2a_device_quiesce(vkb_srv_table *t)
{
    vkb_c2a *g = t->c2a;
    if (!g) return;
    pthread_mutex_lock(&g->jlk);
    __atomic_store_n(&g->jstop, 1, __ATOMIC_RELAXED);
    pthread_cond_signal(&g->jcv);
    int joined = g->jstarted;
    g->jstarted = 0;
    pthread_mutex_unlock(&g->jlk);
    if (joined) pthread_join(g->jth, NULL);
    pthread_mutex_lock(&g->jlk);
    c2a_job *j = g->jh;
    g->jh = g->jt = NULL;
    pthread_mutex_unlock(&g->jlk);
    for (c2a_job *nx; j; j = nx) nx = j->next, vkb_pk_release(g->pk, j->k), free(j);
}

void vkb_c2a_device_destroy(vkb_srv_table *t)
{
    vkb_c2a *g = t->c2a;
    if (!g) return;
    vkb_c2a_device_quiesce(t);
    vkb_dispatch *dt = &t->dt;
#define UNHOOK(f, w) if (dt->f == w) dt->f = g->next.f
    UNHOOK(vkCreateShaderModule, c2_CreateShaderModule);
    UNHOOK(vkDestroyShaderModule, c2_DestroyShaderModule);
    UNHOOK(vkDestroyPipelineLayout, c2_DestroyPipelineLayout);
    UNHOOK(vkDestroyRenderPass, c2_DestroyRenderPass);
    UNHOOK(vkCreateGraphicsPipelines, c2_CreateGraphicsPipelines);
    UNHOOK(vkDestroyPipeline, c2_DestroyPipeline);
    UNHOOK(vkCreateImageView, c2_CreateImageView);
    UNHOOK(vkDestroyImageView, c2_DestroyImageView);
    UNHOOK(vkDestroyImage, c2_DestroyImage);
    UNHOOK(vkCreateFramebuffer, c2_CreateFramebuffer);
    UNHOOK(vkDestroyFramebuffer, c2_DestroyFramebuffer);
    UNHOOK(vkBeginCommandBuffer, c2_BeginCommandBuffer);
    UNHOOK(vkCmdBindPipeline, c2_CmdBindPipeline);
    UNHOOK(vkCmdBeginRenderPass, c2_CmdBeginRenderPass);
    UNHOOK(vkCmdEndRenderPass, c2_CmdEndRenderPass);
    UNHOOK(vkCmdBeginRenderPass2, c2_CmdBeginRenderPass2);
    UNHOOK(vkCmdEndRenderPass2, c2_CmdEndRenderPass2);
    UNHOOK(vkCmdBeginRendering, c2_CmdBeginRendering);
    UNHOOK(vkCmdEndRendering, c2_CmdEndRendering);
#define UNHOOK2(f) UNHOOK(vk##f, c2_##f)
    UNHOOK2(CmdSetViewport); UNHOOK2(CmdSetViewportWithCount); UNHOOK2(CmdSetScissor); UNHOOK2(CmdSetScissorWithCount);
    UNHOOK2(CmdDraw); UNHOOK2(CmdDrawIndexed); UNHOOK2(CmdDrawIndirect); UNHOOK2(CmdDrawIndexedIndirect); UNHOOK2(CmdDrawIndirectCount);
    UNHOOK2(CmdDrawIndexedIndirectCount); UNHOOK2(CmdDrawMultiEXT); UNHOOK2(CmdDrawMultiIndexedEXT); UNHOOK2(CmdDrawIndirectByteCountEXT);
    UNHOOK2(CmdClearAttachments);
#undef UNHOOK2
#undef UNHOOK
    for (uint32_t b = 0; b < C2A_PST; b++)
        for (c2a_pst *x = g->pst[b], *nx; x; x = nx) nx = x->next, free(x);
    for (uint32_t i = 0; i < C2A_ENC_MAX; i++) /* the game destroys its pipelines first; what is left goes now */
        for (int q = 0; q < 2; q++)
            if (g->enc[i].twin[q]) g->next.vkDestroyPipeline(t->device, g->enc[i].twin[q], NULL);
    for (int q = 0; q < 2; q++)
        if (g->fused_mod[q]) g->next.vkDestroyShaderModule(t->device, g->fused_mod[q], NULL);
    vkb_c2a_line(1);
    vkb_pk_destroy(g->pk);
    t->c2a = NULL;
    pthread_mutex_destroy(&g->lk);
    pthread_mutex_destroy(&g->jlk);
    pthread_cond_destroy(&g->jcv);
    free(g);
}
