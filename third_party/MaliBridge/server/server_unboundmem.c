/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * VKBRIDGE_UNBOUNDMEM=bind|free|both (off by default): two containment guards for GPU writes that Mali sends to an
 * address with nothing mapped (a player's Mali-G615 r44p1 under vkd3d-proton: TRANSLATION_FAULT Write at VA 0x100,
 * 0x4280, 0x20200, 0x24100, 0x89000 and the device lost; fault storms on G720/G925 in the same game).
 * Mali bakes a resource's GPU address into an image or buffer view when the view is made, into a buffer descriptor
 * when it is written, and hands it out at vkGetBufferDeviceAddress. Neither guard changes a valid program:
 *
 *   bind  A view (image or buffer), a buffer descriptor or a device address asked of an image or buffer that has no
 *         memory bound (spec-invalid: its base would be 0, so the shader's writes go to 0 + offset) binds it there and
 *         then to fresh memory of the bridge's own (device-local, never lazily allocated; the kernel's pages come
 *         zeroed), so the writes land in real pages. A resource can be bound once only (Vulkan has no rebind of a
 *         non-sparse resource), so the app's own bind of it later is not passed to the driver; it returns success and
 *         is named (first 8, then counted). Risk, said in each line: the image's or buffer's contents live in the
 *         bridge's memory, not the app's, so an app that aliases that memory with another resource, or writes the
 *         buffer's data through its own mapping, does not see them. Sparse, disjoint and external-memory resources are
 *         left alone.
 *   free  vkFreeMemory of ordinary memory (no import or export) is held until every queue the device has submitted to
 *         has finished the work submitted before the free (spec-invalid to free memory the GPU still uses: a late
 *         frame or a stale descriptor would write unmapped pages). Bounded: at most VKBRIDGE_UNBOUNDMEM_HOLD_MB (256)
 *         held, the oldest let go past it; at most VKBRIDGE_UNBOUNDMEM_HOLD_MS (2000) per hold (a queue that submits
 *         nothing more); none while memory is low (vkb_mem_low). How a queue's progress is known without touching the
 *         submit path: while frees are held, the next submission on each queue is followed, inside the same call (the
 *         app's queue lock is held), by an empty submission with a fence of the bridge's own; a queue or device wait
 *         that returns counts as well. Nothing is added while nothing is held.
 *
 * Installed at the very bottom of a device's dispatch (server_instance.c, before t->dt is copied): every layer's
 * calls and the bridge's own objects come through. Cost when on: a hash insert per image/buffer create and bind, a
 * lookup per view, per buffer descriptor and per address (bind); a hash insert per allocation and, while frees are
 * held, one queue lookup and one empty submission per held group per queue (free). Off: nothing installed.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "vkb_gen.h"

#define NAMED 8
#define LF_QUEUES 16

typedef struct {
    uint64_t *keys; /* 0: empty, 1: deleted */
    void *vals;
    size_t cap, n, used, vsize;
} lmap;

static uint64_t mix(uint64_t h)
{
    h ^= h >> 33, h *= 0xff51afd7ed558ccdull, h ^= h >> 33;
    return h;
}

static void *lm_get(lmap *m, uint64_t k)
{
    if (!m->cap || k < 2) return NULL;
    for (size_t i = mix(k) & (m->cap - 1), j = 0; j < m->cap; j++, i = (i + 1) & (m->cap - 1)) {
        if (m->keys[i] == 0) return NULL;
        if (m->keys[i] == k) return (char *)m->vals + i * m->vsize;
    }
    return NULL;
}

static int lm_grow(lmap *m)
{
    size_t nc = m->cap ? m->cap * 2 : 1024;
    uint64_t *nk = calloc(nc, sizeof(*nk));
    char *nv = calloc(nc, m->vsize);
    if (!nk || !nv) {
        free(nk), free(nv);
        return 0;
    }
    for (size_t i = 0; i < m->cap; i++) {
        if (m->keys[i] < 2) continue;
        size_t p = mix(m->keys[i]) & (nc - 1);
        while (nk[p]) p = (p + 1) & (nc - 1);
        nk[p] = m->keys[i];
        memcpy(nv + p * m->vsize, (char *)m->vals + i * m->vsize, m->vsize);
    }
    free(m->keys), free(m->vals);
    m->keys = nk, m->vals = nv, m->cap = nc, m->used = m->n;
    return 1;
}

static void *lm_put(lmap *m, uint64_t k)
{
    void *v = lm_get(m, k);
    if (v || k < 2) return v;
    if ((m->used + 1) * 4 >= m->cap * 3 && !lm_grow(m)) return NULL;
    size_t i = mix(k) & (m->cap - 1);
    while (m->keys[i] >= 2) i = (i + 1) & (m->cap - 1);
    if (m->keys[i] == 0) m->used++;
    m->keys[i] = k;
    m->n++;
    v = (char *)m->vals + i * m->vsize;
    memset(v, 0, m->vsize);
    return v;
}

static void lm_del(lmap *m, uint64_t k)
{
    if (!m->cap || k < 2) return;
    for (size_t i = mix(k) & (m->cap - 1), j = 0; j < m->cap; j++, i = (i + 1) & (m->cap - 1)) {
        if (m->keys[i] == 0) return;
        if (m->keys[i] == k) {
            m->keys[i] = 1;
            m->n--;
            return;
        }
    }
}

static void lm_free(lmap *m)
{
    free(m->keys), free(m->vals);
    memset(m, 0, sizeof(*m));
}

enum { ST_UNBOUND, ST_APP, ST_OURS };

typedef struct {
    uint8_t image, skip, state, named_skip;
    uint32_t format, usage, w, h, d;
    uint64_t size;
    uint64_t ours; /* our memory (ST_OURS) */
} lres;

typedef struct {
    uint8_t plain;
    uint64_t size;
} lmem;

typedef struct {
    VkDeviceMemory mem;
    uint64_t gen, ns, size;
} lheld;

typedef struct {
    VkQueue q;
    VkFence fence;   /* our sentinel; pending while `pend` */
    uint64_t pend;   /* the free generation the pending sentinel covers (0: none pending) */
    uint64_t covered; /* every free up to this generation is past this queue's work */
    int used;         /* submitted to: a queue that never was has no work to wait for */
} lqueue;

typedef struct lf {
    VkDevice device;
    unsigned id;
    int bind, free;
    pthread_mutex_t lock;
    lmap res, mem;
    /* bind */
    unsigned long early_img, early_buf, early_fail, skipped, named_early, named_skip;
    uint64_t early_bytes;
    /* free */
    lheld *held;
    size_t nheld, capheld;
    uint64_t held_bytes, held_most, gen;
    unsigned long n_held, r_work, r_age, r_cap, r_low, r_end, named_hold;
    uint64_t hold_cap, hold_ns, last_line_ns;
    lqueue qs[LF_QUEUES];
    unsigned nq;
    VkPhysicalDeviceMemoryProperties mp;
    /* the driver's entry points beneath */
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkCreateBuffer create_buffer;
    PFN_vkDestroyBuffer destroy_buffer;
    PFN_vkAllocateMemory alloc;
    PFN_vkFreeMemory free_mem;
    PFN_vkBindImageMemory bind_image;
    PFN_vkBindImageMemory2 bind_image2;
    PFN_vkBindBufferMemory bind_buffer;
    PFN_vkBindBufferMemory2 bind_buffer2;
    PFN_vkGetImageMemoryRequirements image_reqs;
    PFN_vkGetBufferMemoryRequirements buffer_reqs;
    PFN_vkCreateImageView create_iview;
    PFN_vkCreateBufferView create_bview;
    PFN_vkUpdateDescriptorSets update;
    PFN_vkGetBufferDeviceAddress bda;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkQueueWaitIdle queue_idle;
    PFN_vkDeviceWaitIdle device_idle;
    PFN_vkCreateFence create_fence;
    PFN_vkDestroyFence destroy_fence;
    PFN_vkGetFenceStatus fence_status;
    PFN_vkResetFences reset_fences;
    PFN_vkDestroyDevice destroy_device;
    PFN_vkGetDeviceQueue get_queue;
    PFN_vkGetDeviceQueue2 get_queue2;
    struct lf *next;
} lf;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static lf *g_list;

static lf *find(VkDevice d)
{
    pthread_mutex_lock(&g_lock);
    lf *v = g_list;
    while (v && v->device != d) v = v->next;
    pthread_mutex_unlock(&g_lock);
    return v; /* lives until its device is destroyed, after the device's last call */
}

/* Queues by device, noted at vkGetDeviceQueue(2): a queue call finds its device here, whichever thread makes it. */
#define LF_GQ 256
static struct {
    VkQueue q;
    lf *v;
} g_q[LF_GQ];
static unsigned g_nq;
/* the first device's queue entry points: a queue no device here noted (none should be) goes straight to the driver */
static PFN_vkQueueSubmit g_submit;
static PFN_vkQueueSubmit2 g_submit2;
static PFN_vkQueueWaitIdle g_queue_idle;

static lf *find_q(VkQueue q)
{
    lf *v = NULL;
    pthread_mutex_lock(&g_lock);
    for (unsigned i = 0; i < g_nq && !v; i++)
        if (g_q[i].q == q) v = g_q[i].v;
    pthread_mutex_unlock(&g_lock);
    return v;
}

static void note_q(lf *v, VkQueue q)
{
    if (!q) return;
    pthread_mutex_lock(&g_lock);
    unsigned i = 0;
    while (i < g_nq && g_q[i].q != q) i++;
    if (i == g_nq && g_nq < LF_GQ) g_nq++;
    if (i < LF_GQ) g_q[i].q = q, g_q[i].v = v;
    pthread_mutex_unlock(&g_lock);
}

#define H(x) ((uint64_t)(uintptr_t)(x))

static const char *who(uint32_t own_cmd)
{
    uint32_t r = vkb_srv_running_cmd();
    if (r && r - 1 == own_cmd) return "the app's";
    return r ? "the bridge's (inside an app request)" : "the bridge's (own thread)";
}

static int has_external(const void *pnext)
{
    for (const VkBaseInStructure *b = pnext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO || b->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO ||
            b->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT ||
            b->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT ||
            b->sType == VK_STRUCTURE_TYPE_IMAGE_SWAPCHAIN_CREATE_INFO_KHR || b->sType == VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID)
            return 1;
    return 0;
}

static int alloc_plain(const void *pnext)
{
    for (const VkBaseInStructure *b = pnext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR || b->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO ||
            b->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT ||
            b->sType == VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID)
            return 0;
    return 1;
}

static uint32_t own_type(lf *v, uint32_t bits)
{
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < v->mp.memoryTypeCount; i++) {
            VkMemoryPropertyFlags f = v->mp.memoryTypes[i].propertyFlags;
            if (!(bits & (1u << i)) || (f & (VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT))) continue;
            if (!pass && !(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
            return i;
        }
    return UINT32_MAX;
}

static void shape(const lres *r, char *b, size_t n)
{
    if (r->image) snprintf(b, n, "%ux%ux%u format %u usage 0x%x", r->w, r->h, r->d, r->format, r->usage);
    else snprintf(b, n, "%llu bytes usage 0x%x", (unsigned long long)r->size, r->usage);
}

/* ---------------------------------------------------------------- bind */

/* The resource h is about to get a view / descriptor / address while it has no memory: bound now to our own (lock held). */
static void back_now(lf *v, uint64_t h, uint32_t cmd, const char *what)
{
    lres *r = lm_get(&v->res, h);
    if (!r || r->skip || r->state != ST_UNBOUND) return;
    VkMemoryRequirements req;
    if (r->image) v->image_reqs(v->device, (VkImage)(uintptr_t)h, &req);
    else v->buffer_reqs(v->device, (VkBuffer)(uintptr_t)h, &req);
    uint32_t type = own_type(v, req.memoryTypeBits);
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    int bda = !r->image && (r->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, bda ? &fl : NULL, req.size, type};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult res = type == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : v->alloc(v->device, &ai, NULL, &mem);
    if (res == VK_SUCCESS)
        res = r->image ? v->bind_image(v->device, (VkImage)(uintptr_t)h, mem, 0) : v->bind_buffer(v->device, (VkBuffer)(uintptr_t)h, mem, 0);
    char s[128];
    shape(r, s, sizeof(s));
    if (res != VK_SUCCESS) {
        if (mem) v->free_mem(v->device, mem, NULL);
        r->skip = 1; /* tried once */
        if (v->early_fail++ < NAMED)
            VKB_WARN("device %u: unboundmem bind: %s 0x%llx (%s) has no memory at %s %s, and the bridge could not back it (%d): left as is",
                     v->id, r->image ? "image" : "buffer", (unsigned long long)h, s, who(cmd), what, res);
        return;
    }
    r->state = ST_OURS;
    r->ours = H(mem);
    v->early_bytes += req.size;
    if (r->image) v->early_img++;
    else v->early_buf++;
    if (v->named_early++ < NAMED)
        VKB_WARN("device %u: unboundmem bind: %s 0x%llx (%s) had no memory at %s %s: bound to %llu bytes of the bridge's own memory (type %u), so "
                 "its writes land there, not at address 0; the app's own bind of it later is skipped and its contents stay in the bridge's "
                 "memory (an app that aliases or maps that memory does not see them) (%lu so far)",
                 v->id, r->image ? "image" : "buffer", (unsigned long long)h, s, who(cmd), what, (unsigned long long)req.size, type,
                 v->early_img + v->early_buf);
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *o)
{
    lf *v = find(d);
    VkResult r = v->create_image(d, ci, a, o);
    if (r == VK_SUCCESS && v->bind) {
        pthread_mutex_lock(&v->lock);
        lres *e = lm_put(&v->res, H(*o));
        if (e) {
            e->image = 1;
            e->skip = (ci->flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_DISJOINT_BIT | VK_IMAGE_CREATE_ALIAS_BIT)) ||
                      has_external(ci->pNext);
            e->format = ci->format, e->usage = ci->usage, e->w = ci->extent.width, e->h = ci->extent.height, e->d = ci->extent.depth;
        }
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *o)
{
    lf *v = find(d);
    VkResult r = v->create_buffer(d, ci, a, o);
    if (r == VK_SUCCESS && v->bind) {
        pthread_mutex_lock(&v->lock);
        lres *e = lm_put(&v->res, H(*o));
        if (e) {
            e->skip = (ci->flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT) || has_external(ci->pNext);
            e->usage = ci->usage, e->size = ci->size;
        }
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

/* the resource gone: our memory with it (after the driver's destroy) */
static uint64_t gone(lf *v, uint64_t h)
{
    if (!v->bind) return 0;
    pthread_mutex_lock(&v->lock);
    lres *r = lm_get(&v->res, h);
    uint64_t ours = r && r->state == ST_OURS ? r->ours : 0;
    lm_del(&v->res, h);
    pthread_mutex_unlock(&v->lock);
    return ours;
}

static VKAPI_ATTR void VKAPI_CALL lf_DestroyImage(VkDevice d, VkImage o, const VkAllocationCallbacks *a)
{
    lf *v = find(d);
    uint64_t ours = gone(v, H(o));
    v->destroy_image(d, o, a);
    if (ours) v->free_mem(d, (VkDeviceMemory)(uintptr_t)ours, NULL);
}

static VKAPI_ATTR void VKAPI_CALL lf_DestroyBuffer(VkDevice d, VkBuffer o, const VkAllocationCallbacks *a)
{
    lf *v = find(d);
    uint64_t ours = gone(v, H(o));
    v->destroy_buffer(d, o, a);
    if (ours) v->free_mem(d, (VkDeviceMemory)(uintptr_t)ours, NULL);
}

/* 1: the app's bind of h is skipped (we backed it); 0: passed on, h noted bound (lock held) */
static int app_bind(lf *v, uint64_t h, uint64_t mem, uint64_t off, uint32_t cmd)
{
    lres *r = lm_get(&v->res, h);
    if (!r) return 0;
    if (r->state != ST_OURS) {
        r->state = ST_APP;
        return 0;
    }
    v->skipped++;
    if (v->named_skip++ < NAMED) {
        char s[128];
        shape(r, s, sizeof(s));
        VKB_WARN("device %u: unboundmem bind: the app's %s of %s 0x%llx to memory 0x%llx offset %llu skipped: the bridge backed it at its first "
                 "view, descriptor or address (%s); its contents stay in the bridge's memory, the app's memory there is unused (%lu so far)",
                 v->id, vkb_cmd_names[cmd], r->image ? "image" : "buffer", (unsigned long long)h, (unsigned long long)mem,
                 (unsigned long long)off, s, v->skipped);
    }
    return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_BindImageMemory(VkDevice d, VkImage img, VkDeviceMemory mem, VkDeviceSize off)
{
    lf *v = find(d);
    if (v->bind) {
        pthread_mutex_lock(&v->lock);
        int skip = app_bind(v, H(img), H(mem), off, VKB_CMD_vkBindImageMemory);
        pthread_mutex_unlock(&v->lock);
        if (skip) return VK_SUCCESS;
    }
    return v->bind_image(d, img, mem, off);
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_BindBufferMemory(VkDevice d, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off)
{
    lf *v = find(d);
    if (v->bind) {
        pthread_mutex_lock(&v->lock);
        int skip = app_bind(v, H(buf), H(mem), off, VKB_CMD_vkBindBufferMemory);
        pthread_mutex_unlock(&v->lock);
        if (skip) return VK_SUCCESS;
    }
    return v->bind_buffer(d, buf, mem, off);
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *bi)
{
    lf *v = find(d);
    if (!v->bind) return v->bind_image2(d, n, bi);
    VkBindImageMemoryInfo local[16], *keep = n <= 16 ? local : malloc(n * sizeof(*keep));
    if (!keep) return v->bind_image2(d, n, bi);
    uint32_t k = 0;
    pthread_mutex_lock(&v->lock);
    for (uint32_t i = 0; i < n; i++)
        if (!app_bind(v, H(bi[i].image), H(bi[i].memory), bi[i].memoryOffset, VKB_CMD_vkBindImageMemory2)) keep[k++] = bi[i];
    pthread_mutex_unlock(&v->lock);
    VkResult r = k ? v->bind_image2(d, k, keep) : VK_SUCCESS;
    if (keep != local) free(keep);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *bi)
{
    lf *v = find(d);
    if (!v->bind) return v->bind_buffer2(d, n, bi);
    VkBindBufferMemoryInfo local[16], *keep = n <= 16 ? local : malloc(n * sizeof(*keep));
    if (!keep) return v->bind_buffer2(d, n, bi);
    uint32_t k = 0;
    pthread_mutex_lock(&v->lock);
    for (uint32_t i = 0; i < n; i++)
        if (!app_bind(v, H(bi[i].buffer), H(bi[i].memory), bi[i].memoryOffset, VKB_CMD_vkBindBufferMemory2)) keep[k++] = bi[i];
    pthread_mutex_unlock(&v->lock);
    VkResult r = k ? v->bind_buffer2(d, k, keep) : VK_SUCCESS;
    if (keep != local) free(keep);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                         VkImageView *o)
{
    lf *v = find(d);
    if (v->bind && ci) {
        pthread_mutex_lock(&v->lock);
        back_now(v, H(ci->image), VKB_CMD_vkCreateImageView, "vkCreateImageView");
        pthread_mutex_unlock(&v->lock);
    }
    return v->create_iview(d, ci, a, o);
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_CreateBufferView(VkDevice d, const VkBufferViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                          VkBufferView *o)
{
    lf *v = find(d);
    if (v->bind && ci) {
        pthread_mutex_lock(&v->lock);
        back_now(v, H(ci->buffer), VKB_CMD_vkCreateBufferView, "vkCreateBufferView");
        pthread_mutex_unlock(&v->lock);
    }
    return v->create_bview(d, ci, a, o);
}

static VKAPI_ATTR void VKAPI_CALL lf_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                         const VkCopyDescriptorSet *cp)
{
    lf *v = find(d);
    if (v->bind) {
        pthread_mutex_lock(&v->lock);
        for (uint32_t i = 0; i < nw; i++) {
            VkDescriptorType ty = w[i].descriptorType;
            if (!w[i].pBufferInfo || !(ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                                       ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC))
                continue;
            for (uint32_t j = 0; j < w[i].descriptorCount; j++)
                if (w[i].pBufferInfo[j].buffer) back_now(v, H(w[i].pBufferInfo[j].buffer), VKB_CMD_vkUpdateDescriptorSets, "vkUpdateDescriptorSets");
        }
        pthread_mutex_unlock(&v->lock);
    }
    v->update(d, nw, w, nc, cp);
}

static VKAPI_ATTR VkDeviceAddress VKAPI_CALL lf_GetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo *ai)
{
    lf *v = find(d);
    if (v->bind && ai) {
        pthread_mutex_lock(&v->lock);
        back_now(v, H(ai->buffer), VKB_CMD_vkGetBufferDeviceAddress, "vkGetBufferDeviceAddress");
        pthread_mutex_unlock(&v->lock);
    }
    return v->bda(d, ai);
}

/* ---------------------------------------------------------------- free */

static void free_line(lf *v, int end)
{
    VKB_INFO("device %u: unboundmem free%s: held %lu, released after the queues' work %lu, after the age cap %lu, at the MB cap %lu, "
             "memory low %lu, at the device's end %lu; held now %zu (%.1f MiB, most %.1f MiB)",
             v->id, end ? " at the end" : " (running totals)", v->n_held, v->r_work, v->r_age, v->r_cap, v->r_low, v->r_end, v->nheld,
             v->held_bytes / 1048576.0, v->held_most / 1048576.0);
}

/* let go of held entry i (lock held; the driver's free under the lock: frees are rare) */
static void release(lf *v, size_t i, unsigned long *why)
{
    lheld h = v->held[i];
    v->held[i] = v->held[--v->nheld];
    v->held_bytes -= h.size;
    (*why)++;
    v->free_mem(v->device, h.mem, NULL);
}

/* fences of our own read; held memory past every queue's work, its age or the cap let go (lock held) */
static void reap(lf *v)
{
    for (unsigned i = 0; i < v->nq; i++) {
        lqueue *q = &v->qs[i];
        if (q->pend && v->fence_status(v->device, q->fence) == VK_SUCCESS) {
            if (q->pend > q->covered) q->covered = q->pend;
            q->pend = 0;
            v->reset_fences(v->device, 1, &q->fence);
        }
    }
    uint64_t now = vkb_hitch_now();
    for (size_t i = 0; i < v->nheld;) {
        lheld *h = &v->held[i];
        int done = 1;
        for (unsigned k = 0; k < v->nq && done; k++) done = !v->qs[k].used || v->qs[k].covered >= h->gen;
        if (done) release(v, i, &v->r_work);
        else if (now - h->ns >= v->hold_ns) release(v, i, &v->r_age);
        else i++;
    }
    if (v->nheld && now - v->last_line_ns >= 10000000000ull) {
        v->last_line_ns = now;
        free_line(v, 0);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a,
                                                        VkDeviceMemory *o)
{
    lf *v = find(d);
    VkResult r = v->alloc(d, ai, a, o);
    if (r == VK_SUCCESS && v->free && !a) {
        pthread_mutex_lock(&v->lock);
        lmem *m = lm_put(&v->mem, H(*o));
        if (m) m->plain = (uint8_t)alloc_plain(ai->pNext), m->size = ai->allocationSize;
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL lf_FreeMemory(VkDevice d, VkDeviceMemory mem, const VkAllocationCallbacks *a)
{
    lf *v = find(d);
    if (!v->free || !mem || a) {
        v->free_mem(d, mem, a);
        return;
    }
    pthread_mutex_lock(&v->lock);
    lmem *m = lm_get(&v->mem, H(mem));
    int used = 0;
    for (unsigned i = 0; i < v->nq && !used; i++) used = v->qs[i].used;
    int hold = m && m->plain && used; /* no queue used yet: nothing of the GPU's can use it */
    uint64_t size = m ? m->size : 0;
    lm_del(&v->mem, H(mem));
    if (hold && vkb_mem_low()) {
        v->r_low++;
        hold = 0;
    }
    if (hold && v->nheld == v->capheld) {
        size_t nc = v->capheld ? v->capheld * 2 : 64;
        lheld *n = realloc(v->held, nc * sizeof(*n));
        if (n) v->held = n, v->capheld = nc;
        else hold = 0;
    }
    if (hold) {
        v->held[v->nheld++] = (lheld){mem, ++v->gen, vkb_hitch_now(), size};
        v->held_bytes += size;
        if (v->held_bytes > v->held_most) v->held_most = v->held_bytes;
        v->n_held++;
        if (v->named_hold++ < NAMED)
            VKB_INFO("device %u: unboundmem free: %s vkFreeMemory of 0x%llx (%llu bytes) held until the queue work submitted before it has "
                     "finished (%lu so far)", v->id, who(VKB_CMD_vkFreeMemory), (unsigned long long)H(mem), (unsigned long long)size, v->n_held);
        while (v->held_bytes > v->hold_cap && v->nheld > 1) { /* the oldest first */
            size_t o = 0;
            for (size_t i = 1; i < v->nheld; i++)
                if (v->held[i].gen < v->held[o].gen) o = i;
            release(v, o, &v->r_cap);
        }
        reap(v);
    }
    pthread_mutex_unlock(&v->lock);
    if (!hold) v->free_mem(d, mem, a);
}

/* the queue's record (lock held), made when the queue is got or first seen */
static lqueue *queue_of(lf *v, VkQueue q)
{
    for (unsigned i = 0; i < v->nq; i++)
        if (v->qs[i].q == q) return &v->qs[i];
    if (v->nq == LF_QUEUES) return NULL;
    lqueue *n = &v->qs[v->nq++];
    memset(n, 0, sizeof(*n));
    n->q = q;
    n->covered = v->gen;
    return n;
}

/* after the app's submission on q (inside its call: the queue is ours to use): a sentinel when frees are held */
static void after_submit(lf *v, VkQueue q, VkResult r)
{
    static __thread VkQueue known;
    if (known == q && !__atomic_load_n(&v->nheld, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&v->lock);
    lqueue *e = queue_of(v, q);
    if (e && !e->used) {
        e->used = 1;
        e->covered = v->gen; /* frees before its first work are past it */
    }
    if (e) known = q;
    if (e && r == VK_SUCCESS && v->nheld && !e->pend && v->gen > e->covered) {
        if (!e->fence) {
            VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (v->create_fence(v->device, &fci, NULL, &e->fence) != VK_SUCCESS) e->fence = VK_NULL_HANDLE;
        }
        if (e->fence && v->submit(q, 0, NULL, e->fence) == VK_SUCCESS) e->pend = v->gen;
    }
    if (v->nheld) reap(v);
    pthread_mutex_unlock(&v->lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    lf *v = find_q(q);
    if (!v) return g_submit(q, n, si, f);
    VkResult r = v->submit(q, n, si, f);
    if (v->free) after_submit(v, q, r);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    lf *v = find_q(q);
    if (!v) return g_submit2 ? g_submit2(q, n, si, f) : VK_ERROR_DEVICE_LOST;
    VkResult r = v->submit2(q, n, si, f);
    if (v->free) after_submit(v, q, r);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL lf_GetDeviceQueue(VkDevice d, uint32_t fam, uint32_t idx, VkQueue *q)
{
    lf *v = find(d);
    v->get_queue(d, fam, idx, q);
    if (q) note_q(v, *q);
}

static VKAPI_ATTR void VKAPI_CALL lf_GetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2 *info, VkQueue *q)
{
    lf *v = find(d);
    v->get_queue2(d, info, q);
    if (q) note_q(v, *q);
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_QueueWaitIdle(VkQueue q)
{
    lf *v = find_q(q);
    if (!v) return g_queue_idle(q);
    uint64_t g = 0;
    if (v->free) {
        pthread_mutex_lock(&v->lock);
        g = v->gen;
        pthread_mutex_unlock(&v->lock);
    }
    VkResult r = v->queue_idle(q);
    if (v->free && r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        lqueue *e = queue_of(v, q);
        if (e && g > e->covered) e->covered = g;
        if (v->nheld) reap(v);
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lf_DeviceWaitIdle(VkDevice d)
{
    lf *v = find(d);
    uint64_t g = 0;
    if (v->free) {
        pthread_mutex_lock(&v->lock);
        g = v->gen;
        pthread_mutex_unlock(&v->lock);
    }
    VkResult r = v->device_idle(d);
    if (v->free && r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        for (unsigned i = 0; i < v->nq; i++)
            if (g > v->qs[i].covered) v->qs[i].covered = g;
        if (v->nheld) reap(v);
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

/* the device goes: what is held is freed first (the app's destroy says the GPU is done), our fences too */
static VKAPI_ATTR void VKAPI_CALL lf_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a)
{
    lf *v = find(d);
    if (v) {
        pthread_mutex_lock(&v->lock);
        while (v->nheld) release(v, v->nheld - 1, &v->r_end);
        for (unsigned i = 0; i < v->nq; i++)
            if (v->qs[i].fence) v->destroy_fence(d, v->qs[i].fence, NULL), v->qs[i].fence = VK_NULL_HANDLE;
        /* our backing memory of images/buffers the app left alive goes with the device */
        for (size_t i = 0; i < v->res.cap; i++) {
            if (v->res.keys[i] < 2) continue;
            lres *r = (lres *)((char *)v->res.vals + i * v->res.vsize);
            if (r->state == ST_OURS && r->ours) v->free_mem(d, (VkDeviceMemory)(uintptr_t)r->ours, NULL), r->ours = 0;
        }
        pthread_mutex_unlock(&v->lock);
        pthread_mutex_lock(&g_lock); /* its queues forgotten: their handles may come back on another device */
        for (unsigned i = 0; i < g_nq;)
            if (g_q[i].v == v) g_q[i] = g_q[--g_nq];
            else i++;
        pthread_mutex_unlock(&g_lock);
    }
    v->destroy_device(d, a);
}

/* ---------------------------------------------------------------- install */

void vkb_unboundmem_device_init(vkb_srv_table *t)
{
    const char *e = vkb_srv_env("VKBRIDGE_UNBOUNDMEM");
    if (!e || !*e || !strcmp(e, "0") || !strcasecmp(e, "off")) return;
    int both = !strcmp(e, "1") || !strcasecmp(e, "both") || !strcasecmp(e, "bind,free") || !strcasecmp(e, "free,bind");
    int bind = both || !strcasecmp(e, "bind"), fr = both || !strcasecmp(e, "free");
    if (!bind && !fr) {
        VKB_WARN("unboundmem: VKBRIDGE_UNBOUNDMEM=%s not known (bind, free or both): off", e);
        return;
    }
    vkb_dispatch *r = &t->real;
    if (!r->vkCreateImage || !r->vkDestroyImage || !r->vkCreateBuffer || !r->vkDestroyBuffer || !r->vkAllocateMemory || !r->vkFreeMemory ||
        !r->vkBindImageMemory || !r->vkBindBufferMemory || !r->vkGetImageMemoryRequirements || !r->vkGetBufferMemoryRequirements ||
        !r->vkCreateImageView || !r->vkCreateBufferView || !r->vkUpdateDescriptorSets || !r->vkQueueSubmit || !r->vkQueueWaitIdle ||
        !r->vkDeviceWaitIdle || !r->vkCreateFence || !r->vkDestroyFence || !r->vkGetFenceStatus || !r->vkResetFences || !r->vkDestroyDevice ||
        !r->vkGetPhysicalDeviceMemoryProperties || !r->vkGetDeviceQueue) {
        VKB_WARN("unboundmem: the driver lacks an entry point the guards need: off");
        return;
    }
    lf *v = calloc(1, sizeof(*v));
    if (!v) return;
    v->device = t->device;
    v->id = t->id;
    v->bind = bind, v->free = fr;
    pthread_mutex_init(&v->lock, NULL);
    v->res.vsize = sizeof(lres), v->mem.vsize = sizeof(lmem);
    r->vkGetPhysicalDeviceMemoryProperties(t->physical, &v->mp);
    const char *mb = vkb_srv_env("VKBRIDGE_UNBOUNDMEM_HOLD_MB"), *ms = vkb_srv_env("VKBRIDGE_UNBOUNDMEM_HOLD_MS");
    v->hold_cap = (uint64_t)(mb && atol(mb) > 0 ? atol(mb) : 256) << 20;
    v->hold_ns = (uint64_t)(ms && atol(ms) > 0 ? atol(ms) : 2000) * 1000000ull;
    v->image_reqs = r->vkGetImageMemoryRequirements;
    v->buffer_reqs = r->vkGetBufferMemoryRequirements;
    v->create_fence = r->vkCreateFence;
    v->destroy_fence = r->vkDestroyFence;
    v->fence_status = r->vkGetFenceStatus;
    v->reset_fences = r->vkResetFences;
#define HOOK(fn, w, slot) \
    do { \
        v->slot = r->fn; \
        r->fn = w; \
    } while (0)
    HOOK(vkCreateImage, lf_CreateImage, create_image);
    HOOK(vkDestroyImage, lf_DestroyImage, destroy_image);
    HOOK(vkCreateBuffer, lf_CreateBuffer, create_buffer);
    HOOK(vkDestroyBuffer, lf_DestroyBuffer, destroy_buffer);
    HOOK(vkAllocateMemory, lf_AllocateMemory, alloc);
    HOOK(vkFreeMemory, lf_FreeMemory, free_mem);
    HOOK(vkBindImageMemory, lf_BindImageMemory, bind_image);
    HOOK(vkBindBufferMemory, lf_BindBufferMemory, bind_buffer);
    if (r->vkBindImageMemory2) HOOK(vkBindImageMemory2, lf_BindImageMemory2, bind_image2);
    if (r->vkBindBufferMemory2) HOOK(vkBindBufferMemory2, lf_BindBufferMemory2, bind_buffer2);
    HOOK(vkCreateImageView, lf_CreateImageView, create_iview);
    HOOK(vkCreateBufferView, lf_CreateBufferView, create_bview);
    HOOK(vkUpdateDescriptorSets, lf_UpdateDescriptorSets, update);
    if (r->vkGetBufferDeviceAddress) HOOK(vkGetBufferDeviceAddress, lf_GetBufferDeviceAddress, bda);
    HOOK(vkQueueSubmit, lf_QueueSubmit, submit);
    if (r->vkQueueSubmit2) HOOK(vkQueueSubmit2, lf_QueueSubmit2, submit2);
    HOOK(vkQueueWaitIdle, lf_QueueWaitIdle, queue_idle);
    HOOK(vkDeviceWaitIdle, lf_DeviceWaitIdle, device_idle);
    HOOK(vkDestroyDevice, lf_DestroyDevice, destroy_device);
    HOOK(vkGetDeviceQueue, lf_GetDeviceQueue, get_queue);
    if (r->vkGetDeviceQueue2) HOOK(vkGetDeviceQueue2, lf_GetDeviceQueue2, get_queue2);
#undef HOOK
    pthread_mutex_lock(&g_lock);
    if (!g_submit) g_submit = v->submit, g_submit2 = v->submit2, g_queue_idle = v->queue_idle;
    v->next = g_list;
    g_list = v;
    pthread_mutex_unlock(&g_lock);
    VKB_INFO("device %u: unboundmem on (VKBRIDGE_UNBOUNDMEM=%s): bind %s, free %s (held at most %llu MB and %llu ms; none while memory is low)",
             t->id, e, bind ? "on (images/buffers given a view, buffer descriptor or address with no memory bound are backed by the bridge's own "
                             "memory)" : "off",
             fr ? "on (frees of ordinary memory held until the queues' earlier work is done)" : "off", (unsigned long long)(v->hold_cap >> 20),
             (unsigned long long)(v->hold_ns / 1000000ull));
}

/* After the driver's vkDestroyDevice: the end's line, the tables freed. */
void vkb_unboundmem_device_destroy(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lock);
    lf **pp = &g_list, *v = NULL;
    while (*pp && (*pp)->device != t->device) pp = &(*pp)->next;
    if (*pp) v = *pp, *pp = v->next;
    pthread_mutex_unlock(&g_lock);
    if (!v) return;
    VKB_INFO("device %u: unboundmem at the end: bind: images %lu, buffers %lu (%llu KiB), app binds skipped %lu, failed %lu; free: held %lu (%.1f "
             "MiB most), released after the queues' work %lu, after the age cap %lu, at the MB cap %lu, memory low %lu, at the device's end %lu",
             v->id, v->early_img, v->early_buf, (unsigned long long)(v->early_bytes >> 10), v->skipped, v->early_fail, v->n_held,
             v->held_most / 1048576.0, v->r_work, v->r_age, v->r_cap, v->r_low, v->r_end);
    lm_free(&v->res), lm_free(&v->mem);
    free(v->held);
    pthread_mutex_destroy(&v->lock);
    free(v);
}
