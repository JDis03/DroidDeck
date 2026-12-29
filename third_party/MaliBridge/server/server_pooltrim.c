/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * POOLTRIM: a command pool that recorded a load screen's worth of commands keeps the driver's memory for it (vkResetCommandPool
 * goes to the driver with the app's flags, 0 in DXVK and vkd3d-proton, and nothing calls vkTrimCommandPool), so a phone with 6-8 GB
 * carries tens of MB of idle driver heap for the rest of the session.
 *
 * What a pool recorded: each replayed vkEndCommandBuffer (server_conn.c) adds the stream's bytes to its pool (vkb_pooltrim_cb_recorded;
 * the pool of a command buffer is noted at vkAllocateCommandBuffers). At vkResetCommandPool the bytes of the cycle that ends are
 * judged: the pool remembers the most it has held ("held"); when the cycle sizes of two windows of 32 resets (the most of them) are
 * under a quarter of it and it held at least 256 KiB, vkTrimCommandPool is called once, right after the driver's reset, and the
 * pool holds what the recent windows needed. A steady workload, or one with a big frame at least once in 64 resets, never trims.
 *
 * Thread: everything runs in the handler of the app's vkResetCommandPool, on the thread that owns the pool (Vulkan: a pool is
 * externally synchronised), through the table of the device (a driver call off the replay thread without the current table crashed before:
 * no table, no trim). The trim goes down the device's table, so the idle-pool trim beneath (server_cmdtrim.c) sees it as a pool
 * call and never trims the same pool at the same time. Accounting is lock-free and lossy (a slot taken by another pool starts over): a lost
 * count can only delay or add a trim, which only returns memory. VKBRIDGE_POOL_TRIM=0 turns it off (and the scratch descriptor
 * pool trim of server_emu_cmdstate.c); VKBRIDGE_STREAM_TRIM=0 too (the switch of the whole trim: the client's stream buffers
 * as well). Both are read per game (vkb_srv_env: its preset file, <cache dir>/env, the environment).
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdlib.h>
#include <string.h>

#define PT_WINDOW 32u
#define PT_FLOOR (256u << 10)
#define PT_POOLS 256u
#define PT_CBS 4096u

typedef struct pt_state {
    uint32_t n;
    uint64_t cur, prev, held;
} pt_state;

/* One reset cycle of `bytes`: nonzero when the pool should be trimmed now. */
static int pt_note(pt_state *s, uint64_t bytes)
{
    if (bytes > s->cur) s->cur = bytes;
    if (bytes > s->held) s->held = bytes;
    if (++s->n < PT_WINDOW) return 0;
    uint64_t recent = s->cur > s->prev ? s->cur : s->prev;
    s->prev = s->cur;
    s->cur = 0;
    s->n = 0;
    if (s->held < PT_FLOOR || recent * 4 > s->held) return 0;
    s->held = recent;
    return 1;
}

typedef struct pt_pool {
    uint64_t pool; /* 0: free */
    uint64_t bytes; /* recorded since the last reset (atomic) */
    pt_state st;
} pt_pool;
typedef struct pt_cb {
    uint64_t cb, pool;
} pt_cb;

static pt_pool pt_pools[PT_POOLS];
static pt_cb pt_cbs[PT_CBS];
static PFN_vkResetCommandPool pt_reset_next[VKB_MAX_TABLES];
static PFN_vkAllocateCommandBuffers pt_alloc_next[VKB_MAX_TABLES];
static int pt_on[VKB_MAX_TABLES];
static uint64_t pt_trims, pt_resets;

static inline uint32_t pt_slot(uint64_t h, uint32_t n)
{
    h ^= h >> 17;
    h *= 0x9e3779b97f4a7c15ull;
    return (uint32_t)(h >> 40) & (n - 1);
}

static pt_pool *pt_find(uint64_t pool)
{
    pt_pool *p = &pt_pools[pt_slot(pool, PT_POOLS)];
    if (__atomic_load_n(&p->pool, __ATOMIC_RELAXED) != pool) {
        memset(&p->st, 0, sizeof(p->st));
        __atomic_store_n(&p->bytes, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&p->pool, pool, __ATOMIC_RELAXED);
    }
    return p;
}

void vkb_pooltrim_cb_recorded(VkCommandBuffer cb, size_t bytes)
{
    pt_cb *c = &pt_cbs[pt_slot((uint64_t)(uintptr_t)cb, PT_CBS)];
    uint64_t pool = __atomic_load_n(&c->pool, __ATOMIC_RELAXED);
    if (!pool || __atomic_load_n(&c->cb, __ATOMIC_RELAXED) != (uint64_t)(uintptr_t)cb) return;
    pt_pool *p = &pt_pools[pt_slot(pool, PT_POOLS)];
    if (__atomic_load_n(&p->pool, __ATOMIC_RELAXED) == pool) __atomic_add_fetch(&p->bytes, bytes, __ATOMIC_RELAXED);
}

static VKAPI_ATTR VkResult VKAPI_CALL pt_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *cbs)
{
    vkb_srv_table *t = vkb_srv_current_table();
    uint32_t id = t && t->id < VKB_MAX_TABLES ? t->id : 0;
    VkResult r = pt_alloc_next[id](d, ai, cbs);
    if (r == VK_SUCCESS && ai && cbs) {
        for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
            pt_cb *c = &pt_cbs[pt_slot((uint64_t)(uintptr_t)cbs[i], PT_CBS)];
            __atomic_store_n(&c->pool, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&c->cb, (uint64_t)(uintptr_t)cbs[i], __ATOMIC_RELAXED);
            __atomic_store_n(&c->pool, (uint64_t)ai->commandPool, __ATOMIC_RELAXED);
        }
        pt_find((uint64_t)ai->commandPool);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL pt_ResetCommandPool(VkDevice d, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
    vkb_srv_table *t = vkb_srv_current_table();
    uint32_t id = t && t->id < VKB_MAX_TABLES ? t->id : 0;
    VkResult r = pt_reset_next[id](d, pool, flags);
    if (r != VK_SUCCESS || !t || !pool || !t->real.vkTrimCommandPool) return r;
    pt_pool *p = pt_find((uint64_t)pool);
    uint64_t bytes = __atomic_exchange_n(&p->bytes, 0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pt_resets, 1, __ATOMIC_RELAXED);
    if (pt_note(&p->st, bytes)) {
        t->real.vkTrimCommandPool(d, pool, 0);
        uint64_t n = __atomic_add_fetch(&pt_trims, 1, __ATOMIC_RELAXED);
        if (n == 1 || (n & 63) == 0)
            VKB_INFO("pool trim: %llu command pools trimmed so far (a pool's recorded size fell under a quarter of its peak for 64 resets; "
                     "%llu resets seen)", (unsigned long long)n, (unsigned long long)__atomic_load_n(&pt_resets, __ATOMIC_RELAXED));
    }
    return r;
}

void vkb_pooltrim_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    pt_on[t->id] = 0;
    const char *v = vkb_srv_env("VKBRIDGE_POOL_TRIM"), *s = vkb_srv_env("VKBRIDGE_STREAM_TRIM");
    if ((v && !strcmp(v, "0")) || (s && !strcmp(s, "0"))) {
        VKB_INFO("device %u: pool trim off (%s=0)", t->id, v && !strcmp(v, "0") ? "VKBRIDGE_POOL_TRIM" : "VKBRIDGE_STREAM_TRIM");
        return;
    }
    if (!t->dt.vkResetCommandPool || !t->dt.vkAllocateCommandBuffers || !t->real.vkTrimCommandPool) return;
    pt_reset_next[t->id] = t->dt.vkResetCommandPool;
    pt_alloc_next[t->id] = t->dt.vkAllocateCommandBuffers;
    t->dt.vkResetCommandPool = t->real.vkResetCommandPool = pt_ResetCommandPool;
    t->dt.vkAllocateCommandBuffers = t->real.vkAllocateCommandBuffers = pt_AllocateCommandBuffers;
    pt_on[t->id] = 1;
    VKB_INFO("device %u: pool trim on (vkTrimCommandPool after a pool's recorded size falls back; VKBRIDGE_POOL_TRIM=0 turns it off)", t->id);
}

int vkb_pooltrim_on(const vkb_srv_table *t)
{
    return t && t->id < VKB_MAX_TABLES && pt_on[t->id];
}
