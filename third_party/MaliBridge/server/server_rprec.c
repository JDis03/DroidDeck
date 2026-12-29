/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * What a render pass begin handed the driver, for the crash line (server_crashctx.c).
 *
 * Why: player logs (Xiaomi 2608BPX34C, XRing O3, Mali-G2-Ultra-NX MC16; The Adventures of Elliot, UE5 under vkd3d-proton, two
 * sessions 12-13 and 12-14): 'CONTAINED driver crash: signal 11 (address 0x18) in vkCmdBeginRendering (command 148 of 266 of
 * command buffer ...'s replay) ... libGLES_mali.so+0x1213810', and 3.5 s later the next render pass of another program faulted
 * in the same driver code. A null read at a small offset fits a null attachment or resolve view, or a driver allocation that
 * failed; the line could not say which, nor the pass's shape. Here each vkCmdBeginRendering notes the pass in thread-local
 * memory for the call's length (render area, layers, view mask, flags, every color attachment's view, layout, load/store and
 * resolve, depth and stencil, the pNext kinds); the crash handler prints the note, once. Off with VKBRIDGE_RPREC=0.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdio.h>
#include <string.h>

#define RP_MAXC 8

typedef struct {
    uint64_t view, resolve_view;
    uint32_t layout, resolve_mode, load, store;
} rp_att;

typedef struct {
    int32_t x, y;
    uint32_t w, h, layers, view_mask, flags, ncolor;
    rp_att c[RP_MAXC];
    int has_depth, has_stencil;
    rp_att depth, stencil;
    uint32_t pnext[3], npnext;
} rp_note;

static __thread rp_note rp_cur;
static __thread int rp_set;
static PFN_vkCmdBeginRendering rp_next[VKB_MAX_TABLES];
static int rp_off = -1;

static uint32_t rp_id(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < VKB_MAX_TABLES ? t->id : 0;
}

/* the next begin for this call: the current table's; with no current table (a server-side call), any device's (beneath this
 * record there is the driver's entry, the same for every device of the driver) */
static PFN_vkCmdBeginRendering rp_pick(PFN_vkCmdBeginRendering *tab)
{
    uint32_t id = rp_id();
    if (tab[id]) return tab[id];
    for (uint32_t i = 1; i < VKB_MAX_TABLES; i++)
        if (tab[i]) return tab[i];
    return NULL;
}

static void rp_take(const VkRenderingAttachmentInfo *a, rp_att *o)
{
    o->view = (uint64_t)(uintptr_t)a->imageView;
    o->layout = (uint32_t)a->imageLayout;
    o->resolve_mode = (uint32_t)a->resolveMode;
    o->resolve_view = (uint64_t)(uintptr_t)a->resolveImageView;
    o->load = (uint32_t)a->loadOp;
    o->store = (uint32_t)a->storeOp;
}

static void rp_note_it(const VkRenderingInfo *ri)
{
    rp_note *n = &rp_cur;
    memset(n, 0, sizeof(*n));
    if (ri) {
        n->x = ri->renderArea.offset.x, n->y = ri->renderArea.offset.y;
        n->w = ri->renderArea.extent.width, n->h = ri->renderArea.extent.height;
        n->layers = ri->layerCount, n->view_mask = ri->viewMask, n->flags = (uint32_t)ri->flags;
        n->ncolor = ri->colorAttachmentCount;
        for (uint32_t i = 0; ri->pColorAttachments && i < ri->colorAttachmentCount && i < RP_MAXC; i++)
            rp_take(&ri->pColorAttachments[i], &n->c[i]);
        if (ri->pDepthAttachment) n->has_depth = 1, rp_take(ri->pDepthAttachment, &n->depth);
        if (ri->pStencilAttachment) n->has_stencil = 1, rp_take(ri->pStencilAttachment, &n->stencil);
        for (const VkBaseInStructure *p = ri->pNext; p && n->npnext < 3; p = p->pNext) n->pnext[n->npnext++] = (uint32_t)p->sType;
    }
    __atomic_store_n(&rp_set, 1, __ATOMIC_RELEASE);
}

static VKAPI_ATTR void VKAPI_CALL rp_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    PFN_vkCmdBeginRendering next = rp_pick(rp_next);
    if (!next) return;
    rp_note_it(ri);
    next(cb, ri);
    __atomic_store_n(&rp_set, 0, __ATOMIC_RELEASE);
}

void vkb_rprec_device_init(vkb_srv_table *t)
{
    if (rp_off < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_RPREC");
        rp_off = e && *e == '0';
        if (rp_off) VKB_INFO("render pass records for the crash line: off (VKBRIDGE_RPREC=0)");
    }
    if (rp_off || !t || !t->is_device || !t->id || t->id >= VKB_MAX_TABLES) return;
    /* beneath the layers above, so the replay's own begin is noted whichever table it goes through */
    if (t->real.vkCmdBeginRendering && t->real.vkCmdBeginRendering != rp_CmdBeginRendering) {
        rp_next[t->id] = t->real.vkCmdBeginRendering;
        if (t->dt.vkCmdBeginRendering == t->real.vkCmdBeginRendering) t->dt.vkCmdBeginRendering = rp_CmdBeginRendering;
        t->real.vkCmdBeginRendering = rp_CmdBeginRendering;
    }
}

#define ADD(...)                                                                                        \
    do {                                                                                                \
        if (n >= 0 && (size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, __VA_ARGS__);           \
    } while (0)

static int rp_att_text(char *buf, size_t cap, const rp_att *a)
{
    int n = 0;
    if (a->view) ADD("view 0x%llx", (unsigned long long)a->view);
    else ADD("view NULL");
    ADD(" layout %u load %u store %u", a->layout, a->load, a->store);
    if (a->resolve_mode) {
        if (a->resolve_view) ADD(" resolve mode %u -> 0x%llx", a->resolve_mode, (unsigned long long)a->resolve_view);
        else ADD(" resolve mode %u -> NULL", a->resolve_mode);
    }
    return n;
}

/* The crash line's account of the render pass whose begin faulted; said once (a contained fault jumps out of the call, which
 * never clears its note). Thread-local: the faulting thread's own note. */
int vkb_rprec_describe(char *buf, size_t cap)
{
    if (!cap || !__atomic_load_n(&rp_set, __ATOMIC_ACQUIRE)) return 0;
    __atomic_store_n(&rp_set, 0, __ATOMIC_RELEASE);
    const rp_note *r = &rp_cur;
    int n = 0;
    uint32_t nulls = 0, rnulls = 0;
    for (uint32_t i = 0; i < r->ncolor && i < RP_MAXC; i++) nulls += !r->c[i].view, rnulls += r->c[i].resolve_mode && !r->c[i].resolve_view;
    ADD("vkbridge-server E   render pass begun: area %ux%u at %d,%d, layers %u, view mask 0x%x, flags 0x%x; %u color attachment(s) "
        "(%u with a NULL view, %u resolving to NULL)",
        r->w, r->h, r->x, r->y, r->layers, r->view_mask, r->flags, r->ncolor, nulls, rnulls);
    ADD("; depth: ");
    if (r->has_depth && n >= 0 && (size_t)n < cap) n += rp_att_text(buf + n, cap - (size_t)n, &r->depth);
    else ADD("none");
    ADD("; stencil: ");
    if (r->has_stencil && n >= 0 && (size_t)n < cap) n += rp_att_text(buf + n, cap - (size_t)n, &r->stencil);
    else ADD("none");
    if (r->npnext) {
        ADD("; pNext sType");
        for (uint32_t i = 0; i < r->npnext; i++) ADD(" %u", r->pnext[i]);
    }
    ADD("\n");
    for (uint32_t i = 0; i < r->ncolor && i < RP_MAXC; i++) {
        ADD("vkbridge-server E     color %u: ", i);
        if (n >= 0 && (size_t)n < cap) n += rp_att_text(buf + n, cap - (size_t)n, &r->c[i]);
        ADD("\n");
    }
    if (r->ncolor > RP_MAXC) ADD("vkbridge-server E     (%u more color attachments not noted)\n", r->ncolor - RP_MAXC);
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int)cap - 1;
    return n;
}
