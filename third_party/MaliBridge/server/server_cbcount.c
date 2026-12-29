/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * CBCOUNT (VKBRIDGE_TEST_CBCOUNT=1, host tests only; off by default): the driver's command buffers counted at the very bottom of t->real,
 * beneath every layer (server_cbpool.c included), from the driver calls themselves: vkAllocateCommandBuffers adds, vkFreeCommandBuffers
 * and vkDestroyCommandPool (its buffers) take away. Independent of the layers above, so a test can check what reaches the driver
 * (host/cbpool_test.sh: the most driver command buffers alive at once). One line at the device's end:
 * "test cbcount, device of pid P: driver command buffers alive at most M (allocated A, freed F, with their pools D)".
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct cc_pool {
    VkCommandPool pool;
    uint64_t live;
    struct cc_pool *next;
} cc_pool;

typedef struct cc_dev {
    vkb_srv_table *t;
    vkb_dispatch nx;
    pthread_mutex_t lk;
    cc_pool *pools;
    uint64_t live, peak, allocated, freed, with_pools, resets, resets_release;
    struct cc_dev *next;
} cc_dev;

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static cc_dev *g_devs;

static cc_dev *find(VkDevice d)
{
    pthread_mutex_lock(&g_lk);
    cc_dev *x = g_devs;
    while (x && x->t->device != d) x = x->next;
    pthread_mutex_unlock(&g_lk);
    return x;
}

static cc_pool *pool_of(cc_dev *x, VkCommandPool p, int make)
{
    for (cc_pool *c = x->pools; c; c = c->next)
        if (c->pool == p) return c;
    if (!make) return NULL;
    cc_pool *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->pool = p;
    c->next = x->pools;
    x->pools = c;
    return c;
}

static VKAPI_ATTR VkResult VKAPI_CALL cc_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
    cc_dev *x = find(d);
    VkResult r = x->nx.vkAllocateCommandBuffers(d, ai, out);
    if (r == VK_SUCCESS && ai) {
        pthread_mutex_lock(&x->lk);
        cc_pool *c = pool_of(x, ai->commandPool, 1);
        if (c) c->live += ai->commandBufferCount;
        x->live += ai->commandBufferCount;
        x->allocated += ai->commandBufferCount;
        if (x->live > x->peak) x->peak = x->live;
        pthread_mutex_unlock(&x->lk);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL cc_FreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cbs)
{
    cc_dev *x = find(d);
    uint32_t k = 0;
    for (uint32_t i = 0; cbs && i < n; i++) k += cbs[i] != VK_NULL_HANDLE;
    x->nx.vkFreeCommandBuffers(d, p, n, cbs);
    pthread_mutex_lock(&x->lk);
    cc_pool *c = pool_of(x, p, 0);
    if (c) c->live -= k < c->live ? k : c->live;
    x->live -= k < x->live ? k : x->live;
    x->freed += k;
    pthread_mutex_unlock(&x->lk);
}

static cc_dev *find(VkDevice d);
static cc_dev *g_last; /* vkResetCommandBuffer names no device: the one device of a host test (the newest) */
static VKAPI_ATTR VkResult VKAPI_CALL cc_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags fl)
{
    cc_dev *x = __atomic_load_n(&g_last, __ATOMIC_ACQUIRE);
    if (!x) return VK_ERROR_DEVICE_LOST;
    VkResult r = x->nx.vkResetCommandBuffer(cb, fl);
    pthread_mutex_lock(&x->lk);
    x->resets++;
    if (fl & VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT) x->resets_release++;
    pthread_mutex_unlock(&x->lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL cc_DestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a)
{
    cc_dev *x = find(d);
    x->nx.vkDestroyCommandPool(d, p, a);
    pthread_mutex_lock(&x->lk);
    for (cc_pool **pp = &x->pools; *pp; pp = &(*pp)->next)
        if ((*pp)->pool == p) {
            cc_pool *c = *pp;
            x->live -= c->live < x->live ? c->live : x->live;
            x->with_pools += c->live;
            *pp = c->next;
            free(c);
            break;
        }
    pthread_mutex_unlock(&x->lk);
}

void vkb_cbcount_device_init(vkb_srv_table *t)
{
    const char *v = vkb_srv_env("VKBRIDGE_TEST_CBCOUNT");
    vkb_dispatch *r = &t->real;
    if (!v || strcmp(v, "1") || !r->vkAllocateCommandBuffers || !r->vkFreeCommandBuffers || !r->vkDestroyCommandPool) return;
    cc_dev *x = calloc(1, sizeof(*x));
    if (!x) return;
    pthread_mutex_init(&x->lk, NULL);
    x->t = t;
    x->nx = *r;
    pthread_mutex_lock(&g_lk);
    x->next = g_devs;
    g_devs = x;
    pthread_mutex_unlock(&g_lk);
    r->vkAllocateCommandBuffers = cc_AllocateCommandBuffers;
    r->vkFreeCommandBuffers = cc_FreeCommandBuffers;
    r->vkDestroyCommandPool = cc_DestroyCommandPool;
    if (r->vkResetCommandBuffer) r->vkResetCommandBuffer = cc_ResetCommandBuffer, __atomic_store_n(&g_last, x, __ATOMIC_RELEASE);
}

void vkb_cbcount_device_destroy(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lk);
    cc_dev **pp = &g_devs;
    while (*pp && (*pp)->t != t) pp = &(*pp)->next;
    cc_dev *x = *pp;
    if (x) *pp = x->next;
    pthread_mutex_unlock(&g_lk);
    if (!x) return;
    VKB_INFO("test cbcount, device of pid %d: driver command buffers alive at most %llu (allocated %llu, freed %llu, with their pools %llu; "
             "resets %llu, with RELEASE_RESOURCES %llu)",
             t->proc ? t->proc->pid : 0, (unsigned long long)x->peak, (unsigned long long)x->allocated, (unsigned long long)x->freed,
             (unsigned long long)x->with_pools, (unsigned long long)x->resets, (unsigned long long)x->resets_release);
    if (__atomic_load_n(&g_last, __ATOMIC_RELAXED) == x) __atomic_store_n(&g_last, NULL, __ATOMIC_RELEASE);
    while (x->pools) {
        cc_pool *c = x->pools;
        x->pools = c->next;
        free(c);
    }
    pthread_mutex_destroy(&x->lk);
    free(x);
}
