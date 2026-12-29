/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * How a client uses its recorded command buffers (VKBRIDGE_CBREUSE: 1 = log only; unset or 0 = off, the default: its lock on every begin / end / submit is not for every player). Log only: nothing
 * the client or the driver sees changes.
 *
 * Why (, 12-10): on Arm's driver the render-pass state of a recording (vkCmdBeginRendering, ~0.42-0.48 GB of Elden
 * Ring's server heap on a G720) lives until the command buffer is reset, freed or begun again. Giving that memory back early
 * (drop the driver's recording once its submit is done, replay it again only if the client submits it again) pays only if
 * recordings are rarely submitted twice and many sit recorded long after their last submit. This layer counts exactly that,
 * at the client's command buffers (above server_cbpool.c's lending, so the client's own handles):
 *   - every primary recording, when it ends (a new begin, a reset of it or its pool, a free, its pool destroyed, the device
 *     end), by how many times it was submitted: 0, 1, 2-3, 4 or more;
 *   - resubmits = submits of a recording after its first; the ONE_TIME_SUBMIT / SIMULTANEOUS_USE begins;
 *   - now: recordings that ended and are still alive, by the time since their last submit (never, < 1 s, 1-10 s, > 10 s).
 * One "cbreuse:" line every 10 s while recordings end (from the submit path), and one "cbreuse, device N (device end):" line
 * with the totals. Secondaries are counted apart (they are never submitted themselves).
 * Cost: one hash lookup per begin/end/submit of a command buffer, under one lock.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct cr_pool cr_pool;
typedef struct cr_cb {
    VkCommandBuffer cb;
    cr_pool *p;
    struct cr_cb *hnext, *pnext;
    int secondary;
    int state;          /* 0 initial, 1 recording, 2 ended (a recording alive) */
    uint32_t submits;   /* of the current recording */
    uint64_t last_submit_ns;
} cr_cb;
struct cr_pool {
    VkCommandPool h;
    struct cr_dev *d;
    cr_pool *hnext;
    cr_cb *cbs;
};
typedef struct cr_dev {
    vkb_srv_table *t;
    struct cr_dev *next;
    uint64_t ended[4];      /* primary recordings ended by submits: 0, 1, 2-3, 4+ */
    uint64_t sec_ended, resubmits, submits, one_time, simultaneous, begins;
    PFN_vkCreateCommandPool create_pool;
    PFN_vkDestroyCommandPool destroy_pool;
    PFN_vkResetCommandPool reset_pool;
    PFN_vkAllocateCommandBuffers alloc_cbs;
    PFN_vkFreeCommandBuffers free_cbs;
    PFN_vkResetCommandBuffer reset_cb;
    PFN_vkBeginCommandBuffer begin_cb;
    PFN_vkEndCommandBuffer end_cb;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkGetDeviceQueue get_queue;
    PFN_vkGetDeviceQueue2 get_queue2;
} cr_dev;

#define CR_POOL_B 1024u
#define CR_CB_B 8192u
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static cr_pool *g_pools[CR_POOL_B];
static cr_cb *g_cbs[CR_CB_B];
static cr_dev *g_devs;
static cr_dev g_first; /* a call on a handle never noted still reaches a driver */
static int g_have_first;
static int g_mode = -1;
static uint64_t g_last_line_ns;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static unsigned hb(uint64_t v, unsigned n) { return (unsigned)((v * 0x9E3779B97F4A7C15ull) >> 40) & (n - 1); }

static cr_pool *pool_find(VkCommandPool h)
{
    for (cr_pool *p = g_pools[hb((uint64_t)(uintptr_t)h, CR_POOL_B)]; p; p = p->hnext)
        if (p->h == h) return p;
    return NULL;
}
static cr_cb *cb_find(VkCommandBuffer cb)
{
    for (cr_cb *c = g_cbs[hb((uint64_t)(uintptr_t)cb, CR_CB_B)]; c; c = c->hnext)
        if (c->cb == cb) return c;
    return NULL;
}
static cr_dev *dev_of_device(VkDevice dv)
{
    cr_dev *d = g_devs;
    while (d && d->t->device != dv) d = d->next;
    return d;
}
/* queues -> their device (an empty submit, or one with no command buffer noted, still goes to its own device's next layer) */
#define CR_Q_MAX 64
static VkQueue g_qh[CR_Q_MAX];
static cr_dev *g_qd[CR_Q_MAX];
static unsigned g_qn;
static cr_dev *queue_dev(VkQueue q)
{
    for (unsigned i = 0; i < g_qn; i++)
        if (g_qh[i] == q) return g_qd[i];
    return NULL;
}
static void queue_note(VkQueue q, cr_dev *d)
{
    if (!q || queue_dev(q)) return;
    if (g_qn < CR_Q_MAX) g_qh[g_qn] = q, g_qd[g_qn] = d, g_qn++;
}

/* a recording's end of life: counted once */
static void retire(cr_cb *c)
{
    if (c->state == 2 || c->state == 1) {
        cr_dev *d = c->p->d;
        if (c->secondary) d->sec_ended++;
        else if (c->state == 2) d->ended[c->submits == 0 ? 0 : c->submits == 1 ? 1 : c->submits <= 3 ? 2 : 3]++;
    }
    c->state = 0;
    c->submits = 0;
    c->last_submit_ns = 0;
}
static void cb_unlink(cr_cb *c)
{
    retire(c);
    cr_cb **pp = &g_cbs[hb((uint64_t)(uintptr_t)c->cb, CR_CB_B)];
    while (*pp && *pp != c) pp = &(*pp)->hnext;
    if (*pp) *pp = c->hnext;
    cr_cb **lp = &c->p->cbs;
    while (*lp && *lp != c) lp = &(*lp)->pnext;
    if (*lp) *lp = c->pnext;
    free(c);
}
static void pool_unlink(cr_pool *p)
{
    while (p->cbs) cb_unlink(p->cbs);
    cr_pool **pp = &g_pools[hb((uint64_t)(uintptr_t)p->h, CR_POOL_B)];
    while (*pp && *pp != p) pp = &(*pp)->hnext;
    if (*pp) *pp = p->hnext;
    free(p);
}

static void line(cr_dev *d, const char *tag)
{
    uint64_t now = now_ns(), live[4] = {0, 0, 0, 0};
    for (unsigned b = 0; b < CR_CB_B; b++)
        for (cr_cb *c = g_cbs[b]; c; c = c->hnext) {
            if (c->p->d != d || c->secondary || c->state != 2) continue;
            uint64_t age = c->last_submit_ns ? now - c->last_submit_ns : 0;
            live[!c->last_submit_ns ? 0 : age < 1000000000ull ? 1 : age < 10000000000ull ? 2 : 3]++;
        }
    uint64_t ended = d->ended[0] + d->ended[1] + d->ended[2] + d->ended[3];
    VKB_INFO("cbreuse, device %u%s: primary recordings ended %llu by submits 0: %llu, 1: %llu, 2-3: %llu, 4+: %llu; resubmits %llu of %llu "
             "submits; begins %llu (ONE_TIME_SUBMIT %llu, SIMULTANEOUS_USE %llu); secondaries ended %llu | recorded and alive now: "
             "never submitted %llu, last submit < 1 s %llu, 1-10 s %llu, > 10 s %llu (VKBRIDGE_CBREUSE=1; off by default)",
             d->t ? d->t->id : 0u, tag ? tag : "", (unsigned long long)ended,
             (unsigned long long)d->ended[0], (unsigned long long)d->ended[1], (unsigned long long)d->ended[2],
             (unsigned long long)d->ended[3], (unsigned long long)d->resubmits, (unsigned long long)d->submits,
             (unsigned long long)d->begins, (unsigned long long)d->one_time, (unsigned long long)d->simultaneous,
             (unsigned long long)d->sec_ended, (unsigned long long)live[0], (unsigned long long)live[1], (unsigned long long)live[2],
             (unsigned long long)live[3]);
}

static VKAPI_ATTR VkResult VKAPI_CALL cr_CreateCommandPool(VkDevice dv, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a,
                                                           VkCommandPool *out)
{
    pthread_mutex_lock(&g_lock);
    cr_dev *d = dev_of_device(dv);
    PFN_vkCreateCommandPool next = d ? d->create_pool : g_first.create_pool;
    pthread_mutex_unlock(&g_lock);
    VkResult r = next(dv, ci, a, out);
    if (r == VK_SUCCESS && d) {
        cr_pool *p = calloc(1, sizeof(*p));
        if (p) {
            p->h = *out, p->d = d;
            pthread_mutex_lock(&g_lock);
            unsigned b = hb((uint64_t)(uintptr_t)p->h, CR_POOL_B);
            p->hnext = g_pools[b], g_pools[b] = p;
            pthread_mutex_unlock(&g_lock);
        }
    }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL cr_DestroyCommandPool(VkDevice dv, VkCommandPool h, const VkAllocationCallbacks *a)
{
    pthread_mutex_lock(&g_lock);
    cr_pool *p = h ? pool_find(h) : NULL;
    PFN_vkDestroyCommandPool next = p ? p->d->destroy_pool : g_first.destroy_pool;
    if (p) pool_unlink(p);
    pthread_mutex_unlock(&g_lock);
    next(dv, h, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL cr_ResetCommandPool(VkDevice dv, VkCommandPool h, VkCommandPoolResetFlags f)
{
    pthread_mutex_lock(&g_lock);
    cr_pool *p = pool_find(h);
    PFN_vkResetCommandPool next = p ? p->d->reset_pool : g_first.reset_pool;
    if (p)
        for (cr_cb *c = p->cbs; c; c = c->pnext) retire(c);
    pthread_mutex_unlock(&g_lock);
    return next(dv, h, f);
}
static VKAPI_ATTR VkResult VKAPI_CALL cr_AllocateCommandBuffers(VkDevice dv, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
    pthread_mutex_lock(&g_lock);
    cr_pool *p = pool_find(ai->commandPool);
    PFN_vkAllocateCommandBuffers next = p ? p->d->alloc_cbs : g_first.alloc_cbs;
    pthread_mutex_unlock(&g_lock);
    VkResult r = next(dv, ai, out);
    if (r != VK_SUCCESS || !p) return r;
    pthread_mutex_lock(&g_lock);
    if (pool_find(ai->commandPool) == p)
        for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
            cr_cb *c = calloc(1, sizeof(*c));
            if (!c) break;
            c->cb = out[i], c->p = p, c->secondary = ai->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
            unsigned b = hb((uint64_t)(uintptr_t)c->cb, CR_CB_B);
            c->hnext = g_cbs[b], g_cbs[b] = c;
            c->pnext = p->cbs, p->cbs = c;
        }
    pthread_mutex_unlock(&g_lock);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL cr_FreeCommandBuffers(VkDevice dv, VkCommandPool h, uint32_t n, const VkCommandBuffer *cbs)
{
    pthread_mutex_lock(&g_lock);
    cr_pool *p = pool_find(h);
    PFN_vkFreeCommandBuffers next = p ? p->d->free_cbs : g_first.free_cbs;
    for (uint32_t i = 0; p && i < n; i++) {
        cr_cb *c = cbs[i] ? cb_find(cbs[i]) : NULL;
        if (c) cb_unlink(c);
    }
    pthread_mutex_unlock(&g_lock);
    next(dv, h, n, cbs);
}
static VKAPI_ATTR VkResult VKAPI_CALL cr_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    pthread_mutex_lock(&g_lock);
    cr_cb *c = cb_find(cb);
    PFN_vkResetCommandBuffer next = c ? c->p->d->reset_cb : g_first.reset_cb;
    if (c) retire(c);
    pthread_mutex_unlock(&g_lock);
    return next(cb, f);
}
static VKAPI_ATTR VkResult VKAPI_CALL cr_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    pthread_mutex_lock(&g_lock);
    cr_cb *c = cb_find(cb);
    PFN_vkBeginCommandBuffer next = c ? c->p->d->begin_cb : g_first.begin_cb;
    if (c) {
        retire(c); /* a begin resets a recording implicitly */
        c->state = 1;
        cr_dev *d = c->p->d;
        if (!c->secondary) {
            d->begins++;
            if (bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)) d->one_time++;
            if (bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)) d->simultaneous++;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return next(cb, bi);
}
static VKAPI_ATTR VkResult VKAPI_CALL cr_EndCommandBuffer(VkCommandBuffer cb)
{
    pthread_mutex_lock(&g_lock);
    cr_cb *c = cb_find(cb);
    PFN_vkEndCommandBuffer next = c ? c->p->d->end_cb : g_first.end_cb;
    pthread_mutex_unlock(&g_lock);
    VkResult r = next(cb);
    if (c) {
        pthread_mutex_lock(&g_lock);
        if (cb_find(cb) == c && c->state == 1) c->state = r == VK_SUCCESS ? 2 : 0, c->submits = 0, c->last_submit_ns = 0;
        pthread_mutex_unlock(&g_lock);
    }
    return r;
}

/* under g_lock: a submit of one client command buffer */
static cr_dev *submitted(VkCommandBuffer cb, uint64_t now)
{
    cr_cb *c = cb ? cb_find(cb) : NULL;
    if (!c || c->secondary) return NULL;
    cr_dev *d = c->p->d;
    d->submits++;
    if (c->submits++) d->resubmits++;
    c->last_submit_ns = now;
    return d;
}
static void maybe_line(cr_dev *d, uint64_t now)
{
    if (!d || now - g_last_line_ns < 10000000000ull) return;
    g_last_line_ns = now;
    line(d, NULL);
}
static cr_dev *dev_of_queue_call(VkQueue q)
{
    cr_dev *d = queue_dev(q);
    return d ? d : g_have_first ? &g_first : NULL;
}
static VKAPI_ATTR void VKAPI_CALL cr_GetDeviceQueue(VkDevice dv, uint32_t fam, uint32_t idx, VkQueue *q)
{
    pthread_mutex_lock(&g_lock);
    cr_dev *d = dev_of_device(dv);
    PFN_vkGetDeviceQueue next = d ? d->get_queue : g_first.get_queue;
    pthread_mutex_unlock(&g_lock);
    next(dv, fam, idx, q);
    if (d && q) {
        pthread_mutex_lock(&g_lock);
        queue_note(*q, d);
        pthread_mutex_unlock(&g_lock);
    }
}
static VKAPI_ATTR void VKAPI_CALL cr_GetDeviceQueue2(VkDevice dv, const VkDeviceQueueInfo2 *qi, VkQueue *q)
{
    pthread_mutex_lock(&g_lock);
    cr_dev *d = dev_of_device(dv);
    PFN_vkGetDeviceQueue2 next = d ? d->get_queue2 : g_first.get_queue2;
    pthread_mutex_unlock(&g_lock);
    next(dv, qi, q);
    if (d && q) {
        pthread_mutex_lock(&g_lock);
        queue_note(*q, d);
        pthread_mutex_unlock(&g_lock);
    }
}
static VKAPI_ATTR VkResult VKAPI_CALL cr_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence fence)
{
    uint64_t now = now_ns();
    cr_dev *d = NULL;
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t k = 0; k < si[i].commandBufferCount; k++) {
            cr_dev *x = submitted(si[i].pCommandBuffers[k], now);
            if (x) d = x;
        }
    cr_dev *x = dev_of_queue_call(q);
    PFN_vkQueueSubmit next = x ? x->submit : d ? d->submit : NULL;
    maybe_line(d, now);
    pthread_mutex_unlock(&g_lock);
    return next(q, n, si, fence);
}
static VKAPI_ATTR VkResult VKAPI_CALL cr_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence fence)
{
    uint64_t now = now_ns();
    cr_dev *d = NULL;
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t k = 0; k < si[i].commandBufferInfoCount; k++) {
            cr_dev *x = submitted(si[i].pCommandBufferInfos[k].commandBuffer, now);
            if (x) d = x;
        }
    cr_dev *x = dev_of_queue_call(q);
    PFN_vkQueueSubmit2 next = x ? x->submit2 : d ? d->submit2 : NULL;
    maybe_line(d, now);
    pthread_mutex_unlock(&g_lock);
    return next(q, n, si, fence);
}

void vkb_cbreuse_device_init(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lock);
    if (g_mode < 0) {
        const char *v = vkb_srv_env_global("VKBRIDGE_CBREUSE");
        g_mode = v && !strcmp(v, "1"); /* off by default */
    }
    pthread_mutex_unlock(&g_lock);
    vkb_dispatch *r = &t->real;
    if (!g_mode || !r->vkCreateCommandPool || !r->vkDestroyCommandPool || !r->vkResetCommandPool || !r->vkAllocateCommandBuffers ||
        !r->vkFreeCommandBuffers || !r->vkResetCommandBuffer || !r->vkBeginCommandBuffer || !r->vkEndCommandBuffer || !r->vkQueueSubmit)
        return;
    cr_dev *x = calloc(1, sizeof(*x));
    if (!x) return;
    x->t = t;
#define SW(field, saved, fn) \
    do {                     \
        x->saved = r->field; \
        r->field = fn;       \
    } while (0)
    SW(vkCreateCommandPool, create_pool, cr_CreateCommandPool);
    SW(vkDestroyCommandPool, destroy_pool, cr_DestroyCommandPool);
    SW(vkResetCommandPool, reset_pool, cr_ResetCommandPool);
    SW(vkAllocateCommandBuffers, alloc_cbs, cr_AllocateCommandBuffers);
    SW(vkFreeCommandBuffers, free_cbs, cr_FreeCommandBuffers);
    SW(vkResetCommandBuffer, reset_cb, cr_ResetCommandBuffer);
    SW(vkBeginCommandBuffer, begin_cb, cr_BeginCommandBuffer);
    SW(vkEndCommandBuffer, end_cb, cr_EndCommandBuffer);
    SW(vkQueueSubmit, submit, cr_QueueSubmit);
    if (r->vkQueueSubmit2) SW(vkQueueSubmit2, submit2, cr_QueueSubmit2);
    if (r->vkGetDeviceQueue) SW(vkGetDeviceQueue, get_queue, cr_GetDeviceQueue);
    if (r->vkGetDeviceQueue2) SW(vkGetDeviceQueue2, get_queue2, cr_GetDeviceQueue2);
#undef SW
    pthread_mutex_lock(&g_lock);
    if (!g_have_first) g_first = *x, g_first.next = NULL, g_have_first = 1;
    x->next = g_devs;
    g_devs = x;
    pthread_mutex_unlock(&g_lock);
}

/* Before the device's pools go (vkb_children_device_destroy): every recording still alive ends here, the totals line, the
 * entry points back. */
void vkb_cbreuse_device_destroy(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lock);
    cr_dev **pp = &g_devs;
    while (*pp && (*pp)->t != t) pp = &(*pp)->next;
    cr_dev *x = *pp;
    if (!x) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    for (unsigned b = 0; b < CR_CB_B; b++)
        for (cr_cb *c = g_cbs[b]; c; c = c->hnext)
            if (c->p->d == x) retire(c);
    line(x, " (device end)");
    for (unsigned b = 0; b < CR_POOL_B; b++)
        for (cr_pool *p = g_pools[b], *n; p; p = n) {
            n = p->hnext;
            if (p->d == x) pool_unlink(p);
        }
    for (unsigned i = 0; i < g_qn;)
        if (g_qd[i] == x) g_qh[i] = g_qh[g_qn - 1], g_qd[i] = g_qd[g_qn - 1], g_qn--;
        else i++;
    *pp = x->next;
    pthread_mutex_unlock(&g_lock);
    vkb_dispatch *r = &t->real;
#define BACK(field, saved, fn) \
    if (r->field == fn) r->field = x->saved
    BACK(vkCreateCommandPool, create_pool, cr_CreateCommandPool);
    BACK(vkDestroyCommandPool, destroy_pool, cr_DestroyCommandPool);
    BACK(vkResetCommandPool, reset_pool, cr_ResetCommandPool);
    BACK(vkAllocateCommandBuffers, alloc_cbs, cr_AllocateCommandBuffers);
    BACK(vkFreeCommandBuffers, free_cbs, cr_FreeCommandBuffers);
    BACK(vkResetCommandBuffer, reset_cb, cr_ResetCommandBuffer);
    BACK(vkBeginCommandBuffer, begin_cb, cr_BeginCommandBuffer);
    BACK(vkEndCommandBuffer, end_cb, cr_EndCommandBuffer);
    BACK(vkQueueSubmit, submit, cr_QueueSubmit);
    BACK(vkQueueSubmit2, submit2, cr_QueueSubmit2);
    BACK(vkGetDeviceQueue, get_queue, cr_GetDeviceQueue);
    BACK(vkGetDeviceQueue2, get_queue2, cr_GetDeviceQueue2);
#undef BACK
    free(x);
}
