/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * Per-queue locks. Vulkan wants every use of a VkQueue externally synchronized; the bridge gets
 * that today from the protocol's one ordered stream per process, which also makes every queue
 * wait for every other queue's work and the WSI present submit wait for DXVK's. Any relaxation of
 * that ordering needs the queue's own lock first. Installed beneath every layer, so the layers'
 * own submits (polygon edges, BC transcodes, the hang detector's fences) take it too. Submit,
 * Submit2, WaitIdle and BindSparse.
 *
 * A driver may block inside vkQueueSubmit (RADV, on a binary semaphore whose signalling batch is
 * itself held: FIX-ml5n32), and a lock held across that block would also stop the submit that
 * releases it. Two rules keep the lock from ever making a hang of its own:
 *   - vkQueueWaitIdle is not waited out under the lock: an empty submit with a fence takes it,
 *     the wait on that fence does not;
 *   - a submit that cannot get its queue's lock in 2 s goes ahead without it (logged once, with
 *     what holds it and for how long), as it did before the lock existed.
 * One lock per (device, queue), freed with the device: a long-lived server sees hundreds of
 * devices (one per game start), and a lock shared by all queues past a fixed count would have
 * let one game's blocked submit hold up another's.
 *
 * VKBRIDGE_BC_SPLIT_SUBMIT=1 (vkb_srv_env, read at the device's creation; default off): a batch holding a command buffer the
 * bridge recorded its BC converter dispatches into (server_emu_bcn.c, at the app's vkCmdCopyBufferToImage) and more command
 * buffers after the last such one reaches the driver as two submits on the same queue, under the queue's lock: part 1 = the
 * command buffers up to and including the last converter-carrying one, no signals, no fence; part 2 = the rest with all the
 * batch's signals; the call's fence on its last driver submit. Every layer above sees the one submit it made. Overwatch on a
 * Mali-G720 lost the GPU in ~18 % of its Practice Range loads, the first unfinished submission each time one such batch (the
 * game's upload command buffer with the conversions in it, then its frame) with no waits: the split puts a submission boundary
 * between the converters' compute jobs and the frame's work. Only batches with no wait semaphores are split: part 2 runs after
 * part 1 in submission order, but a wait would hold only part 1 (a binary semaphore is waited once), so a batch that waits is
 * left whole (counted), as is one whose pNext chain holds anything but VkTimelineSemaphoreSubmitInfo (vkQueueSubmit) / anything
 * (vkQueueSubmit2). Other batches of the call and their order are unchanged. Proof line (once per 10 s at most, and at the
 * device's end): 'BC split submit: N submission(s) split so far (switch VKBRIDGE_BC_SPLIT_SUBMIT=1)'.
 */
#include "vkb_server.h"
#include "server_emu.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define QL_GIVE_UP_S 2

typedef struct ql_slot {
    uint32_t table;
    VkQueue q;
    pthread_mutex_t m;
    const char *what;        /* what holds it (atomic) */
    uint64_t since_ns;
    struct ql_slot *next;
} ql_slot;

static ql_slot *ql_head;
static pthread_mutex_t ql_lock = PTHREAD_MUTEX_INITIALIZER;

static PFN_vkQueueSubmit next_submit[VKB_MAX_TABLES];
static PFN_vkQueueSubmit2 next_submit2[VKB_MAX_TABLES];
static PFN_vkQueueWaitIdle next_idle[VKB_MAX_TABLES];
static PFN_vkQueueBindSparse next_sparse[VKB_MAX_TABLES];
static uint8_t split_on[VKB_MAX_TABLES];

static uint64_t ql_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* A device has a handful of queues: a list is enough. Slots live until their device is destroyed. */
static ql_slot *ql_of(uint32_t table, VkQueue q)
{
    pthread_mutex_lock(&ql_lock);
    ql_slot *s = ql_head;
    while (s && (s->table != table || s->q != q)) s = s->next;
    if (!s && (s = calloc(1, sizeof(*s)))) {
        s->table = table;
        s->q = q;
        pthread_mutex_init(&s->m, NULL);
        s->next = ql_head;
        ql_head = s;
    }
    pthread_mutex_unlock(&ql_lock);
    return s;
}

/* 1 when locked, 0 when given up on (the call goes ahead without the lock). */
static int ql_take(ql_slot *s, const char *what)
{
    if (!s) return 0;
    if (pthread_mutex_trylock(&s->m) != 0) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += QL_GIVE_UP_S;
        int e;
        while ((e = pthread_mutex_timedlock(&s->m, &until)) == EINTR) {}
        if (e) {
            static int told;
            const char *holder = __atomic_load_n(&s->what, __ATOMIC_ACQUIRE);
            uint64_t since = __atomic_load_n(&s->since_ns, __ATOMIC_RELAXED);
            if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
                VKB_WARN("queue lock: a %s waited %d s for its queue (held by a %s for %.1f s, blocked in the driver); going ahead "
                         "without the lock (logged once)",
                         what, QL_GIVE_UP_S, holder ? holder : "?", since ? (ql_now() - since) / 1e9 : 0.0);
            return 0;
        }
    }
    __atomic_store_n(&s->since_ns, ql_now(), __ATOMIC_RELAXED);
    __atomic_store_n(&s->what, what, __ATOMIC_RELEASE);
    return 1;
}

static void ql_give(ql_slot *s, int locked)
{
    if (!locked) return;
    __atomic_store_n(&s->what, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s->since_ns, 0, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&s->m);
}

/* ------------------------------------------------------------------ VKBRIDGE_BC_SPLIT_SUBMIT */

static uint64_t split_n, split_whole_waits, split_whole_chain, split_last_ns;
static uint32_t split_told;

static void split_proof(void)
{
    VKB_INFO("BC split submit: %llu submission(s) split so far (switch VKBRIDGE_BC_SPLIT_SUBMIT=1)",
             (unsigned long long)__atomic_load_n(&split_n, __ATOMIC_RELAXED));
}

/* after a call with `splits` batches split: counted, the proof line at most once per 10 s, the first calls described */
static void split_note(const char *call, uint32_t n, uint32_t splits, uint32_t first, uint32_t at, uint32_t of)
{
    __atomic_add_fetch(&split_n, splits, __ATOMIC_RELAXED);
    if (__atomic_fetch_add(&split_told, 1, __ATOMIC_RELAXED) < 8)
        VKB_INFO("BC split submit: %s of %u batch(es) went to the driver as %u submits (batch %u split after command buffer %u of %u: the "
                 "bridge's BC conversions in it%s)",
                 call, n, splits + 1, first, at + 1, of, splits > 1 ? "; more batches split" : "");
    uint64_t now = ql_now(), last = __atomic_load_n(&split_last_ns, __ATOMIC_RELAXED);
    if ((!last || now - last >= 10000000000ull) && __atomic_compare_exchange_n(&split_last_ns, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        split_proof();
}

/* the last command buffer of the batch with the bridge's conversions in it, or -1 */
static int split_last_conv(vkb_emu_device *e, uint32_t ncb, const VkCommandBuffer *cbs, const VkCommandBufferSubmitInfo *cbi)
{
    int last = -1;
    for (uint32_t k = 0; k < ncb; k++)
        if (vkb_emu_bcn_cb_converts(e, cbs ? cbs[k] : cbi[k].commandBuffer)) last = (int)k;
    return last;
}

/* pNext of a vkQueueSubmit batch that part 2 can keep whole: nothing, or only timeline values (part 2 has the batch's signals and
 * no waits, as the batch) */
static int split_chain_ok(const void *pnext)
{
    for (const VkBaseInStructure *b = pnext; b; b = b->pNext)
        if (b->sType != VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) return 0;
    return 1;
}

/* Called under the queue's lock. ends[]: where each driver submit's batches end in out[]. */
static VkResult split_submit(vkb_srv_table *t, PFN_vkQueueSubmit next, VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    vkb_emu_device *e = t->emu;
    if (!e || !n || !si) return next(q, n, si, f);
    int cut1 = -1;
    uint32_t splits = 0, first = 0, of = 0;
    for (uint32_t i = 0; i < n; i++) {
        int k = split_last_conv(e, si[i].commandBufferCount, si[i].pCommandBuffers, NULL);
        if (k < 0 || (uint32_t)k + 1 >= si[i].commandBufferCount) continue;
        if (si[i].waitSemaphoreCount) { __atomic_add_fetch(&split_whole_waits, 1, __ATOMIC_RELAXED); continue; }
        if (!split_chain_ok(si[i].pNext)) { __atomic_add_fetch(&split_whole_chain, 1, __ATOMIC_RELAXED); continue; }
        if (!splits++) first = i, cut1 = k, of = si[i].commandBufferCount;
    }
    if (!splits) return next(q, n, si, f);
    VkSubmitInfo *out = malloc((n + splits) * sizeof(*out));
    uint32_t *ends = malloc((splits + 1) * sizeof(*ends));
    if (!out || !ends) {
        free(out), free(ends);
        return next(q, n, si, f);
    }
    uint32_t m = 0, nb = 0;
    for (uint32_t i = 0; i < n; i++) {
        int k = split_last_conv(e, si[i].commandBufferCount, si[i].pCommandBuffers, NULL);
        if (k < 0 || (uint32_t)k + 1 >= si[i].commandBufferCount || si[i].waitSemaphoreCount || !split_chain_ok(si[i].pNext)) {
            out[m++] = si[i];
            continue;
        }
        VkSubmitInfo a = si[i], b = si[i];
        a.pNext = NULL; /* no waits and no signals: no timeline values */
        a.commandBufferCount = (uint32_t)k + 1;
        a.signalSemaphoreCount = 0, a.pSignalSemaphores = NULL;
        out[m++] = a;
        ends[nb++] = m;
        b.pCommandBuffers += k + 1;
        b.commandBufferCount -= (uint32_t)k + 1;
        out[m++] = b;
    }
    ends[nb++] = m;
    VkResult r = VK_SUCCESS;
    for (uint32_t j = 0, from = 0; j < nb && r == VK_SUCCESS; from = ends[j++])
        r = next(q, ends[j] - from, out + from, j + 1 == nb ? f : VK_NULL_HANDLE);
    free(out), free(ends);
    split_note("vkQueueSubmit", n, splits, first, (uint32_t)cut1, of);
    return r;
}

static VkResult split_submit2(vkb_srv_table *t, PFN_vkQueueSubmit2 next, VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    vkb_emu_device *e = t->emu;
    if (!e || !n || !si) return next(q, n, si, f);
    int cut1 = -1;
    uint32_t splits = 0, first = 0, of = 0;
    for (uint32_t i = 0; i < n; i++) {
        int k = split_last_conv(e, si[i].commandBufferInfoCount, NULL, si[i].pCommandBufferInfos);
        if (k < 0 || (uint32_t)k + 1 >= si[i].commandBufferInfoCount) continue;
        if (si[i].waitSemaphoreInfoCount) { __atomic_add_fetch(&split_whole_waits, 1, __ATOMIC_RELAXED); continue; }
        if (si[i].pNext) { __atomic_add_fetch(&split_whole_chain, 1, __ATOMIC_RELAXED); continue; }
        if (!splits++) first = i, cut1 = k, of = si[i].commandBufferInfoCount;
    }
    if (!splits) return next(q, n, si, f);
    VkSubmitInfo2 *out = malloc((n + splits) * sizeof(*out));
    uint32_t *ends = malloc((splits + 1) * sizeof(*ends));
    if (!out || !ends) {
        free(out), free(ends);
        return next(q, n, si, f);
    }
    uint32_t m = 0, nb = 0;
    for (uint32_t i = 0; i < n; i++) {
        int k = split_last_conv(e, si[i].commandBufferInfoCount, NULL, si[i].pCommandBufferInfos);
        if (k < 0 || (uint32_t)k + 1 >= si[i].commandBufferInfoCount || si[i].waitSemaphoreInfoCount || si[i].pNext) {
            out[m++] = si[i];
            continue;
        }
        VkSubmitInfo2 a = si[i], b = si[i];
        a.commandBufferInfoCount = (uint32_t)k + 1;
        a.signalSemaphoreInfoCount = 0, a.pSignalSemaphoreInfos = NULL;
        out[m++] = a;
        ends[nb++] = m;
        b.pCommandBufferInfos += k + 1;
        b.commandBufferInfoCount -= (uint32_t)k + 1;
        out[m++] = b;
    }
    ends[nb++] = m;
    VkResult r = VK_SUCCESS;
    for (uint32_t j = 0, from = 0; j < nb && r == VK_SUCCESS; from = ends[j++])
        r = next(q, ends[j] - from, out + from, j + 1 == nb ? f : VK_NULL_HANDLE);
    free(out), free(ends);
    split_note("vkQueueSubmit2", n, splits, first, (uint32_t)cut1, of);
    return r;
}

/* ------------------------------------------------------------------ the locked calls */

static VKAPI_ATTR VkResult VKAPI_CALL ql_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    vkb_srv_table *t = vkb_srv_current_table();
    PFN_vkQueueSubmit next = t ? next_submit[t->id] : NULL;
    if (!next) return VK_ERROR_DEVICE_LOST;
    ql_slot *s = ql_of(t->id, q);
    int locked = ql_take(s, "vkQueueSubmit");
    VkResult r = split_on[t->id] ? split_submit(t, next, q, n, si, f) : next(q, n, si, f);
    ql_give(s, locked);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ql_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    vkb_srv_table *t = vkb_srv_current_table();
    PFN_vkQueueSubmit2 next = t ? next_submit2[t->id] : NULL;
    if (!next) return VK_ERROR_DEVICE_LOST;
    ql_slot *s = ql_of(t->id, q);
    int locked = ql_take(s, "vkQueueSubmit2");
    VkResult r = split_on[t->id] ? split_submit2(t, next, q, n, si, f) : next(q, n, si, f);
    ql_give(s, locked);
    return r;
}

/* Not waited out under the lock: the work being waited for may need a later submit on this queue
 * (a semaphore another thread signals), which would then never get the lock. An empty submit
 * with a fence, under the lock, then the wait on the fence: the same "everything submitted
 * before is done". The driver's own call where no fence can be made. */
static VKAPI_ATTR VkResult VKAPI_CALL ql_QueueWaitIdle(VkQueue q)
{
    vkb_srv_table *t = vkb_srv_current_table();
    PFN_vkQueueWaitIdle next = t ? next_idle[t->id] : NULL;
    PFN_vkQueueSubmit submit = t ? next_submit[t->id] : NULL;
    if (!next) return VK_ERROR_DEVICE_LOST;
    ql_slot *s = ql_of(t->id, q);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f = VK_NULL_HANDLE;
    if (!submit || !t->real.vkCreateFence || !t->dt.vkWaitForFences || t->real.vkCreateFence(t->device, &fci, NULL, &f) != VK_SUCCESS) {
        int locked = ql_take(s, "vkQueueWaitIdle");
        VkResult r = next(q);
        ql_give(s, locked);
        return r;
    }
    int locked = ql_take(s, "vkQueueWaitIdle's submit");
    VkResult r = submit(q, 0, NULL, f);
    ql_give(s, locked);
    /* through every layer: the Mali drivers' failed waits are retried there (server_wait.c) */
    if (r == VK_SUCCESS) r = t->dt.vkWaitForFences(t->device, 1, &f, VK_TRUE, UINT64_MAX);
    t->real.vkDestroyFence(t->device, f, NULL);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ql_QueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo *bi, VkFence f)
{
    vkb_srv_table *t = vkb_srv_current_table();
    PFN_vkQueueBindSparse next = t ? next_sparse[t->id] : NULL;
    if (!next) return VK_ERROR_DEVICE_LOST;
    ql_slot *s = ql_of(t->id, q);
    int locked = ql_take(s, "vkQueueBindSparse");
    VkResult r = next(q, n, bi, f);
    ql_give(s, locked);
    return r;
}

void vkb_qlock_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || t->dt.vkQueueSubmit != t->real.vkQueueSubmit) return;
    next_submit[t->id] = t->dt.vkQueueSubmit;
    next_submit2[t->id] = t->dt.vkQueueSubmit2;
    next_idle[t->id] = t->dt.vkQueueWaitIdle;
    next_sparse[t->id] = t->dt.vkQueueBindSparse;
    const char *sp = vkb_srv_env("VKBRIDGE_BC_SPLIT_SUBMIT");
    split_on[t->id] = sp && *sp && strcmp(sp, "0");
    if (split_on[t->id])
        VKB_INFO("BC split submit: on for device %u (switch VKBRIDGE_BC_SPLIT_SUBMIT=1): a batch with the bridge's BC conversions in a "
                 "command buffer and more after it reaches the driver as two submits", t->id);
    /* t->real too: the layers that sit on the driver calls (the hang detector) build on it */
    if (t->dt.vkQueueSubmit) t->dt.vkQueueSubmit = t->real.vkQueueSubmit = ql_QueueSubmit;
    if (t->dt.vkQueueSubmit2) t->dt.vkQueueSubmit2 = t->real.vkQueueSubmit2 = ql_QueueSubmit2;
    if (t->dt.vkQueueWaitIdle) t->dt.vkQueueWaitIdle = t->real.vkQueueWaitIdle = ql_QueueWaitIdle;
    if (t->dt.vkQueueBindSparse) t->dt.vkQueueBindSparse = t->real.vkQueueBindSparse = ql_QueueBindSparse;
}

/* After the device's last submit (its queues are idle): its locks go. */
void vkb_qlock_device_destroy(vkb_srv_table *t)
{
    if (!t) return;
    if (t->id < VKB_MAX_TABLES && split_on[t->id]) {
        split_on[t->id] = 0;
        split_proof();
        uint64_t w = __atomic_load_n(&split_whole_waits, __ATOMIC_RELAXED), c = __atomic_load_n(&split_whole_chain, __ATOMIC_RELAXED);
        if (w || c)
            VKB_INFO("BC split submit: left whole so far: %llu batch(es) with the bridge's BC conversions that wait on semaphores, %llu with "
                     "a pNext chain", (unsigned long long)w, (unsigned long long)c);
    }
    pthread_mutex_lock(&ql_lock);
    for (ql_slot **pp = &ql_head; *pp;) {
        ql_slot *s = *pp;
        if (s->table == t->id) {
            *pp = s->next;
            pthread_mutex_destroy(&s->m);
            free(s);
        } else {
            pp = &s->next;
        }
    }
    pthread_mutex_unlock(&ql_lock);
}
