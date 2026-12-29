/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Which images' memory binds have run (VKBRIDGE_FAST_VIEWS, client/fastview.c; server_conn.c vkb_srv_fast_view_pre).
 * A view sent ahead of its process's queued work may run ahead only if its image is bound already: the driver puts the image's GPU
 * address into the view when the view is made (Mali; the base-0 fault class of server_vacheck.c), and the app's bind may still be in
 * the queue the view overtakes. So, at the very bottom of each device's dispatch (the bridge's own binds seen too): a successful
 * vkBindImageMemory / vkBindImageMemory2 marks the image bound, vkDestroyImage unmarks it before the driver's destroy (a reused handle
 * is a new image, unbound until its own bind). Never marked, so their views wait for the queue as before: a plane of a disjoint image
 * (VkBindImagePlaneMemoryInfo: the other planes may not be bound yet), swapchain-memory binds, and sparse images (never bound this way).
 * Aliased images (two images on one memory) are each marked by their own bind. Cost: one hash insert per bind, one delete per image
 * destroy, one lookup per view sent ahead (a mutex; binds and destroys are not per-frame work in the games seen).
 * One line at the 64th view sent ahead and at each power of two after it: how many ran ahead and how many waited for their image's bind.
 */
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    VkDevice d;
    PFN_vkBindImageMemory bind;
    PFN_vkBindImageMemory2 bind2;
    PFN_vkDestroyImage destroy;
} fv_dev;
#define FV_DEVS 1024 /* a Steam session makes 40+ devices (probes, the web helper, the compositor); a reused handle reuses its slot */
static fv_dev devs[FV_DEVS];
static int ndevs;

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    uint64_t d, img; /* 0 = empty, img ~0 = deleted */
} fv_key;
static fv_key *tab;
static size_t cap, used, live;
static uint64_t n_ahead, n_waited;

static size_t slot_of(uint64_t d, uint64_t img)
{
    uint64_t k = img * 0x9E3779B97F4A7C15ull ^ (d >> 4);
    k ^= k >> 29;
    return (size_t)k & (cap - 1);
}

static fv_dev *dev_of(VkDevice d)
{
    for (int i = 0; i < __atomic_load_n(&ndevs, __ATOMIC_ACQUIRE); i++)
        if (devs[i].d == d) return &devs[i];
    return NULL;
}

static void put_locked(uint64_t d, uint64_t img);
static int grow_locked(void)
{
    size_t nc = cap ? cap * 2 : 1024;
    fv_key *old = tab;
    size_t oc = cap;
    fv_key *nt = calloc(nc, sizeof(*nt));
    if (!nt) return 0;
    tab = nt, cap = nc, used = 0, live = 0;
    for (size_t i = 0; i < oc; i++)
        if (old[i].img && old[i].img != ~0ull) put_locked(old[i].d, old[i].img);
    free(old);
    return 1;
}

static void put_locked(uint64_t d, uint64_t img)
{
    if ((used + 1) * 2 > cap && !grow_locked()) return;
    for (size_t i = slot_of(d, img);; i = (i + 1) & (cap - 1)) {
        if (!tab[i].img || tab[i].img == ~0ull) {
            if (!tab[i].img) used++;
            tab[i].d = d, tab[i].img = img;
            live++;
            return;
        }
        if (tab[i].d == d && tab[i].img == img) return;
    }
}

static long find_locked(uint64_t d, uint64_t img)
{
    if (!cap) return -1;
    for (size_t i = slot_of(d, img), n = 0; n < cap; i = (i + 1) & (cap - 1), n++) {
        if (!tab[i].img) return -1;
        if (tab[i].d == d && tab[i].img == img) return (long)i;
    }
    return -1;
}

static void mark(VkDevice d, VkImage image)
{
    if (!image) return;
    pthread_mutex_lock(&lk);
    put_locked((uint64_t)(uintptr_t)d, (uint64_t)image);
    pthread_mutex_unlock(&lk);
}

static void unmark(VkDevice d, VkImage image)
{
    if (!image) return;
    pthread_mutex_lock(&lk);
    long i = find_locked((uint64_t)(uintptr_t)d, (uint64_t)image);
    if (i >= 0) tab[i].img = ~0ull, live--;
    pthread_mutex_unlock(&lk);
}

int vkb_fastview_bound(VkDevice d, VkImage image)
{
    if (!image) return 0;
    pthread_mutex_lock(&lk);
    long i = find_locked((uint64_t)(uintptr_t)d, (uint64_t)image);
    pthread_mutex_unlock(&lk);
    return i >= 0;
}

void vkb_fastview_count(int ahead)
{
    uint64_t a = ahead ? __atomic_add_fetch(&n_ahead, 1, __ATOMIC_RELAXED) : __atomic_load_n(&n_ahead, __ATOMIC_RELAXED);
    uint64_t w = ahead ? __atomic_load_n(&n_waited, __ATOMIC_RELAXED) : __atomic_add_fetch(&n_waited, 1, __ATOMIC_RELAXED);
    uint64_t n = a + w;
    if (n >= 64 && !(n & (n - 1)))
        VKB_INFO("fast views: %llu image views sent ahead: %llu ran ahead of queued work, %llu waited for it (their image's bind had not run)",
                 (unsigned long long)n, (unsigned long long)a, (unsigned long long)w);
}

static VKAPI_ATTR VkResult VKAPI_CALL fv_BindImageMemory(VkDevice d, VkImage image, VkDeviceMemory mem, VkDeviceSize off)
{
    fv_dev *v = dev_of(d);
    if (!v || !v->bind) return VK_ERROR_DEVICE_LOST;
    VkResult r = v->bind(d, image, mem, off);
    if (r == VK_SUCCESS) mark(d, image);
    return r;
}

static int plane_or_swapchain(const void *pnext)
{
    for (const VkBaseInStructure *s = pnext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_BIND_IMAGE_PLANE_MEMORY_INFO || s->sType == VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_SWAPCHAIN_INFO_KHR)
            return 1;
    return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL fv_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *infos)
{
    fv_dev *v = dev_of(d);
    if (!v || !v->bind2) return VK_ERROR_DEVICE_LOST;
    VkResult r = v->bind2(d, n, infos);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++)
            if (!plane_or_swapchain(infos[i].pNext)) mark(d, infos[i].image);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL fv_DestroyImage(VkDevice d, VkImage image, const VkAllocationCallbacks *a)
{
    fv_dev *v = dev_of(d);
    unmark(d, image); /* before the driver's destroy: a handle it gives out again is a new, unbound image */
    if (v && v->destroy) v->destroy(d, image, a);
}

void vkb_fastview_device_init(vkb_srv_table *t)
{
    if (!t || !t->device) return;
    vkb_dispatch *dt = &t->real;
    pthread_mutex_lock(&lk);
    fv_dev *v = dev_of(t->device);
    if (!v) {
        if (ndevs >= FV_DEVS) { /* past the slots: this device's binds are not marked, so its views wait for the queue as before */
            pthread_mutex_unlock(&lk);
            return;
        }
        v = &devs[ndevs];
        v->d = t->device;
        __atomic_store_n(&ndevs, ndevs + 1, __ATOMIC_RELEASE);
    }
    /* a device handle the driver gives out again: the images of the device it named before are no longer bound images of this one */
    for (size_t i = 0; i < cap; i++)
        if (tab[i].img && tab[i].img != ~0ull && tab[i].d == (uint64_t)(uintptr_t)t->device) tab[i].img = ~0ull, live--;
    v->bind = dt->vkBindImageMemory;
    v->bind2 = dt->vkBindImageMemory2;
    v->destroy = dt->vkDestroyImage;
    pthread_mutex_unlock(&lk);
    if (dt->vkBindImageMemory) dt->vkBindImageMemory = fv_BindImageMemory;
    if (dt->vkBindImageMemory2) dt->vkBindImageMemory2 = fv_BindImageMemory2;
    if (dt->vkDestroyImage) dt->vkDestroyImage = fv_DestroyImage;
}
