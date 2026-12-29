/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * CBPOOL (VKBRIDGE_CBPOOL=1; off by default): the client's command buffers and command pools are the server's own records, and a
 * driver command buffer is lent to one only from its replayed vkBeginCommandBuffer to the client's reset.
 *
 * Arm's driver keeps, for every command buffer that recorded work, a 16 MiB /dev/mali0 region (a probe on a Mali-G720, 12-09/10:
 * one per buffer, kept through vkTrimCommandPool, a pool reset with RELEASE_RESOURCES, TRANSIENT and RESET_COMMAND_BUFFER pools; only
 * vkFreeCommandBuffers or the pool's destroy gives it back, ~2 s later) and its own command memory (a player's Elden Ring heap profile:
 * ~425 KB a buffer at vkAllocateCommandBuffers). Games keep many buffers alive and idle for recycling: Sekiro 1,251 (518 begun in 5 s)
 * = 2,580 regions; 11 player sessions ended with the server aborting inside the driver at vm.max_map_count (#107). The server already
 * replays a recording whole at its vkEndCommandBuffer (server_conn.c), so a driver command buffer is only needed from that replay to the
 * client's next begin / reset / free of the buffer (the API forbids those while the buffer is pending: no fence is waited for here).
 *
 * Installed at the bottom of t->real (just above the driver, beneath every layer and the bridge's direct vkb_emu_real() calls), so every
 * layer and every request keeps seeing the client's handles:
 *   - vkCreateCommandPool / vkAllocateCommandBuffers make records only (no driver call); a client handle is a slot of one reserved
 *     region (VKB_CBP_SLOTS) so a lookup is a range check; pool handles are the records' addresses;
 *   - the replayed vkBeginCommandBuffer binds a driver command buffer of the same queue family and level, taken from the device's free
 *     list (oldest first) or made: each in a driver pool of its own (RESET_COMMAND_BUFFER), so two connection threads never record
 *     into one driver pool; a buffer begun again keeps the one it has (the driver's begin resets it);
 *   - every command whose first parameter is a command buffer goes to its driver buffer (server_cbpool_gen.inc, codegen/
 *     gen_cbpool_wrappers.py), vkCmdExecuteCommands and vkQueueSubmit / vkQueueSubmit2 get their arrays translated (a buffer with no
 *     driver buffer - never begun, or its begin refused - is left out, counted);
 *   - the client's vkResetCommandBuffer, vkResetCommandPool (each of its buffers), vkFreeCommandBuffers, vkDestroyCommandPool and a
 *     begin after a reset give the driver buffer back: reset by the driver at once (its per-recording memory freed), into the free
 *     list; past the keep the oldest is freed with its pool (its region goes back ~2 s later). The keep follows the device's use:
 *     the most driver buffers bound at once in the last ~10 s (at least 32, at most 4,096), so a game that resets a pool of 200
 *     recorded buffers a frame gets them back again instead of making 200 new ones (Clair Obscur on a Mali-G925 tablet, 12-10, with a
 *     keep of 32: made 579,740, given back 579,708 = ~200 created and destroyed with their pools a frame, IPC 2.7 -> 18-19 ms a frame);
 *     the regions held are at most that peak, which the bound ones need anyway. VKBRIDGE_CBPOOL_KEEP=<n>: a fixed keep of n, as before;
 *     three bounds on what a kept buffer holds (the same Clair Obscur run with that keep: driver buffers flat at 999, reused 216,867
 *     times, yet the server's scudo + anonymous mappings grew ~1,000 a second to the limit - each buffer, reset WITHOUT releasing
 *     its resources, kept growing its recording memory): a parked buffer is reset with VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT
 *     (VKBRIDGE_CBPOOL_RESET=keep: flags 0, as before); while the server's mappings are past VKBRIDGE_CBPOOL_MAPS_AT (20,000) the
 *     keep is 32 again and the free list is cut to it at once (the old behaviour, 13-14k in that game); a driver buffer used
 *     VKBRIDGE_CBPOOL_REUSE_MAX (256) times is freed instead of parked and made again when needed (0: no limit);
 *   - vkTrimCommandPool on a client pool trims the free list to the keep;
 *   - a handle that is not a client record (made before the switch: none) goes to the driver as it is (logged once).
 * One line per device every 30 s while it changes and at its end: "cbpool, device N: client command buffers L live (peak P), driver
 * command buffers D (B bound, F free; peak X), made M, given back G, left out of submits S".
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define CBP_SLOT 64u
#define CBP_SLOTS (1u << 20) /* 64 MiB of address space reserved once, one mapping */
#define CBP_MAGIC 0x43425031u
#define CBP_KEEP_DEFAULT 32u
#define CBP_LOG_NS 30000000000ull

typedef struct cbp_dev cbp_dev;
typedef struct cbp_drv {
    uint32_t uses; /* binds of this driver buffer (VKBRIDGE_CBPOOL_REUSE_MAX) */
    VkCommandPool pool;
    VkCommandBuffer cb;
    uint32_t qfi;
    uint8_t level; /* 0 primary, 1 secondary */
    struct cbp_drv *next;
} cbp_drv;
typedef struct cbp_pool {
    uint32_t magic;
    cbp_dev *d;
    uint32_t qfi;
    struct cbp_cb *cbs; /* its buffers (the app syncs calls on one pool) */
} cbp_pool;
typedef struct cbp_cb {
    uint32_t magic;
    uint8_t level;
    cbp_pool *pool;
    cbp_drv *drv; /* bound, or NULL */
    struct cbp_cb *pnext, *pprev;
} cbp_cb;
_Static_assert(sizeof(cbp_cb) <= CBP_SLOT, "slot");

struct cbp_dev {
    vkb_srv_table *t;
    VkDevice dev;
    vkb_dispatch nx; /* the driver's entry points beneath this layer */
    pthread_mutex_t lk;
    cbp_drv *free_h, *free_t;
    uint32_t nfree, keep;
    int keep_fixed;            /* VKBRIDGE_CBPOOL_KEEP set: keep as given; else it follows bound_hi */
    uint64_t bound_hi, bound_hi_prev, hi_at, reused; /* the most bound at once in this and the last ~10 s window; binds from the list */
    VkCommandBufferResetFlags park_flags;            /* RELEASE_RESOURCES unless VKBRIDGE_CBPOOL_RESET=keep */
    long maps_at;                                    /* VKBRIDGE_CBPOOL_MAPS_AT: the keep is 32 past this many server mappings */
    uint32_t reuse_max;                              /* VKBRIDGE_CBPOOL_REUSE_MAX: 0 = no limit */
    uint64_t renewed, capped;                        /* freed for their uses; parks while past maps_at */
    uint64_t live_cb, peak_cb, drv, peak_drv, bound, made, given_back, left_out, logged_sig;
    uint64_t last_log;
    cbp_dev *next;
};

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *g_base;
static uint32_t g_hwm; /* slots handed out so far */
static uintptr_t g_freeslot; /* free list through the slots (the link at offset 8, past the magic word) */
static cbp_dev *g_devs;
static const vkb_dispatch *g_any; /* a device's driver entry points, for a handle that is not ours */
static struct {
    VkQueue q;
    cbp_dev *d;
} g_queues[64];
static uint32_t g_nq;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline cbp_cb *CB(VkCommandBuffer h)
{
    uintptr_t p = (uintptr_t)h, b = (uintptr_t)g_base;
    if (!b || p - b >= (uintptr_t)CBP_SLOTS * CBP_SLOT) return NULL;
    cbp_cb *c = (cbp_cb *)p;
    return c->magic == CBP_MAGIC ? c : NULL;
}

static cbp_cb *slot_get(void)
{
    cbp_cb *c = NULL;
    pthread_mutex_lock(&g_lk);
    if (!g_base) {
        void *m = mmap(NULL, (size_t)CBP_SLOTS * CBP_SLOT, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (m != MAP_FAILED) g_base = m;
    }
    if (g_base) {
        if (g_freeslot) {
            c = (cbp_cb *)g_freeslot;
            memcpy(&g_freeslot, (uint8_t *)c + 8, sizeof(g_freeslot)); /* the link past the magic word */
        } else if (g_hwm < CBP_SLOTS) {
            c = (cbp_cb *)(g_base + (size_t)g_hwm++ * CBP_SLOT);
        }
    }
    pthread_mutex_unlock(&g_lk);
    if (c) memset(c, 0, sizeof(*c));
    return c;
}

static void slot_put(cbp_cb *c)
{
    c->magic = 0;
    pthread_mutex_lock(&g_lk);
    memcpy((uint8_t *)c + 8, &g_freeslot, sizeof(g_freeslot));
    g_freeslot = (uintptr_t)c;
    pthread_mutex_unlock(&g_lk);
}

static cbp_dev *dev_find(VkDevice d)
{
    pthread_mutex_lock(&g_lk);
    cbp_dev *x = g_devs;
    while (x && x->dev != d) x = x->next;
    pthread_mutex_unlock(&g_lk);
    return x;
}

static void say(cbp_dev *d, const char *when)
{
    VKB_INFO("cbpool, device %u%s: client command buffers %llu live (client command buffers peak %llu), driver command buffers %llu "
             "(%llu bound, %u free; driver command buffers peak %llu), made %llu, given back %llu, left out of submits %llu, reused %llu (keep %u), renewed %llu, capped %llu",
             d->t ? d->t->id : 0, when, (unsigned long long)d->live_cb, (unsigned long long)d->peak_cb, (unsigned long long)d->drv,
             (unsigned long long)d->bound, d->nfree, (unsigned long long)d->peak_drv, (unsigned long long)d->made,
             (unsigned long long)d->given_back, (unsigned long long)d->left_out, (unsigned long long)d->reused, d->keep, (unsigned long long)d->renewed,
             (unsigned long long)d->capped);
}

/* under d->lk: the periodic line when something changed */
static void maybe_say(cbp_dev *d)
{
    uint64_t n = now_ns(), sig = d->made * 1000003u + d->given_back * 31u + d->peak_cb;
    if (n - d->last_log < CBP_LOG_NS || sig == d->logged_sig) return;
    d->last_log = n;
    d->logged_sig = sig;
    say(d, "");
}

/* A driver buffer back to the driver for good (its region goes back with its pool). */
static void drv_destroy(cbp_dev *d, cbp_drv *x)
{
    d->nx.vkFreeCommandBuffers(d->dev, x->pool, 1, &x->cb);
    d->nx.vkDestroyCommandPool(d->dev, x->pool, NULL);
    free(x);
}

/* The bound driver buffer of c back to the list (the app does not use c meanwhile: its reset / free / begin). */
static void unbind(cbp_cb *c)
{
    cbp_drv *x = c->drv;
    if (!x) return;
    cbp_dev *d = c->pool->d;
    c->drv = NULL;
    if (d->reuse_max && x->uses >= d->reuse_max) { /* used enough: freed with its pool, made again when needed */
        pthread_mutex_lock(&d->lk);
        d->bound--;
        d->drv--;
        d->given_back++;
        d->renewed++;
        pthread_mutex_unlock(&d->lk);
        drv_destroy(d, x);
        return;
    }
    d->nx.vkResetCommandBuffer(x->cb, d->park_flags); /* its recording's memory freed now (RELEASE_RESOURCES: given back to the driver) */
    cbp_drv *drop = NULL, *drop_t = NULL;
    pthread_mutex_lock(&d->lk);
    d->bound--;
    x->next = NULL;
    if (d->free_t) d->free_t->next = x;
    else d->free_h = x;
    d->free_t = x;
    d->nfree++;
    if (!d->keep_fixed) { /* the keep: the most bound at once lately (this window and the last), within [32, 4096] */
        uint64_t n = now_ns();
        if (n - d->hi_at > 10000000000ull) d->bound_hi_prev = d->bound_hi, d->bound_hi = d->bound, d->hi_at = n;
        uint64_t hi = d->bound_hi > d->bound_hi_prev ? d->bound_hi : d->bound_hi_prev;
        d->keep = hi < CBP_KEEP_DEFAULT ? CBP_KEEP_DEFAULT : hi > 4096 ? 4096 : (uint32_t)hi;
        if (d->maps_at > 0 && vkb_vmawatch_count() > d->maps_at) d->keep = CBP_KEEP_DEFAULT, d->capped++; /* mappings past the line */
    }
    while (d->nfree > d->keep) { /* the oldest free ones go back to the driver (all of the excess: the keep can drop at once) */
        cbp_drv *o = d->free_h;
        d->free_h = o->next;
        if (!d->free_h) d->free_t = NULL;
        d->nfree--;
        d->drv--;
        d->given_back++;
        o->next = NULL;
        if (drop_t) drop_t->next = o;
        else drop = o;
        drop_t = o;
    }
    pthread_mutex_unlock(&d->lk);
    while (drop) {
        cbp_drv *nx = drop->next;
        drv_destroy(d, drop);
        drop = nx;
    }
}

/* A driver buffer for c: the oldest free one of its family and level, or a new one. */
static VkResult bind(cbp_cb *c)
{
    cbp_dev *d = c->pool->d;
    uint32_t qfi = c->pool->qfi;
    cbp_drv *x = NULL;
    pthread_mutex_lock(&d->lk);
    for (cbp_drv **pp = &d->free_h, *prev = NULL; *pp; prev = *pp, pp = &(*pp)->next)
        if ((*pp)->qfi == qfi && (*pp)->level == c->level) {
            x = *pp;
            *pp = x->next;
            if (d->free_t == x) d->free_t = prev;
            d->nfree--;
            break;
        }
    if (x) {
        x->uses++;
        d->bound++;
        d->reused++;
        if (d->bound > d->bound_hi) d->bound_hi = d->bound;
    }
    pthread_mutex_unlock(&d->lk);
    if (!x) {
        x = calloc(1, sizeof(*x));
        if (!x) return VK_ERROR_OUT_OF_HOST_MEMORY;
        VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfi};
        VkResult r = d->nx.vkCreateCommandPool(d->dev, &ci, NULL, &x->pool);
        if (r != VK_SUCCESS) {
            free(x);
            return r;
        }
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, x->pool,
                                          c->level ? VK_COMMAND_BUFFER_LEVEL_SECONDARY : VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        r = d->nx.vkAllocateCommandBuffers(d->dev, &ai, &x->cb);
        if (r != VK_SUCCESS) {
            d->nx.vkDestroyCommandPool(d->dev, x->pool, NULL);
            free(x);
            return r;
        }
        x->qfi = qfi;
        x->level = c->level;
        x->uses = 1;
        pthread_mutex_lock(&d->lk);
        d->made++;
        d->drv++;
        d->bound++;
        if (d->bound > d->bound_hi) d->bound_hi = d->bound;
        if (d->drv > d->peak_drv) d->peak_drv = d->drv;
        pthread_mutex_unlock(&d->lk);
    }
    c->drv = x;
    return VK_SUCCESS;
}

/* Generated wrappers: the driver's entry points and buffer for a client handle. */
static const vkb_dispatch *cbp_route(VkCommandBuffer cb, VkCommandBuffer *drv, const char *what)
{
    cbp_cb *c = CB(cb);
    if (c) {
        *drv = c->drv ? c->drv->cb : VK_NULL_HANDLE;
        return c->drv ? &c->pool->d->nx : NULL; /* no driver buffer: never begun or its begin refused; nothing reaches the driver */
    }
    static int told;
    if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED)) VKB_WARN("cbpool: %s on a command buffer that is not a client record: to the driver as it is", what);
    *drv = cb;
    return g_any;
}

#include "server_cbpool_gen.inc"

/* ------------------------------------------------------------------ pools and buffers */

static VKAPI_ATTR VkResult VKAPI_CALL cbp_CreateCommandPool(VkDevice dev, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a,
                                                          VkCommandPool *out)
{
    (void)a;
    cbp_dev *d = dev_find(dev);
    cbp_pool *p = d ? calloc(1, sizeof(*p)) : NULL;
    if (!p) return VK_ERROR_OUT_OF_HOST_MEMORY;
    p->magic = CBP_MAGIC;
    p->d = d;
    p->qfi = ci ? ci->queueFamilyIndex : 0;
    *out = (VkCommandPool)(uintptr_t)p;
    return VK_SUCCESS;
}

static cbp_pool *POOL(VkCommandPool h)
{
    cbp_pool *p = (cbp_pool *)(uintptr_t)h;
    return p && p->magic == CBP_MAGIC ? p : NULL;
}

static void cb_drop(cbp_cb *c)
{
    cbp_pool *p = c->pool;
    unbind(c);
    if (c->pprev) c->pprev->pnext = c->pnext;
    else p->cbs = c->pnext;
    if (c->pnext) c->pnext->pprev = c->pprev;
    pthread_mutex_lock(&p->d->lk);
    p->d->live_cb--;
    pthread_mutex_unlock(&p->d->lk);
    slot_put(c);
}

static VKAPI_ATTR void VKAPI_CALL cbp_DestroyCommandPool(VkDevice dev, VkCommandPool h, const VkAllocationCallbacks *a)
{
    (void)dev, (void)a;
    cbp_pool *p = POOL(h);
    if (!p) return;
    while (p->cbs) cb_drop(p->cbs);
    p->magic = 0;
    free(p);
}

static VKAPI_ATTR VkResult VKAPI_CALL cbp_ResetCommandPool(VkDevice dev, VkCommandPool h, VkCommandPoolResetFlags f)
{
    (void)dev, (void)f;
    cbp_pool *p = POOL(h);
    if (!p) return VK_SUCCESS;
    for (cbp_cb *c = p->cbs; c; c = c->pnext) unbind(c);
    pthread_mutex_lock(&p->d->lk);
    maybe_say(p->d);
    pthread_mutex_unlock(&p->d->lk);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL cbp_TrimCommandPool(VkDevice dev, VkCommandPool h, VkCommandPoolTrimFlags f)
{
    (void)dev, (void)f, (void)h; /* the free list already holds at most the keep */
}

static VKAPI_ATTR VkResult VKAPI_CALL cbp_AllocateCommandBuffers(VkDevice dev, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
    (void)dev;
    cbp_pool *p = ai ? POOL(ai->commandPool) : NULL;
    if (!p) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
        cbp_cb *c = slot_get();
        if (!c) {
            for (uint32_t k = 0; k < i; k++) cb_drop(CB(out[k]));
            for (uint32_t k = 0; k < ai->commandBufferCount; k++) out[k] = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        c->magic = CBP_MAGIC;
        c->level = ai->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        c->pool = p;
        c->pnext = p->cbs;
        if (p->cbs) p->cbs->pprev = c;
        p->cbs = c;
        out[i] = (VkCommandBuffer)(void *)c;
    }
    pthread_mutex_lock(&p->d->lk);
    p->d->live_cb += ai->commandBufferCount;
    if (p->d->live_cb > p->d->peak_cb) p->d->peak_cb = p->d->live_cb;
    pthread_mutex_unlock(&p->d->lk);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL cbp_FreeCommandBuffers(VkDevice dev, VkCommandPool h, uint32_t n, const VkCommandBuffer *cbs)
{
    (void)dev, (void)h;
    for (uint32_t i = 0; cbs && i < n; i++) {
        cbp_cb *c = CB(cbs[i]);
        if (c) cb_drop(c);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL cbp_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    cbp_cb *c = CB(cb);
    if (!c) return g_any->vkBeginCommandBuffer(cb, bi);
    if (!c->drv) {
        VkResult r = bind(c);
        if (r != VK_SUCCESS) return r;
    }
    VkResult r = c->pool->d->nx.vkBeginCommandBuffer(c->drv->cb, bi);
    if (r != VK_SUCCESS) unbind(c);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL cbp_EndCommandBuffer(VkCommandBuffer cb)
{
    cbp_cb *c = CB(cb);
    if (!c) return g_any->vkEndCommandBuffer(cb);
    if (!c->drv) return VK_ERROR_INITIALIZATION_FAILED;
    return c->pool->d->nx.vkEndCommandBuffer(c->drv->cb);
}

static VKAPI_ATTR VkResult VKAPI_CALL cbp_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    cbp_cb *c = CB(cb);
    if (!c) return g_any->vkResetCommandBuffer(cb, f);
    unbind(c);
    return VK_SUCCESS;
}

/* Arrays: a client buffer becomes its driver buffer; one with none is left out (counted). Returns the count kept. */
static uint32_t xlate(cbp_dev **dd, uint32_t n, const VkCommandBuffer *in, VkCommandBuffer *out)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        cbp_cb *c = CB(in[i]);
        if (!c) {
            out[k++] = in[i];
            continue;
        }
        if (!*dd) *dd = c->pool->d;
        if (c->drv) out[k++] = c->drv->cb;
        else {
            pthread_mutex_lock(&c->pool->d->lk);
            c->pool->d->left_out++;
            pthread_mutex_unlock(&c->pool->d->lk);
        }
    }
    return k;
}

static VKAPI_ATTR void VKAPI_CALL cbp_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *secs)
{
    VkCommandBuffer drv;
    const vkb_dispatch *nx = cbp_route(cb, &drv, "vkCmdExecuteCommands");
    if (!nx) return;
    VkCommandBuffer stack[64], *tr = n <= 64 ? stack : malloc(n * sizeof(*tr));
    if (!tr) return;
    cbp_dev *d = NULL;
    uint32_t k = xlate(&d, n, secs, tr);
    if (k) nx->vkCmdExecuteCommands(drv, k, tr);
    if (tr != stack) free(tr);
}

static cbp_dev *queue_dev(VkQueue q)
{
    cbp_dev *d = NULL;
    pthread_mutex_lock(&g_lk);
    for (uint32_t i = 0; i < g_nq && !d; i++)
        if (g_queues[i].q == q) d = g_queues[i].d;
    pthread_mutex_unlock(&g_lk);
    return d;
}

static void queue_note(VkDevice dev, VkQueue q)
{
    cbp_dev *d = dev_find(dev);
    if (!d || !q) return;
    pthread_mutex_lock(&g_lk);
    uint32_t i = 0;
    while (i < g_nq && g_queues[i].q != q) i++;
    if (i == g_nq && g_nq < sizeof(g_queues) / sizeof(*g_queues)) g_queues[g_nq].q = q, g_queues[g_nq++].d = d;
    else if (i < g_nq) g_queues[i].d = d;
    pthread_mutex_unlock(&g_lk);
}

static VKAPI_ATTR void VKAPI_CALL cbp_GetDeviceQueue(VkDevice dev, uint32_t f, uint32_t i, VkQueue *q)
{
    cbp_dev *d = dev_find(dev);
    (d ? &d->nx : g_any)->vkGetDeviceQueue(dev, f, i, q);
    queue_note(dev, *q);
}

static VKAPI_ATTR void VKAPI_CALL cbp_GetDeviceQueue2(VkDevice dev, const VkDeviceQueueInfo2 *qi, VkQueue *q)
{
    cbp_dev *d = dev_find(dev);
    (d ? &d->nx : g_any)->vkGetDeviceQueue2(dev, qi, q);
    queue_note(dev, *q);
}

static VKAPI_ATTR VkResult VKAPI_CALL cbp_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence fence)
{
    cbp_dev *d = queue_dev(q);
    const vkb_dispatch *nx = d ? &d->nx : g_any;
    uint32_t total = 0;
    for (uint32_t i = 0; i < n; i++) total += si[i].commandBufferCount;
    if (!total) return nx->vkQueueSubmit(q, n, si, fence);
    VkSubmitInfo sstack[8], *s = n <= 8 ? sstack : malloc(n * sizeof(*s));
    VkCommandBuffer cstack[128], *cb = total <= 128 ? cstack : malloc(total * sizeof(*cb));
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (s && cb) {
        uint32_t o = 0;
        for (uint32_t i = 0; i < n; i++) {
            s[i] = si[i];
            uint32_t k = xlate(&d, si[i].commandBufferCount, si[i].pCommandBuffers, cb + o);
            s[i].pCommandBuffers = cb + o;
            s[i].commandBufferCount = k;
            o += k;
        }
        r = nx->vkQueueSubmit(q, n, s, fence);
    }
    if (s != sstack) free(s);
    if (cb != cstack) free(cb);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL cbp_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence fence)
{
    cbp_dev *d = queue_dev(q);
    const vkb_dispatch *nx = d ? &d->nx : g_any;
    uint32_t total = 0;
    for (uint32_t i = 0; i < n; i++) total += si[i].commandBufferInfoCount;
    if (!total) return nx->vkQueueSubmit2(q, n, si, fence);
    VkSubmitInfo2 sstack[8], *s = n <= 8 ? sstack : malloc(n * sizeof(*s));
    VkCommandBufferSubmitInfo cstack[128], *ci = total <= 128 ? cstack : malloc(total * sizeof(*ci));
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (s && ci) {
        uint32_t o = 0;
        for (uint32_t i = 0; i < n; i++) {
            s[i] = si[i];
            uint32_t k0 = o;
            for (uint32_t j = 0; j < si[i].commandBufferInfoCount; j++) {
                VkCommandBufferSubmitInfo x = si[i].pCommandBufferInfos[j];
                VkCommandBuffer t;
                if (xlate(&d, 1, &x.commandBuffer, &t)) {
                    x.commandBuffer = t;
                    ci[o++] = x;
                }
            }
            s[i].pCommandBufferInfos = ci + k0;
            s[i].commandBufferInfoCount = o - k0;
        }
        r = nx->vkQueueSubmit2(q, n, s, fence);
    }
    if (s != sstack) free(s);
    if (ci != cstack) free(ci);
    return r;
}

/* ------------------------------------------------------------------ device */

void vkb_cbpool_device_init(vkb_srv_table *t)
{
    const char *v = vkb_srv_env("VKBRIDGE_CBPOOL");
    if (!v || strcmp(v, "1")) return;
    vkb_dispatch *r = &t->real;
    if (!r->vkCreateCommandPool || !r->vkDestroyCommandPool || !r->vkResetCommandPool || !r->vkAllocateCommandBuffers ||
        !r->vkFreeCommandBuffers || !r->vkResetCommandBuffer || !r->vkBeginCommandBuffer || !r->vkEndCommandBuffer || !r->vkQueueSubmit ||
        !r->vkGetDeviceQueue)
        return;
    cbp_dev *d = calloc(1, sizeof(*d));
    if (!d) return;
    pthread_mutex_init(&d->lk, NULL);
    d->t = t;
    d->dev = t->device;
    d->nx = *r;
    const char *k = vkb_srv_env("VKBRIDGE_CBPOOL_KEEP");
    d->keep_fixed = k && atoi(k) > 0;
    d->keep = d->keep_fixed ? (uint32_t)atoi(k) : CBP_KEEP_DEFAULT;
    const char *rs = vkb_srv_env("VKBRIDGE_CBPOOL_RESET");
    d->park_flags = rs && !strcmp(rs, "keep") ? 0 : VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT;
    const char *ma = vkb_srv_env("VKBRIDGE_CBPOOL_MAPS_AT");
    d->maps_at = ma && *ma ? atol(ma) : 20000;
    const char *rm = vkb_srv_env("VKBRIDGE_CBPOOL_REUSE_MAX");
    d->reuse_max = rm && *rm ? (uint32_t)atoi(rm) : 256;
    d->last_log = now_ns();
    pthread_mutex_lock(&g_lk);
    d->next = g_devs;
    g_devs = d;
    if (!g_any) g_any = &d->nx; /* the same driver's entry points for every device */
    pthread_mutex_unlock(&g_lk);
#define W(f) \
    if (r->f) r->f = cbp_##f;
    CBP_GEN_WRAPPERS(W)
#undef W
    r->vkCreateCommandPool = cbp_CreateCommandPool;
    r->vkDestroyCommandPool = cbp_DestroyCommandPool;
    r->vkResetCommandPool = cbp_ResetCommandPool;
    if (r->vkTrimCommandPool) r->vkTrimCommandPool = cbp_TrimCommandPool;
    r->vkAllocateCommandBuffers = cbp_AllocateCommandBuffers;
    r->vkFreeCommandBuffers = cbp_FreeCommandBuffers;
    r->vkBeginCommandBuffer = cbp_BeginCommandBuffer;
    r->vkEndCommandBuffer = cbp_EndCommandBuffer;
    r->vkResetCommandBuffer = cbp_ResetCommandBuffer;
    if (r->vkCmdExecuteCommands) r->vkCmdExecuteCommands = cbp_CmdExecuteCommands;
    r->vkQueueSubmit = cbp_QueueSubmit;
    if (r->vkQueueSubmit2) r->vkQueueSubmit2 = cbp_QueueSubmit2;
    r->vkGetDeviceQueue = cbp_GetDeviceQueue;
    if (r->vkGetDeviceQueue2) r->vkGetDeviceQueue2 = cbp_GetDeviceQueue2;
    VKB_INFO("device of pid %d: command buffers decoupled from the driver's (VKBRIDGE_CBPOOL=1): driver command buffers lent from a list of up "
             "to %u free per device",
             t->proc ? t->proc->pid : 0, d->keep);
}

/* At the device's teardown, after the layers above destroyed what the app left: every driver buffer goes. */
void vkb_cbpool_device_destroy(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lk);
    cbp_dev **pp = &g_devs;
    while (*pp && (*pp)->t != t) pp = &(*pp)->next;
    cbp_dev *d = *pp;
    if (d) *pp = d->next;
    if (d && g_any == &d->nx) g_any = g_devs ? &g_devs->nx : NULL;
    for (uint32_t i = 0; d && i < g_nq;)
        if (g_queues[i].d == d) g_queues[i] = g_queues[--g_nq];
        else i++;
    pthread_mutex_unlock(&g_lk);
    if (!d) return;
    say(d, " (device end)");
    while (d->free_h) {
        cbp_drv *x = d->free_h;
        d->free_h = x->next;
        drv_destroy(d, x);
    }
    /* bound ones of pools the app left: their records stay with the leak, their driver pools go with the device */
    pthread_mutex_destroy(&d->lk);
    free(d);
}
