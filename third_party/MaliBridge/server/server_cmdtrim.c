/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Idle command pools trimmed while memory is tight (OWMEM row 1).
 *
 * The driver keeps a command pool's command memory at its peak: a pool reset without
 * VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT keeps it, and the server never called vkTrimCommandPool.
 * On Mali those are kbase GPU pages booked to the server (not swappable): an Overwatch run on the
 * G720 tablet had 353 command pools alive and ~270-300 MB of the driver's own GPU pages with no owner shown,
 * while Overwatch's own memory went to zram (its ~1 s freezes in play are swap-ins).
 *
 * Here, at the bottom of each device's dispatch (just above server_children.c: the pools the app
 * makes and the bridge's own), the pools and their command buffers are noted, and for each pool:
 * how many of its command buffers are being recorded, whether a pool call (allocate, free, reset)
 * is in the driver, and when it was last used. The memory thread (server_memory.c, every 5 s) calls
 * vkb_cmdtrim_tick: while memory is tight (MemAvailable under a sixth of RAM, vkb_mem_tight), every
 * pool idle for VKBRIDGE_CMDPOOL_TRIM_IDLE_MS (3000) with no command buffer recording and no pool
 * call in flight is trimmed once (again only after it is used and idle again).
 *
 * Why that is safe: vkTrimCommandPool has no effect the app can see (the spec: command buffers of
 * the pool are not affected, pending ones included); its only rule is the pool's external
 * synchronisation: no other call on the pool at the same time, and every vkCmd* on its command
 * buffers counts as one. Those run only between vkBeginCommandBuffer and vkEndCommandBuffer (the
 * server replays a command buffer whole at its vkEndCommandBuffer, server_conn.c), so a pool with
 * no command buffer between the two and no pool call in the driver is not in use. The pool is
 * marked while it is trimmed: a begin, allocate, free, reset or destroy on it waits for the trim
 * (one driver call, microseconds); a device's teardown waits for its pools' trims.
 *
 * The first rounds that trim say how many pools and the driver's own GPU pages before and after
 * (vkb_hk_gpu_kb: statm shared less the apps' allocations, the mem: line's "outside apps' memory"),
 * so a device run shows what comes back.
 * VKBRIDGE_CMDPOOL_TRIM: 0 off (nothing wrapped: the calls as before), 1 on (the default), 2 log
 * only (the same notes and the same lines, saying how many would be trimmed; nothing trimmed).
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

long vkb_vmawatch_count(void); /* server_vmawatch.c (declared in server_emu.h): the server's memory mappings at the last read */

typedef struct ct_dev ct_dev;
typedef struct ct_pool ct_pool;
typedef struct ct_cb {
    VkCommandBuffer cb;
    ct_pool *p;
    struct ct_cb *hnext;        /* hash chain */
    struct ct_cb *pnext, *pprev; /* the pool's list */
    uint32_t gen;               /* the pool's reset count when it was begun */
    int recording;
} ct_cb;
struct ct_pool {
    uint64_t h;
    ct_dev *d;
    ct_pool *hnext;
    ct_cb *cbs;
    uint32_t recording; /* command buffers between begin and end */
    uint32_t busy;      /* pool calls in the driver (allocate, free, reset) */
    uint32_t gen;       /* vkResetCommandPool count: a reset ends every recording of the pool */
    int trimming;       /* the memory thread's trim is in the driver */
    int trimmed;        /* trimmed (or counted, log only) since its last use */
    uint64_t last_use_ns;
};
struct ct_dev {
    vkb_srv_table *t;
    VkDevice dev;
    int release; /* this device's pool resets add RELEASE_RESOURCES (g_release, and for 2 its instance is vkd3d-proton) */
    ct_dev *next;
    uint32_t pools;
    /* what the device's dispatch had before */
    PFN_vkCreateCommandPool create_pool;
    PFN_vkDestroyCommandPool destroy_pool;
    PFN_vkResetCommandPool reset_pool;
    PFN_vkTrimCommandPool trim_pool;
    PFN_vkAllocateCommandBuffers alloc_cbs;
    PFN_vkFreeCommandBuffers free_cbs;
    PFN_vkResetCommandBuffer reset_cb;
    PFN_vkBeginCommandBuffer begin_cb;
    PFN_vkEndCommandBuffer end_cb;
};

#define POOL_B 1024u
#define CB_B 4096u
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER; /* a trim ended */
static ct_pool *g_pools[POOL_B];
static ct_cb *g_cbs[CB_B];
static ct_dev *g_devs;
static ct_dev g_first; /* the first device's entry points: a command buffer never noted still reaches a driver */
static int g_have_first;
static int g_mode = -1;
static int g_release; /* VKBRIDGE_CMDPOOL_RESET_RELEASE: 1 = every device's pool resets give the driver's command memory back,
                       * 2 (=vkd3d) = only a vkd3d-proton device's (DXVK games unchanged until measured) */
static unsigned long g_rel_n;
/* Reset release by the server's mappings (every RAM size; the app's switch reaches only phones under 12.8 GB): with the switch unset,
 * once vkb_vmawatch_count() passes VKBRIDGE_CMDPOOL_RELEASE_MAPS_AT (default 20,000; 0 = never) every pool reset releases from then on.
 * Why: 16 GB phones (Mali-G2-Ultra-NX, Deiland / DDDA, 0.5.7 logs): the server's heap grew ~30 MB/min while the game's
 * objects stayed flat, until 65,642 mappings and a scudo map failure in the driver after ~73 min (the same class as Elden Ring's
 * recycled command memory); on smaller phones the low-memory killer comes first. */
static long g_maps_at;
static int g_rel_off; /* VKBRIDGE_CMDPOOL_RESET_RELEASE=0 written: never by mappings either */
static int g_rel_auto; /* the mappings passed g_maps_at: releasing from now on */
static uint64_t g_idle_ns;
static uint64_t g_trims, g_rounds; /* trims (or would-be trims) so far, rounds that had any */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static unsigned hb(uint64_t v, unsigned n) { return (unsigned)((v * 0x9E3779B97F4A7C15ull) >> 40) & (n - 1); }

static void mode_read(void)
{
    if (g_mode >= 0) return;
    const char *v = vkb_srv_env_global("VKBRIDGE_CMDPOOL_TRIM");
    const char *i = vkb_srv_env_global("VKBRIDGE_CMDPOOL_TRIM_IDLE_MS");
    g_idle_ns = (uint64_t)(i && *i ? atol(i) : 3000) * 1000000ull;
    g_mode = !v || !*v ? 1 : *v == '0' ? 0 : *v == '2' ? 2 : 1;
    const char *rl = vkb_srv_env_global("VKBRIDGE_CMDPOOL_RESET_RELEASE");
    g_release = !rl || !*rl || *rl == '0' ? 0 : !strcmp(rl, "vkd3d") ? 2 : 1;
    g_rel_off = rl && *rl == '0';
    const char *ma = vkb_srv_env_global("VKBRIDGE_CMDPOOL_RELEASE_MAPS_AT");
    g_maps_at = ma && *ma ? atol(ma) : 20000;
    __atomic_store_n(&g_rel_auto, 0, __ATOMIC_RELAXED);
}

/* under g_lock */
static ct_dev *dev_find(VkDevice d)
{
    for (ct_dev *x = g_devs; x; x = x->next)
        if (x->dev == d) return x;
    return NULL;
}
static ct_pool *pool_find(uint64_t h)
{
    for (ct_pool *p = g_pools[hb(h, POOL_B)]; p; p = p->hnext)
        if (p->h == h) return p;
    return NULL;
}
static ct_cb *cb_find(VkCommandBuffer cb)
{
    uint64_t k = (uint64_t)(uintptr_t)cb;
    for (ct_cb *c = g_cbs[hb(k, CB_B)]; c; c = c->hnext)
        if (c->cb == cb) return c;
    return NULL;
}
static void cb_unlink(ct_cb *c)
{
    ct_cb **pp = &g_cbs[hb((uint64_t)(uintptr_t)c->cb, CB_B)];
    while (*pp && *pp != c) pp = &(*pp)->hnext;
    if (*pp) *pp = c->hnext;
    if (c->pprev) c->pprev->pnext = c->pnext;
    else c->p->cbs = c->pnext;
    if (c->pnext) c->pnext->pprev = c->pprev;
    if (c->recording && c->gen == c->p->gen && c->p->recording) c->p->recording--;
    free(c);
}
static void pool_unlink(ct_pool *p)
{
    while (p->cbs) cb_unlink(p->cbs);
    ct_pool **pp = &g_pools[hb(p->h, POOL_B)];
    while (*pp && *pp != p) pp = &(*pp)->hnext;
    if (*pp) *pp = p->hnext;
    p->d->pools--;
    free(p);
}
static void wait_trim(ct_pool *p)
{
    while (p && p->trimming) pthread_cond_wait(&g_cond, &g_lock);
}
static void used(ct_pool *p)
{
    p->last_use_ns = now_ns();
    p->trimmed = 0;
}
/* the device whose entry points a command buffer's call goes to: its pool's; one never noted: the calling thread's
 * device, else the first device's (every device of a server has the same driver) */
static const ct_dev *dev_of(const ct_cb *c)
{
    if (c) return c->p->d;
    vkb_srv_table *t = vkb_srv_current_table();
    for (ct_dev *x = g_devs; t && x; x = x->next)
        if (x->t == t) return x;
    return g_devs ? g_devs : &g_first;
}

static VKAPI_ATTR VkResult VKAPI_CALL ct_CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a,
                                                           VkCommandPool *out)
{
    pthread_mutex_lock(&g_lock);
    ct_dev *x = dev_find(d);
    PFN_vkCreateCommandPool next = x ? x->create_pool : g_first.create_pool;
    pthread_mutex_unlock(&g_lock);
    VkResult r = next(d, ci, a, out);
    if (r != VK_SUCCESS || !x || !*out) return r;
    ct_pool *p = calloc(1, sizeof(*p));
    if (!p) return r;
    p->h = (uint64_t)(uintptr_t)*out;
    p->d = x;
    p->last_use_ns = now_ns();
    pthread_mutex_lock(&g_lock);
    ct_pool *old = pool_find(p->h); /* a handle handed out again: the newest pool */
    if (old) wait_trim(old), pool_unlink(old);
    if (dev_find(d) == x) {
        p->hnext = g_pools[hb(p->h, POOL_B)];
        g_pools[hb(p->h, POOL_B)] = p;
        x->pools++;
        p = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    free(p);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ct_DestroyCommandPool(VkDevice d, VkCommandPool pool, const VkAllocationCallbacks *a)
{
    pthread_mutex_lock(&g_lock);
    ct_dev *x = dev_find(d);
    PFN_vkDestroyCommandPool next = x ? x->destroy_pool : g_first.destroy_pool;
    ct_pool *p = pool ? pool_find((uint64_t)(uintptr_t)pool) : NULL;
    if (p) wait_trim(p), pool_unlink(p);
    pthread_mutex_unlock(&g_lock);
    next(d, pool, a);
}

/* a pool call in the driver: the pool is not trimmed meanwhile */
static ct_pool *busy_begin(uint64_t h)
{
    pthread_mutex_lock(&g_lock);
    ct_pool *p = h ? pool_find(h) : NULL;
    if (p) wait_trim(p), p->busy++;
    pthread_mutex_unlock(&g_lock);
    return p;
}

static VKAPI_ATTR VkResult VKAPI_CALL ct_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *cbs)
{
    pthread_mutex_lock(&g_lock);
    ct_dev *x = dev_find(d);
    PFN_vkAllocateCommandBuffers next = x ? x->alloc_cbs : g_first.alloc_cbs;
    pthread_mutex_unlock(&g_lock);
    ct_pool *p = ai ? busy_begin((uint64_t)(uintptr_t)ai->commandPool) : NULL;
    VkResult r = next(d, ai, cbs);
    if (!p) return r;
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = 0; r == VK_SUCCESS && i < ai->commandBufferCount; i++) {
        if (!cbs[i]) continue;
        ct_cb *c = cb_find(cbs[i]);
        if (c) cb_unlink(c); /* a handle handed out again */
        if (!(c = calloc(1, sizeof(*c)))) continue;
        c->cb = cbs[i];
        c->p = p;
        unsigned b = hb((uint64_t)(uintptr_t)cbs[i], CB_B);
        c->hnext = g_cbs[b];
        g_cbs[b] = c;
        c->pnext = p->cbs;
        if (p->cbs) p->cbs->pprev = c;
        p->cbs = c;
    }
    p->busy--;
    used(p);
    pthread_mutex_unlock(&g_lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ct_FreeCommandBuffers(VkDevice d, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs)
{
    pthread_mutex_lock(&g_lock);
    ct_dev *x = dev_find(d);
    PFN_vkFreeCommandBuffers next = x ? x->free_cbs : g_first.free_cbs;
    pthread_mutex_unlock(&g_lock);
    ct_pool *p = busy_begin((uint64_t)(uintptr_t)pool);
    next(d, pool, n, cbs);
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = 0; cbs && i < n; i++) {
        ct_cb *c = cbs[i] ? cb_find(cbs[i]) : NULL;
        if (c) cb_unlink(c);
    }
    if (p) p->busy--, used(p);
    pthread_mutex_unlock(&g_lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL ct_ResetCommandPool(VkDevice d, VkCommandPool pool, VkCommandPoolResetFlags f)
{
    pthread_mutex_lock(&g_lock);
    ct_dev *x = dev_find(d);
    PFN_vkResetCommandPool next = x ? x->reset_pool : g_first.reset_pool;
    int release = x ? x->release : 0;
    pthread_mutex_unlock(&g_lock);
    ct_pool *p = busy_begin((uint64_t)(uintptr_t)pool);
    /* VKBRIDGE_CMDPOOL_RESET_RELEASE=1 (default off; Elden Ring on an 11 GB tablet): vkd3d resets its allocators with flags 0 so the
     * driver keeps every recycled command buffer's CPU memory (~1.2 MB each; ER ~1,600 buffers = ~1.9 GB of the server's heap, most
     * of it in zram and faulted back in while recording, 7.4k majors/s). With the switch the reset releases it (spec-legal: the
     * buffers stay valid in the initial state); the next recording allocates fresh (zero-filled) pages instead of swapping in. */
    if (!release && !g_rel_off && g_maps_at > 0) {
        if (__atomic_load_n(&g_rel_auto, __ATOMIC_RELAXED)) release = 3;
        else {
            long maps = vkb_vmawatch_count();
            if (maps > g_maps_at) {
                release = 3;
                if (!__atomic_exchange_n(&g_rel_auto, 1, __ATOMIC_ACQ_REL))
                    VKB_INFO("command pools: reset release by mappings: the server holds %ld memory mappings, past %ld "
                             "(VKBRIDGE_CMDPOOL_RELEASE_MAPS_AT; 0 = never): pool resets give the driver's command memory back from now on",
                             maps, g_maps_at);
            }
        }
    }
    if (release && !(f & VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT)) {
        f |= VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT;
        unsigned long n = __atomic_add_fetch(&g_rel_n, 1, __ATOMIC_RELAXED);
        if (n == 1 || n == 1000 || n == 100000)
            VKB_INFO("command pools: reset release (%s): %lu pool resets gave the driver's command memory back",
                     release == 3 ? "by mappings" : g_release == 2 ? "VKBRIDGE_CMDPOOL_RESET_RELEASE=vkd3d" : "VKBRIDGE_CMDPOOL_RESET_RELEASE=1", n);
    }
    VkResult r = next(d, pool, f);
    if (p) {
        pthread_mutex_lock(&g_lock);
        p->gen++; /* every command buffer of the pool back to initial: no recording left */
        p->recording = 0;
        p->busy--;
        used(p);
        pthread_mutex_unlock(&g_lock);
    }
    return r;
}

/* the app's own trim: a pool call like the others (never two trims of one pool at once) */
static VKAPI_ATTR void VKAPI_CALL ct_TrimCommandPool(VkDevice d, VkCommandPool pool, VkCommandPoolTrimFlags f)
{
    pthread_mutex_lock(&g_lock);
    ct_dev *x = dev_find(d);
    PFN_vkTrimCommandPool next = x ? x->trim_pool : g_first.trim_pool;
    pthread_mutex_unlock(&g_lock);
    ct_pool *p = busy_begin((uint64_t)(uintptr_t)pool);
    next(d, pool, f);
    if (p) {
        pthread_mutex_lock(&g_lock);
        p->busy--;
        pthread_mutex_unlock(&g_lock);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL ct_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    pthread_mutex_lock(&g_lock);
    ct_cb *c = cb_find(cb);
    PFN_vkResetCommandBuffer next = dev_of(c)->reset_cb;
    ct_pool *p = c ? c->p : NULL;
    if (p) wait_trim(p), p->busy++;
    pthread_mutex_unlock(&g_lock);
    VkResult r = next(cb, f);
    if (p) {
        pthread_mutex_lock(&g_lock);
        if ((c = cb_find(cb)) && c->p == p && c->recording && c->gen == p->gen && p->recording) p->recording--;
        if (c) c->recording = 0;
        p->busy--;
        used(p);
        pthread_mutex_unlock(&g_lock);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ct_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    pthread_mutex_lock(&g_lock);
    ct_cb *c = cb_find(cb);
    PFN_vkBeginCommandBuffer next = dev_of(c)->begin_cb;
    if (c) {
        ct_pool *p = c->p;
        wait_trim(p);
        if (!(c->recording && c->gen == p->gen)) p->recording++;
        c->recording = 1;
        c->gen = p->gen;
        used(p);
    }
    pthread_mutex_unlock(&g_lock);
    VkResult r = next(cb, bi);
    if (r != VK_SUCCESS && c) { /* not begun: not recording */
        pthread_mutex_lock(&g_lock);
        if ((c = cb_find(cb)) && c->recording && c->gen == c->p->gen && c->p->recording) c->p->recording--;
        if (c) c->recording = 0;
        pthread_mutex_unlock(&g_lock);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ct_EndCommandBuffer(VkCommandBuffer cb)
{
    pthread_mutex_lock(&g_lock);
    ct_cb *c = cb_find(cb);
    PFN_vkEndCommandBuffer next = dev_of(c)->end_cb;
    pthread_mutex_unlock(&g_lock);
    VkResult r = next(cb); /* the pool stays in use until the driver's end returns */
    if (c) {
        pthread_mutex_lock(&g_lock);
        if ((c = cb_find(cb))) {
            if (c->recording && c->gen == c->p->gen && c->p->recording) c->p->recording--;
            c->recording = 0;
            used(c->p);
        }
        pthread_mutex_unlock(&g_lock);
    }
    return r;
}

void vkb_cmdtrim_device_init(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lock);
    mode_read();
    pthread_mutex_unlock(&g_lock);
    vkb_dispatch *r = &t->real;
    if (!g_mode || !r->vkCreateCommandPool || !r->vkDestroyCommandPool || !r->vkResetCommandPool || !r->vkTrimCommandPool ||
        !r->vkAllocateCommandBuffers || !r->vkFreeCommandBuffers || !r->vkResetCommandBuffer || !r->vkBeginCommandBuffer ||
        !r->vkEndCommandBuffer)
        return;
    ct_dev *x = calloc(1, sizeof(*x));
    if (!x) return;
    x->t = t;
    x->dev = t->device;
    x->release = g_release == 1 || (g_release == 2 && t->parent && t->parent->vkd3d);
#define SW(field, saved, fn)    \
    do {                        \
        x->saved = r->field;    \
        r->field = fn;          \
    } while (0)
    SW(vkCreateCommandPool, create_pool, ct_CreateCommandPool);
    SW(vkDestroyCommandPool, destroy_pool, ct_DestroyCommandPool);
    SW(vkResetCommandPool, reset_pool, ct_ResetCommandPool);
    SW(vkTrimCommandPool, trim_pool, ct_TrimCommandPool);
    SW(vkAllocateCommandBuffers, alloc_cbs, ct_AllocateCommandBuffers);
    SW(vkFreeCommandBuffers, free_cbs, ct_FreeCommandBuffers);
    SW(vkResetCommandBuffer, reset_cb, ct_ResetCommandBuffer);
    SW(vkBeginCommandBuffer, begin_cb, ct_BeginCommandBuffer);
    SW(vkEndCommandBuffer, end_cb, ct_EndCommandBuffer);
#undef SW
    pthread_mutex_lock(&g_lock);
    if (!g_have_first) g_first = *x, g_first.next = NULL, g_have_first = 1;
    x->next = g_devs;
    g_devs = x;
    pthread_mutex_unlock(&g_lock);
}

/* Before the device's pools go (its teardown, server_children.c): its in-flight trims end, its notes go, and its
 * dispatch gets the entry points it had (where it still has ours). */
void vkb_cmdtrim_device_destroy(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lock);
    ct_dev **pp = &g_devs;
    while (*pp && (*pp)->t != t) pp = &(*pp)->next;
    ct_dev *x = *pp;
    if (!x) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    for (;;) { /* none of its pools in a trim */
        int any = 0;
        for (unsigned b = 0; b < POOL_B && !any; b++)
            for (ct_pool *p = g_pools[b]; p && !any; p = p->hnext) any = p->d == x && p->trimming;
        if (!any) break;
        pthread_cond_wait(&g_cond, &g_lock);
    }
    for (unsigned b = 0; b < POOL_B; b++)
        for (ct_pool *p = g_pools[b], *n; p; p = n) {
            n = p->hnext;
            if (p->d == x) pool_unlink(p);
        }
    *pp = x->next;
    pthread_mutex_unlock(&g_lock);
    vkb_dispatch *r = &t->real;
#define BACK(field, saved, fn) \
    if (r->field == fn) r->field = x->saved
    BACK(vkCreateCommandPool, create_pool, ct_CreateCommandPool);
    BACK(vkDestroyCommandPool, destroy_pool, ct_DestroyCommandPool);
    BACK(vkResetCommandPool, reset_pool, ct_ResetCommandPool);
    BACK(vkTrimCommandPool, trim_pool, ct_TrimCommandPool);
    BACK(vkAllocateCommandBuffers, alloc_cbs, ct_AllocateCommandBuffers);
    BACK(vkFreeCommandBuffers, free_cbs, ct_FreeCommandBuffers);
    BACK(vkResetCommandBuffer, reset_cb, ct_ResetCommandBuffer);
    BACK(vkBeginCommandBuffer, begin_cb, ct_BeginCommandBuffer);
    BACK(vkEndCommandBuffer, end_cb, ct_EndCommandBuffer);
#undef BACK
    free(x);
}

/* The pools noted alive on every device (the memory line, tests) */
long vkb_cmdtrim_pools(void)
{
    long n = 0;
    pthread_mutex_lock(&g_lock);
    for (ct_dev *x = g_devs; x; x = x->next) n += x->pools;
    pthread_mutex_unlock(&g_lock);
    return n;
}

static int idle_now(const ct_pool *p, uint64_t now)
{
    return !p->trimming && !p->trimmed && !p->recording && !p->busy && p->last_use_ns <= now && now - p->last_use_ns >= g_idle_ns;
}

/* The memory thread, every 5 s: tight = vkb_mem_tight(). Returns the pools trimmed (or counted, log only). */
unsigned vkb_cmdtrim_tick(int tight)
{
    pthread_mutex_lock(&g_lock);
    mode_read();
    int mode = g_mode;
    pthread_mutex_unlock(&g_lock);
    if (!mode || !tight) return 0;
    uint64_t now = now_ns();
    /* the candidates' handles (a pool is looked up again and checked again before its trim) */
    size_t cap = 0, n = 0;
    uint64_t *hs = NULL;
    unsigned live = 0;
    pthread_mutex_lock(&g_lock);
    for (unsigned b = 0; b < POOL_B; b++)
        for (ct_pool *p = g_pools[b]; p; p = p->hnext) {
            live++;
            if (!idle_now(p, now)) continue;
            if (n == cap) {
                size_t nc = cap ? cap * 2 : 64;
                uint64_t *g = realloc(hs, nc * sizeof(*g));
                if (!g) continue;
                hs = g, cap = nc;
            }
            hs[n++] = p->h;
        }
    pthread_mutex_unlock(&g_lock);
    if (!n) {
        free(hs);
        return 0;
    }
    long g0 = vkb_hk_gpu_kb();
    uint64_t t0 = now_ns();
    unsigned done = 0;
    for (size_t i = 0; i < n; i++) {
        pthread_mutex_lock(&g_lock);
        ct_pool *p = pool_find(hs[i]);
        if (!p || !idle_now(p, now)) {
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        if (mode == 2) { /* log only: counted once per idle period */
            p->trimmed = 1;
            done++;
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        p->trimming = 1;
        ct_dev *x = p->d;
        pthread_mutex_unlock(&g_lock);
        /* the layers beneath may find the call's device by the thread's current table (server_emu_bcn.c's trim) */
        vkb_srv_table *saved = vkb_srv_current_table();
        vkb_srv_set_current_table(x->t);
        x->trim_pool(x->dev, (VkCommandPool)(uintptr_t)hs[i], 0);
        vkb_srv_set_current_table(saved);
        pthread_mutex_lock(&g_lock);
        p->trimming = 0;
        p->trimmed = 1;
        done++;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
    }
    free(hs);
    double ms = (double)(now_ns() - t0) / 1e6;
    long g1 = vkb_hk_gpu_kb();
    if (!done) return 0;
    pthread_mutex_lock(&g_lock);
    g_trims += done;
    uint64_t rounds = ++g_rounds, total = g_trims;
    pthread_mutex_unlock(&g_lock);
    if (rounds <= 8) {
        char gpu[96] = "the driver's own GPU pages unreadable";
        if (g0 >= 0 && g1 >= 0)
            snprintf(gpu, sizeof(gpu), "the driver's own GPU pages %ld -> %ld MB (%+ld MB)", g0 >> 10, g1 >> 10, (g1 - g0) / 1024);
        VKB_INFO("command pools: memory tight (%llu of %llu MB free): %s %u idle pool(s) of %u alive (idle >= %llu ms, none recording) "
                 "in %.2f ms; %s; %llu so far (VKBRIDGE_CMDPOOL_TRIM=%s)%s",
                 (unsigned long long)(vkb_memavail_kb() >> 10), (unsigned long long)vkb_memtotal_mb(),
                 mode == 2 ? "would trim (log only)" : "trimmed", done, live, (unsigned long long)(g_idle_ns / 1000000ull), ms, gpu,
                 (unsigned long long)total, mode == 2 ? "2: log only, 1 trims, 0 off" : "0 off, 2 log only",
                 rounds == 8 ? " (said 8 times, not again)" : "");
    }
    return done;
}
