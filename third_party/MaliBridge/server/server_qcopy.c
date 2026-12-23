/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * A client's replayed vkCmdCopyQueryPoolResults, checked on PowerVR against what the driver made its pool and buffer with.
 *
 * Why: a player log (Redmi 24094RAD4G, PowerVR B-Series BXM-8-256, driver 1.615.2347; Steam's menus on the GPU, chosen in
 * Setup): six 'CONTAINED driver crash: signal 11 (address 0x0) in vkCmdCopyQueryPoolResults (command N of N+4 ...)' in one
 * session, each on a web helper device through zink, the copy right after vkCmdWriteTimestamp vkCmdEndRendering
 * (vulkan.mtk.so+0x141328). The line could not say what the copy was given.
 *
 * Now, on PowerVR (where server_children.c notes every query pool and buffer the driver makes, with its type and count or
 * its size), a copy the spec does not allow is left out with a line naming the argument (at most 8 lines a device): a NULL
 * pool or buffer, queries past the pool's count, bytes past the buffer's size (occlusion and timestamp pools, whose result
 * is one value a query). A pool or buffer not among the noted ones is passed on as before (nothing is left out on a guess).
 * A copy that goes to the driver is noted per thread for the call, so the crash line of one that still faults names its
 * pool (type, count), queries, buffer (size), offset, stride and flags (vkb_qcopy_describe, server_crashctx.c).
 * Cost: one lookup of two handles under the children's lock per replayed copy, on PowerVR only; elsewhere not installed.
 * VKBRIDGE_QCOPY_GUARD=0: not installed.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdio.h>
#include <string.h>

static PFN_vkCmdCopyQueryPoolResults qc_next[VKB_MAX_TABLES];
static uint32_t qc_said[VKB_MAX_TABLES];

typedef struct {
    uint64_t pool, buf, off, stride, pinfo, bsize;
    uint32_t first, count, flags;
    int pk, bk;
} qc_note;

static __thread qc_note qc_cur;
static __thread int qc_cur_set;

#define H(x) ((uint64_t)(uintptr_t)(x))

static const char *type_name(uint32_t t)
{
    switch (t) {
    case VK_QUERY_TYPE_OCCLUSION: return "occlusion";
    case VK_QUERY_TYPE_PIPELINE_STATISTICS: return "pipeline statistics";
    case VK_QUERY_TYPE_TIMESTAMP: return "timestamp";
    default: return "other type";
    }
}

static VKAPI_ATTR void VKAPI_CALL qc_CmdCopyQueryPoolResults(VkCommandBuffer cb, VkQueryPool pool, uint32_t first, uint32_t count,
                                                             VkBuffer buf, VkDeviceSize off, VkDeviceSize stride, VkQueryResultFlags flags)
{
    vkb_srv_table *t = vkb_srv_current_table();
    uint32_t id = t && t->id < VKB_MAX_TABLES ? t->id : 0;
    uint64_t pinfo = 0, bsize = 0;
    int pk = t && pool ? vkb_children_lookup(t->device, 0, H(pool), &pinfo) : -1;
    int bk = t && buf ? vkb_children_lookup(t->device, 1, H(buf), &bsize) : -1;
    uint32_t pcount = (uint32_t)pinfo, ptype = (uint32_t)(pinfo >> 32);
    char why[160];
    why[0] = 0;
    if (!pool) {
        snprintf(why, sizeof(why), "the query pool is NULL");
    } else if (!buf) {
        snprintf(why, sizeof(why), "the buffer is NULL");
    } else if (pk == 1 && (first >= pcount || count > pcount - first)) {
        snprintf(why, sizeof(why), "queries %u..%llu past the pool's %u", first, (unsigned long long)first + count - 1, pcount);
    } else if (pk == 1 && bk == 1 && count && (ptype == VK_QUERY_TYPE_OCCLUSION || ptype == VK_QUERY_TYPE_TIMESTAMP)) {
        uint64_t per = (flags & VK_QUERY_RESULT_64_BIT ? 8u : 4u) * (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT ? 2u : 1u);
        uint64_t end = off + (uint64_t)(count - 1) * stride + per;
        if (off >= bsize || end > bsize || end < off)
            snprintf(why, sizeof(why), "bytes %llu..%llu past the buffer's %llu", (unsigned long long)off, (unsigned long long)end,
                     (unsigned long long)bsize);
    }
    if (why[0]) {
        uint32_t k = __atomic_fetch_add(&qc_said[id], 1, __ATOMIC_RELAXED);
        if (k < 8) {
            const vkb_srv_proc *p = t ? t->proc : NULL;
            VKB_WARN("query copy not passed to the driver (device %u, %s pid %d): pool %#llx, queries %u..%llu, buffer %#llx at offset %llu, "
                     "stride %llu, flags %#x: %s%s",
                     id, p && p->comm[0] ? p->comm : "?", p ? p->pid : 0, (unsigned long long)H(pool), first,
                     (unsigned long long)first + count - 1, (unsigned long long)H(buf), (unsigned long long)off, (unsigned long long)stride,
                     (unsigned)flags, why, k == 7 ? " (further ones on this device not said)" : "");
        }
        return;
    }
    qc_cur = (qc_note){H(pool), H(buf), off, stride, pinfo, bsize, first, count, flags, pk, bk};
    __atomic_store_n(&qc_cur_set, 1, __ATOMIC_RELEASE);
    qc_next[id](cb, pool, first, count, buf, off, stride, flags);
    __atomic_store_n(&qc_cur_set, 0, __ATOMIC_RELEASE);
}

void vkb_qcopy_device_init(vkb_srv_table *t)
{
    const char *e = vkb_srv_env("VKBRIDGE_QCOPY_GUARD");
    if (e && *e == '0') return;
    if (t->id >= VKB_MAX_TABLES || !t->dt.vkCmdCopyQueryPoolResults || !vkb_children_pvr(t->device)) return;
    qc_said[t->id] = 0;
    qc_next[t->id] = t->dt.vkCmdCopyQueryPoolResults;
    t->dt.vkCmdCopyQueryPoolResults = qc_CmdCopyQueryPoolResults;
    VKB_INFO("device %u (pid %d): query copies checked before the driver against the pools and buffers it made (PowerVR; "
             "VKBRIDGE_QCOPY_GUARD=0: off)",
             t->id, t->proc ? t->proc->pid : 0);
}

/* The crash line's account of a copy that faulted in the driver (server_crashctx.c); said once: a contained fault jumps
 * out of the call, which never clears its note. No locks: the note was copied before the call. */
int vkb_qcopy_describe(char *buf, size_t cap)
{
    if (!cap || !__atomic_load_n(&qc_cur_set, __ATOMIC_ACQUIRE)) return 0;
    __atomic_store_n(&qc_cur_set, 0, __ATOMIC_RELEASE);
    const qc_note *c = &qc_cur;
    char pd[64], bd[64];
    if (c->pk == 1)
        snprintf(pd, sizeof(pd), "%s, %u quer%s", type_name((uint32_t)(c->pinfo >> 32)), (uint32_t)c->pinfo,
                 (uint32_t)c->pinfo == 1 ? "y" : "ies");
    else
        snprintf(pd, sizeof(pd), "%s", c->pk == 0 ? "not among the driver's live pools" : "not recorded");
    if (c->bk == 1)
        snprintf(bd, sizeof(bd), "%llu bytes", (unsigned long long)c->bsize);
    else
        snprintf(bd, sizeof(bd), "%s", c->bk == 0 ? "not among the driver's live buffers" : "not recorded");
    int n = snprintf(buf, cap,
                     "vkbridge-server E   query copy: pool %#llx (%s), queries %u..%llu, to buffer %#llx (%s) at offset %llu, stride %llu, "
                     "flags %#x\n",
                     (unsigned long long)c->pool, pd, c->first, (unsigned long long)c->first + c->count - 1, (unsigned long long)c->buf, bd,
                     (unsigned long long)c->off, (unsigned long long)c->stride, (unsigned)c->flags);
    return n < 0 ? 0 : (size_t)n >= cap ? (int)cap - 1 : n;
}
