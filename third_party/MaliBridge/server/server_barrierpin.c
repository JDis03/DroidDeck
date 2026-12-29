/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * barrier store: what Arm's driver reads later of a vkCmdPipelineBarrier2 / vkCmdSetEvent2 / vkCmdWaitEvents2 lives in storage of
 * its command buffer until that command buffer is recorded again (EXITCRASH, the store replaced the pin's copy: EXITRE 11-26).
 *
 * Why: Arm's r49p1 driver (Mali-G925: test and player G925 tablets) does not always run a vkCmdPipelineBarrier2 when it
 * is recorded. In a command buffer it defers commands for (its object's field +64 set), the barrier is queued as an object of its
 * own (libGLES_mali.so 0x934970 -> 0x93f670, vtable 0x30a0e00) holding a copy of the 64-byte VkDependencyInfo only (0x9452e0:
 * two 32-byte copies, ldp/stp q at 0x945378-0x945388), and is run later, inside vkQueueSubmit2 (the object's call 0x9453b0 ->
 * 0x934580): the copy's pMemoryBarriers / pBufferMemoryBarriers / pImageMemoryBarriers still point at the caller's arrays. The
 * caller here is the server's replay of the command stream (server_conn.c, vkEndCommandBuffer), whose arrays live in the
 * connection's arena, reset after every request and freed when the connection ends. So the driver reads, at the submit, memory the
 * next requests have overwritten, and at a game's quit - when the game's threads go and their connections end, while a command buffer
 * one of them recorded is still to be submitted - memory that is unmapped: the quit-time 'CONTAINED driver crash ... in
 * vkQueueSubmit2 (a request of an asynchronous batch)' of RE8, Lies of P, Elden Ring and Bright Memory on the G925 (pc +0x934614
 * in the players' driver = the load of pMemoryBarriers[i].srcStageMask in 0x934580; the address always 0x60/0x70 into the first
 * page of a freed 64 KB arena block, the block's guard page and the scudo layout around it).
 *
 * vkCmdSetEvent2 and vkCmdWaitEvents2 are deferred the same way (EVENTPIN, r44p1 libGLES_mali of the G720/G615 line and
 * r49p1): the driver keeps the caller's pDependencyInfo pointer itself for vkCmdSetEvent2 (r44p1 0x8a2f6c -> 0x8b0320) and a copy of
 * each 64-byte VkDependencyInfo, its arrays the caller's, for vkCmdWaitEvents2 (0x8b0360); so for both the structs too live
 * in the store. vkCmdPipelineBarrier and vkCmdWaitEvents (v1) copy their arrays (memcpy in 0x8af680 / 0x8b0040): not in it. The driver defers only in command buffers begun with VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT (vkBeginCommandBuffer
 * 0x899a20 tbnz flags bit 2 -> the deferred list at the command buffer's +80; r49p1 0x92bc94 -> +64): vkd3d-proton's per-queue full
 * barrier, appended to every ExecuteCommandLists submission, is one.
 *
 * The store (on by default on Mali: Arm's driver and vendor 0x13B5, and wherever the imitation below is on; VKBRIDGE_BARRIER_STORE=1
 * anywhere, =all every command buffer, =0 off: the connection's arena, the bug): the replay (server_conn.c vkEndCommandBuffer) reads
 * the flags of the stream's own vkBeginCommandBuffer; in a SIMULTANEOUS_USE command buffer it decodes those three commands - the
 * structs, their arrays and pNext chains - with an arena the command buffer owns instead of the connection's. So what the driver
 * keeps points at memory that lives until the command buffer begins again (rewound at the first such command of its next
 * recording, to one block that held the last one: no malloc when recordings keep their size), is freed, its pool destroyed, or the
 * device goes (a command buffer is never pending at those points). Cost: one locked lookup per such recording, none per barrier, no
 * copy; other command buffers decode as before. A layer giving the driver arrays of its own (export twin, dispatch barrier mode 9)
 * takes them from the same storage (vkb_bstore_replay_alloc). Before 11-26 the pin copied the three arrays of every barrier again
 * into per-command-buffer chunks under a striped lock (-2.2 to -2.6 % fps on the G720 / G925); VKBRIDGE_BARRIER_PIN is ignored now.
 *
 * Imitation (host tests: lavapipe runs barriers at once), VKBRIDGE_TEST_DEFER_BARRIER2=1: installed nearest the
 * driver, in a command buffer begun with SIMULTANEOUS_USE (as the driver; =all: in every command buffer) it keeps what Arm's driver
 * keeps (the 64-byte VkDependencyInfo copy) and a hash of the arrays' bytes, and at every
 * vkQueueSubmit/vkQueueSubmit2 of the command buffer reads the arrays again through the copy as the driver does: a changed hash is
 * the bug (on the device: a wrong barrier, or a fault when the memory is gone). Its totals are logged when the device goes:
 * 'test: defer_barrier2: device N: R barrier(s) read at a submit, C with arrays changed since their record'.
 * VKBRIDGE_TEST_NOOP_BARRIER2=1 (host bench, barrierpin_check bench): the driver's vkCmdPipelineBarrier2 does nothing, so the time
 * of a replay of barriers is the bridge's own.
 * Our own code from the Vulkan specification and the driver's disassembly.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static uint32_t tid(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < VKB_MAX_TABLES ? t->id : 0;
}

/* ------------------------------------------------------------------ the imitation (host tests) */

typedef struct im_bar {
    VkDependencyInfo copy;     /* what the driver keeps: the struct, its pointers the caller's */
    const VkDependencyInfo *p; /* vkCmdSetEvent2: the driver keeps the caller's pointer itself (no copy); NULL otherwise */
    uint64_t shash;            /* vkCmdSetEvent2: the struct's bytes at the record */
    uint64_t hash;             /* the arrays' bytes at the record */
    struct im_bar *next;
} im_bar;

typedef struct im_cb {
    VkCommandBuffer cb;
    uint32_t table;
    im_bar *bars;
    struct im_cb *next;
} im_cb;

static pthread_mutex_t im_lock = PTHREAD_MUTEX_INITIALIZER;
static im_cb *im_cbs[256];
static PFN_vkCmdPipelineBarrier2 im_barrier2_next[VKB_MAX_TABLES];
static PFN_vkBeginCommandBuffer im_begin_next[VKB_MAX_TABLES];
static PFN_vkResetCommandBuffer im_reset_next[VKB_MAX_TABLES];
static PFN_vkFreeCommandBuffers im_free_next[VKB_MAX_TABLES];
static PFN_vkQueueSubmit im_submit_next[VKB_MAX_TABLES];
static PFN_vkQueueSubmit2 im_submit2_next[VKB_MAX_TABLES];
static PFN_vkCmdSetEvent2 im_setev2_next[VKB_MAX_TABLES];
static PFN_vkCmdWaitEvents2 im_waitev2_next[VKB_MAX_TABLES];
static uint64_t im_read[VKB_MAX_TABLES], im_changed[VKB_MAX_TABLES];
static int im_said;
static int im_all; /* VKBRIDGE_TEST_DEFER_BARRIER2=all: deferred in every command buffer, not only SIMULTANEOUS_USE ones */

static uint32_t im_slot(VkCommandBuffer cb)
{
    uint64_t h = (uint64_t)(uintptr_t)cb;
    h ^= h >> 17;
    h *= 0x9e3779b97f4a7c15ull;
    return (uint32_t)(h >> 56);
}

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

/* the arrays as the driver reads them through the copy */
static uint64_t arrays_hash(const VkDependencyInfo *d)
{
    uint64_t h = 0xcbf29ce484222325ull;
    if (d->memoryBarrierCount && d->pMemoryBarriers) h = fnv(h, d->pMemoryBarriers, d->memoryBarrierCount * sizeof(*d->pMemoryBarriers));
    if (d->bufferMemoryBarrierCount && d->pBufferMemoryBarriers)
        h = fnv(h, d->pBufferMemoryBarriers, d->bufferMemoryBarrierCount * sizeof(*d->pBufferMemoryBarriers));
    if (d->imageMemoryBarrierCount && d->pImageMemoryBarriers)
        h = fnv(h, d->pImageMemoryBarriers, d->imageMemoryBarrierCount * sizeof(*d->pImageMemoryBarriers));
    return h;
}

/* im_lock held */
static im_cb **im_find(VkCommandBuffer cb, uint32_t table)
{
    im_cb **pp = &im_cbs[im_slot(cb)];
    while (*pp && ((*pp)->cb != cb || (*pp)->table != table)) pp = &(*pp)->next;
    return pp;
}

static void im_drop(VkCommandBuffer cb, uint32_t table)
{
    pthread_mutex_lock(&im_lock);
    im_cb **pp = im_find(cb, table), *c = *pp;
    if (c) {
        *pp = c->next;
        for (im_bar *b = c->bars, *n; b; b = n) n = b->next, free(b);
        free(c);
    }
    pthread_mutex_unlock(&im_lock);
}

/* cb begins: Arm's driver defers its barriers only if it is begun with SIMULTANEOUS_USE (vkBeginCommandBuffer r44p1 0x899a20,
 * r49p1 0x92bc94): a record for it then, none otherwise (its barriers run at once, as lavapipe's) */
static void im_begin(VkCommandBuffer cb, uint32_t table, const VkCommandBufferBeginInfo *bi)
{
    im_drop(cb, table);
    if (!im_all && !(bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT))) return;
    pthread_mutex_lock(&im_lock);
    im_cb **pp = im_find(cb, table);
    if (!*pp && (*pp = calloc(1, sizeof(**pp)))) (*pp)->cb = cb, (*pp)->table = table;
    pthread_mutex_unlock(&im_lock);
}

/* one deferred dependency of cb kept as the driver keeps it: d copied (barriers, vkCmdWaitEvents2) or its pointer kept (keep_ptr: vkCmdSetEvent2) */
static void im_keep(VkCommandBuffer cb, uint32_t id, const VkDependencyInfo *d, int keep_ptr)
{
    if (!d) return;
    im_bar *b = calloc(1, sizeof(*b));
    if (!b) return;
    b->copy = *d;
    b->hash = arrays_hash(d);
    if (keep_ptr) b->p = d, b->shash = fnv(0xcbf29ce484222325ull, d, sizeof(*d));
    pthread_mutex_lock(&im_lock);
    im_cb **pp = im_find(cb, id); /* none: begun without SIMULTANEOUS_USE, not deferred */
    if (*pp) {
        b->next = (*pp)->bars;
        (*pp)->bars = b;
        b = NULL;
    }
    pthread_mutex_unlock(&im_lock);
    free(b);
}

static VKAPI_ATTR void VKAPI_CALL im_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    uint32_t id = tid();
    im_keep(cb, id, d, 0);
    im_barrier2_next[id](cb, d);
}

/* Arm's driver (r44p1 0x8a2f6c -> 0x8b0320, r49p1 0x945c70): a deferred vkCmdSetEvent2 keeps the caller's pDependencyInfo pointer */
static VKAPI_ATTR void VKAPI_CALL im_CmdSetEvent2(VkCommandBuffer cb, VkEvent ev, const VkDependencyInfo *d)
{
    uint32_t id = tid();
    im_keep(cb, id, d, 1);
    im_setev2_next[id](cb, ev, d);
}

/* Arm's driver (r44p1 0x8b0360, r49p1 0x945cb0): a deferred vkCmdWaitEvents2 copies the 64-byte VkDependencyInfo of each event,
 * whose barrier arrays stay the caller's */
static VKAPI_ATTR void VKAPI_CALL im_CmdWaitEvents2(VkCommandBuffer cb, uint32_t n, const VkEvent *evs, const VkDependencyInfo *ds)
{
    uint32_t id = tid();
    for (uint32_t i = 0; ds && i < n; i++) im_keep(cb, id, &ds[i], 0);
    im_waitev2_next[id](cb, n, evs, ds);
}

static VKAPI_ATTR VkResult VKAPI_CALL im_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    uint32_t id = tid();
    im_begin(cb, id, bi);
    return im_begin_next[id](cb, bi);
}

static VKAPI_ATTR VkResult VKAPI_CALL im_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    uint32_t id = tid();
    im_drop(cb, id);
    return im_reset_next[id](cb, f);
}

static VKAPI_ATTR void VKAPI_CALL im_FreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cbs)
{
    uint32_t id = tid();
    for (uint32_t i = 0; cbs && i < n; i++) im_drop(cbs[i], id);
    im_free_next[id](d, p, n, cbs);
}

/* the deferred barriers of cb run, as the driver runs them inside the submit */
static void im_run(uint32_t id, VkCommandBuffer cb)
{
    pthread_mutex_lock(&im_lock);
    im_cb *c = *im_find(cb, id);
    for (im_bar *b = c ? c->bars : NULL; b; b = b->next) {
        im_read[id]++;
        /* a kept pointer: the struct first (if it changed, its array pointers are not to be followed) */
        if (b->p ? fnv(0xcbf29ce484222325ull, b->p, sizeof(*b->p)) == b->shash && arrays_hash(b->p) == b->hash
                 : arrays_hash(&b->copy) == b->hash)
            continue;
        im_changed[id]++;
        if (!im_said++)
            VKB_WARN("VKBRIDGE_TEST_DEFER_BARRIER2: device %u: a barrier recorded into command buffer %p reads other arrays at this "
                     "submit than at its record (Arm's r49p1 driver reads them here: a wrong barrier, or its quit-time fault when "
                     "the memory is gone)", id, (void *)cb);
    }
    pthread_mutex_unlock(&im_lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL im_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    uint32_t id = tid();
    for (uint32_t i = 0; si && i < n; i++)
        for (uint32_t k = 0; k < si[i].commandBufferCount; k++) im_run(id, si[i].pCommandBuffers[k]);
    return im_submit_next[id](q, n, si, f);
}

static VKAPI_ATTR VkResult VKAPI_CALL im_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    uint32_t id = tid();
    for (uint32_t i = 0; si && i < n; i++)
        for (uint32_t k = 0; k < si[i].commandBufferInfoCount; k++) im_run(id, si[i].pCommandBufferInfos[k].commandBuffer);
    return im_submit2_next[id](q, n, si, f);
}

static void im_install(vkb_srv_table *t)
{
    const char *v = getenv("VKBRIDGE_TEST_DEFER_BARRIER2");
    if (!v || (strcmp(v, "1") && strcmp(v, "all")) || !t->dt.vkCmdPipelineBarrier2 || !t->dt.vkBeginCommandBuffer || !t->dt.vkResetCommandBuffer ||
        !t->dt.vkFreeCommandBuffers || !t->dt.vkQueueSubmit)
        return;
    im_read[t->id] = im_changed[t->id] = 0;
    im_all = !strcmp(v, "all");
#define IM_HOOK(field, fn, next)               \
    do {                                       \
        next[t->id] = t->dt.field;             \
        t->dt.field = t->real.field = fn;      \
    } while (0)
    IM_HOOK(vkCmdPipelineBarrier2, im_CmdPipelineBarrier2, im_barrier2_next);
    IM_HOOK(vkBeginCommandBuffer, im_BeginCommandBuffer, im_begin_next);
    IM_HOOK(vkResetCommandBuffer, im_ResetCommandBuffer, im_reset_next);
    IM_HOOK(vkFreeCommandBuffers, im_FreeCommandBuffers, im_free_next);
    IM_HOOK(vkQueueSubmit, im_QueueSubmit, im_submit_next);
    if (t->dt.vkQueueSubmit2) IM_HOOK(vkQueueSubmit2, im_QueueSubmit2, im_submit2_next);
    if (t->dt.vkCmdSetEvent2) IM_HOOK(vkCmdSetEvent2, im_CmdSetEvent2, im_setev2_next);
    if (t->dt.vkCmdWaitEvents2) IM_HOOK(vkCmdWaitEvents2, im_CmdWaitEvents2, im_waitev2_next);
#undef IM_HOOK
    VKB_WARN("VKBRIDGE_TEST_DEFER_BARRIER2: device %u: barriers are read again at their command buffer's submit, as Arm's r49p1 "
             "driver runs them (imitated; in %s)", t->id, im_all ? "every command buffer" : "command buffers begun with SIMULTANEOUS_USE");
}

static void im_end(vkb_srv_table *t)
{
    if (!im_barrier2_next[t->id]) return;
    im_barrier2_next[t->id] = NULL;
    pthread_mutex_lock(&im_lock);
    for (int s = 0; s < 256; s++)
        for (im_cb **pp = &im_cbs[s]; *pp;) {
            im_cb *c = *pp;
            if (c->table != t->id) {
                pp = &c->next;
                continue;
            }
            *pp = c->next;
            for (im_bar *b = c->bars, *n; b; b = n) n = b->next, free(b);
            free(c);
        }
    pthread_mutex_unlock(&im_lock);
    VKB_INFO("test: defer_barrier2: device %u: %llu barrier(s) read at a submit, %llu with arrays changed since their record", t->id,
             (unsigned long long)im_read[t->id], (unsigned long long)im_changed[t->id]);
}

/* ------------------------------------------------------------------ the barrier store */

#define BS_SLOTS 1024
#define BS_STRIPES 64
#define BS_BLOCK 4032u /* with the arena's header and malloc's, one 4 KiB allocation */

typedef struct bs_cb {
    VkCommandBuffer cb;
    uint32_t table;
    VkCommandPool pool; /* from its vkAllocateCommandBuffers (0: not seen) */
    vkb_arena arena;    /* what its replay decoded of its deferred commands (block BS_BLOCK) */
    struct bs_cb *next;
} bs_cb;

uint8_t vkb_bstore_mode[VKB_MAX_TABLES];
__thread VkCommandBuffer vkb_bstore_cb;
__thread vkb_arena *vkb_bstore_arena;
static __thread uint32_t bs_tid;

static pthread_mutex_t bs_locks[BS_STRIPES];
static pthread_once_t bs_once = PTHREAD_ONCE_INIT;
static bs_cb *bs_cbs[BS_SLOTS];
static PFN_vkAllocateCommandBuffers bs_alloc_next[VKB_MAX_TABLES];
static PFN_vkFreeCommandBuffers bs_free_next[VKB_MAX_TABLES];
static PFN_vkDestroyCommandPool bs_pool_next[VKB_MAX_TABLES];
static uint64_t bs_rec[VKB_MAX_TABLES], bs_failed[VKB_MAX_TABLES], bs_bytes[VKB_MAX_TABLES], bs_max[VKB_MAX_TABLES];

static void bs_init_locks(void)
{
    for (int i = 0; i < BS_STRIPES; i++) pthread_mutex_init(&bs_locks[i], NULL);
}

static uint32_t bs_slot(VkCommandBuffer cb, uint32_t table)
{
    uint64_t h = (uint64_t)(uintptr_t)cb ^ ((uint64_t)table << 48);
    h ^= h >> 29;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 32;
    return (uint32_t)(h & (BS_SLOTS - 1));
}

static pthread_mutex_t *bs_lock_of(uint32_t slot) { return &bs_locks[slot & (BS_STRIPES - 1)]; }

/* its slot's lock held */
static bs_cb *bs_find(uint32_t slot, VkCommandBuffer cb, uint32_t table, int make)
{
    bs_cb *c = bs_cbs[slot];
    while (c && (c->cb != cb || c->table != table)) c = c->next;
    if (!c && make && (c = calloc(1, sizeof(*c)))) {
        c->cb = cb;
        c->table = table;
        c->arena.block = BS_BLOCK;
        c->next = bs_cbs[slot];
        bs_cbs[slot] = c;
    }
    return c;
}

static void bs_free_rec(bs_cb *c)
{
    vkb_arena_free(&c->arena);
    free(c);
}

/* every record of the device (pool 0) or of one pool of it */
static void bs_drop_where(uint32_t table, VkCommandPool pool)
{
    for (uint32_t s = 0; s < BS_SLOTS; s++) {
        if (!__atomic_load_n(&bs_cbs[s], __ATOMIC_RELAXED)) continue;
        pthread_mutex_lock(bs_lock_of(s));
        for (bs_cb **pp = &bs_cbs[s]; *pp;) {
            bs_cb *c = *pp;
            if (c->table != table || (pool && c->pool != pool)) {
                pp = &c->next;
                continue;
            }
            *pp = c->next;
            bs_free_rec(c);
        }
        pthread_mutex_unlock(bs_lock_of(s));
    }
}

void vkb_bstore_begin(vkb_srv_table *t, VkCommandBuffer cb, const void *p, size_t n)
{
    vkb_bstore_cb = VK_NULL_HANDLE;
    vkb_bstore_arena = NULL;
    uint32_t id = t ? t->id : VKB_MAX_TABLES;
    if (id >= VKB_MAX_TABLES || !vkb_bstore_mode[id]) return;
    if (vkb_bstore_mode[id] == 1) {
        /* the stream's vkBeginCommandBuffer as its decoder reads it: the handle, present flag, count, the struct (its flags) */
        vkb_dec d;
        vkb_dec_init(&d, p, n, NULL, NULL, 0);
        (void)vkb_dec_u64(&d);
        if (!vkb_dec_u8(&d) || vkb_dec_u32(&d) != 1) return;
        VkCommandBufferBeginInfo bi;
        vkb_dec_raw_into(&d, &bi, sizeof(bi));
        if (d.err || !(bi.flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)) return;
    }
    vkb_bstore_cb = cb;
    bs_tid = id;
}

vkb_arena *vkb_bstore_take(void)
{
    if (vkb_bstore_arena) return vkb_bstore_arena;
    VkCommandBuffer cb = vkb_bstore_cb;
    if (!cb || cb != vkb_srv_replay_cb) return NULL;
    uint32_t id = bs_tid, s = bs_slot(cb, id);
    pthread_mutex_lock(bs_lock_of(s));
    bs_cb *r = bs_find(s, cb, id, 1);
    if (r) {
        /* a new recording: the driver let go of the last one's deferred commands at its begin (never pending then) */
        uint64_t last = r->arena.used_total;
        if (last > __atomic_load_n(&bs_max[id], __ATOMIC_RELAXED)) __atomic_store_n(&bs_max[id], last, __ATOMIC_RELAXED);
        vkb_arena_rewind(&r->arena);
    }
    pthread_mutex_unlock(bs_lock_of(s));
    if (!r) {
        __atomic_add_fetch(&bs_failed[id], 1, __ATOMIC_RELAXED);
        vkb_bstore_cb = VK_NULL_HANDLE; /* the connection's arena, as before */
        return NULL;
    }
    __atomic_add_fetch(&bs_rec[id], 1, __ATOMIC_RELAXED);
    return vkb_bstore_arena = &r->arena;
}

void *vkb_bstore_replay_alloc(VkCommandBuffer cb, size_t n)
{
    if (!cb || cb != vkb_bstore_cb) return NULL;
    vkb_arena *a = vkb_bstore_take();
    return a ? vkb_arena_alloc(a, n) : NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL bs_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
    uint32_t id = tid();
    VkResult r = bs_alloc_next[id](d, ai, out);
    if (r != VK_SUCCESS || !ai || !out) return r;
    for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
        uint32_t s = bs_slot(out[i], id);
        pthread_mutex_lock(bs_lock_of(s));
        bs_cb *c = bs_find(s, out[i], id, 1);
        if (c) {
            vkb_arena_free(&c->arena); /* a handle the driver gives out again: nothing of its old life is kept */
            c->arena.used_total = 0;
            c->pool = ai->commandPool;
        }
        pthread_mutex_unlock(bs_lock_of(s));
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL bs_FreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cbs)
{
    uint32_t id = tid();
    bs_free_next[id](d, p, n, cbs);
    for (uint32_t i = 0; cbs && i < n; i++) {
        if (!cbs[i]) continue;
        uint32_t s = bs_slot(cbs[i], id);
        pthread_mutex_lock(bs_lock_of(s));
        for (bs_cb **pp = &bs_cbs[s]; *pp; pp = &(*pp)->next)
            if ((*pp)->cb == cbs[i] && (*pp)->table == id) {
                bs_cb *c = *pp;
                *pp = c->next;
                bs_free_rec(c);
                break;
            }
        pthread_mutex_unlock(bs_lock_of(s));
    }
}

static VKAPI_ATTR void VKAPI_CALL bs_DestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a)
{
    uint32_t id = tid();
    bs_pool_next[id](d, p, a);
    if (p) bs_drop_where(id, p);
}

static void bs_install(vkb_srv_table *t)
{
    vkb_bstore_mode[t->id] = 0;
    const char *pin = vkb_srv_env("VKBRIDGE_BARRIER_PIN");
    if (pin && *pin)
        VKB_INFO("VKBRIDGE_BARRIER_PIN=%s means nothing any more: no barrier is copied; the replay decodes deferred barriers into their "
                 "command buffer's own storage (VKBRIDGE_BARRIER_STORE=0: the connection's arena, as before 2026-11-26)", pin);
    if (!t->dt.vkAllocateCommandBuffers || !t->dt.vkFreeCommandBuffers || !t->dt.vkDestroyCommandPool) return;
    const char *v = vkb_srv_env("VKBRIDGE_BARRIER_STORE");
    uint8_t mode;
    if (v && *v) mode = !strcmp(v, "all") ? 2 : strcmp(v, "0") ? 1 : 0;
    else if (im_barrier2_next[t->id]) mode = im_all ? 2 : 1; /* the imitation of Arm's driver: as on it */
    else {
        VkPhysicalDeviceProperties pp;
        memset(&pp, 0, sizeof(pp));
        if (t->real.vkGetPhysicalDeviceProperties) t->real.vkGetPhysicalDeviceProperties(t->physical, &pp);
        mode = vkb_driver_id(&t->real, t->physical, t->api_version) == VK_DRIVER_ID_ARM_PROPRIETARY && pp.vendorID == 0x13B5u;
    }
    if (!mode) {
        if (v && *v) VKB_INFO("barrier_store off on device %u (VKBRIDGE_BARRIER_STORE=0)", t->id);
        return;
    }
    pthread_once(&bs_once, bs_init_locks);
    bs_rec[t->id] = bs_failed[t->id] = bs_bytes[t->id] = bs_max[t->id] = 0;
#define BS_HOOK(field, fn, next)               \
    do {                                       \
        next[t->id] = t->dt.field;             \
        t->dt.field = t->real.field = fn;      \
    } while (0)
    BS_HOOK(vkAllocateCommandBuffers, bs_AllocateCommandBuffers, bs_alloc_next);
    BS_HOOK(vkFreeCommandBuffers, bs_FreeCommandBuffers, bs_free_next);
    BS_HOOK(vkDestroyCommandPool, bs_DestroyCommandPool, bs_pool_next);
#undef BS_HOOK
    vkb_bstore_mode[t->id] = mode;
}

static void bs_end(vkb_srv_table *t)
{
    uint32_t id = t->id;
    if (!vkb_bstore_mode[id]) return;
    uint8_t mode = vkb_bstore_mode[id];
    vkb_bstore_mode[id] = 0;
    /* what the records hold when the device goes */
    uint64_t held = 0, cbs = 0;
    for (uint32_t s = 0; s < BS_SLOTS; s++) {
        if (!__atomic_load_n(&bs_cbs[s], __ATOMIC_RELAXED)) continue;
        pthread_mutex_lock(bs_lock_of(s));
        for (bs_cb *c = bs_cbs[s]; c; c = c->next)
            if (c->table == id && c->arena.head) held += c->arena.used_total, cbs++;
        pthread_mutex_unlock(bs_lock_of(s));
    }
    bs_drop_where(id, VK_NULL_HANDLE);
    if (bs_rec[id] || bs_failed[id])
        VKB_INFO("barrier_store: device %u: %llu recording(s) decoded their deferred barriers / event dependencies into their command "
                 "buffer's own storage (%s; no copy), %llu not (out of memory: the connection's arena); at the end %llu command "
                 "buffer(s) held %.1f KB, the largest recording %.1f KB", id, (unsigned long long)bs_rec[id],
                 mode == 2 ? "every command buffer" : "command buffers begun with SIMULTANEOUS_USE", (unsigned long long)bs_failed[id],
                 (unsigned long long)cbs, held / 1024.0, bs_max[id] / 1024.0);
}

/* ------------------------------------------------------------------ the bench's driver (host only) */

static VKAPI_ATTR void VKAPI_CALL noop_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    (void)cb;
    (void)d;
}

static void noop_install(vkb_srv_table *t)
{
    const char *v = getenv("VKBRIDGE_TEST_NOOP_BARRIER2");
    if (!v || strcmp(v, "1") || !t->dt.vkCmdPipelineBarrier2) return;
    t->dt.vkCmdPipelineBarrier2 = t->real.vkCmdPipelineBarrier2 = noop_CmdPipelineBarrier2;
    VKB_WARN("VKBRIDGE_TEST_NOOP_BARRIER2: device %u: the driver's vkCmdPipelineBarrier2 does nothing (host bench)", t->id);
}

/* ------------------------------------------------------------------ install */

void vkb_barrierpin_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    noop_install(t); /* the very bottom (host bench only) */
    im_install(t); /* nearest the driver */
    bs_install(t); /* the command buffers' own storage for the replay (after the imitation: it turns on with it) */
}

void vkb_barrierpin_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    bs_end(t);
    im_end(t);
}
