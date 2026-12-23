/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * VKBRIDGE_RE8VA probe B (a diagnosis probe, off by default; on with VKBRIDGE_RE8VA=views, count or guard): descriptors
 * and addresses whose base the GPU would see as 0. Mali bakes a resource's GPU address into an image or buffer view when
 * the view is made and into a buffer descriptor when it is written, so a view or descriptor made while its image or
 * buffer has no memory bound, or kept after that memory is freed, sends the shader's writes to base 0 (or a stale
 * address) + offset: the TRANSLATION_FAULT Write at VA 0x4280 / 0x20200 / 0x89000 that Resident Evil Village gets on
 * a G615, and the fault storms on G720/G925 under vkd3d-proton. All CPU-side, at the very bottom of the device's
 * dispatch (beneath every layer: the bridge's own images, buffers and views are seen as well as the app's), counted:
 *   view  vkCreateImageView / vkCreateBufferView of an image or buffer with no memory bound (not sparse)
 *   desc  a buffer descriptor written (vkUpdateDescriptorSets) for a buffer with no memory bound, or whose memory is freed
 *   bda   vkGetBufferDeviceAddress of a buffer with no memory bound (and any address it gives below 1 MB)
 *   rebind a bind of an image or buffer that is bound already (its live views named)
 *   free  vkFreeMemory of memory that still has bound images/buffers with live views or written descriptors
 *   stale vkCmdBindDescriptorSets(2) of a set written with a descriptor of such freed memory (direct writes; a
 *         VkCopyDescriptorSet's source is not followed: vkd3d's CPU-heap -> GPU-heap copies are not seen)
 * Each kind names its first 8 (handle, shape, who made it: the app's request of that name, or the bridge inside
 * another request or on its own thread); a summary line when the counts change (at most every 10 s) and at the end.
 * Sparse images and buffers (no Mali driver in the logs has sparseBinding; vkd3d's reserved buffers are fully bound
 * by server_emu_sparse.c) are counted at creation and never reported unbound.
 * Cost when on: a hash insert per create/bind/view, a lookup per buffer descriptor written and per set bound.
 * Templates (vkUpdateDescriptorSetWithTemplate) are not read.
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

enum { K_VIEW, K_DESC, K_BDA, K_REBIND, K_FREE, K_STALE, K_LOW, K_SPARSE, NK };
static const char *const k_name[NK] = {"view", "desc", "bda", "rebind", "free", "stale", "bda-low", "sparse"};

/* ---------------------------------------------------------------- an open-addressing map u64 -> record */
typedef struct {
    uint64_t *keys; /* 0: empty, 1: deleted */
    void *vals;
    size_t cap, n, used, vsize;
} vmap;

static uint64_t mix(uint64_t h)
{
    h ^= h >> 33, h *= 0xff51afd7ed558ccdull, h ^= h >> 33;
    return h;
}

static void *vm_get(vmap *m, uint64_t k)
{
    if (!m->cap || k < 2) return NULL;
    for (size_t i = mix(k) & (m->cap - 1), j = 0; j < m->cap; j++, i = (i + 1) & (m->cap - 1)) {
        if (m->keys[i] == 0) return NULL;
        if (m->keys[i] == k) return (char *)m->vals + i * m->vsize;
    }
    return NULL;
}

static int vm_grow(vmap *m)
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

/* the record of k, zeroed when new (NULL out of memory) */
static void *vm_put(vmap *m, uint64_t k)
{
    void *v = vm_get(m, k);
    if (v || k < 2) return v;
    if ((m->used + 1) * 4 >= m->cap * 3 && !vm_grow(m)) return NULL;
    size_t i = mix(k) & (m->cap - 1);
    while (m->keys[i] >= 2) i = (i + 1) & (m->cap - 1);
    if (m->keys[i] == 0) m->used++;
    m->keys[i] = k;
    m->n++;
    v = (char *)m->vals + i * m->vsize;
    memset(v, 0, m->vsize);
    return v;
}

static void vm_del(vmap *m, uint64_t k)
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

static void vm_free(vmap *m)
{
    free(m->keys), free(m->vals);
    memset(m, 0, sizeof(*m));
}

/* ---------------------------------------------------------------- records */
typedef struct {
    uint8_t image, sparse, bound, creator_kind;
    uint16_t creator_cmd; /* command id + 1 of the request it was made in (0: none) */
    uint32_t views, descs; /* live views; descriptor writes since its bind */
    uint32_t memgen;
    uint64_t mem;
    uint32_t format, usage, w, h, d;
    uint64_t size;
    uint64_t sets[2]; /* descriptor sets it was written into (the first two) */
} vres;

typedef struct {
    uint32_t gen;
} vmem;

typedef struct {
    uint64_t res;
} vview;

typedef struct {
    uint8_t stale;
} vset;

typedef struct vacheck {
    VkDevice device;
    unsigned id;
    pthread_mutex_t lock;
    vmap res, mem, view, set;
    uint32_t gen;
    unsigned long n[NK], told[NK];
    unsigned named[NK];
    uint64_t last_ns;
    struct vacheck *next;
    /* the driver's own entry points beneath */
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
    PFN_vkCreateImageView create_iview;
    PFN_vkDestroyImageView destroy_iview;
    PFN_vkCreateBufferView create_bview;
    PFN_vkDestroyBufferView destroy_bview;
    PFN_vkUpdateDescriptorSets update;
    PFN_vkGetBufferDeviceAddress bda;
    PFN_vkCmdBindDescriptorSets bind_sets;
    PFN_vkCmdBindDescriptorSets2 bind_sets2;
    PFN_vkFreeDescriptorSets free_sets;
} vacheck;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static vacheck *g_list;
/* the driver's set binds, for a command buffer recorded where no device table is current */
static PFN_vkCmdBindDescriptorSets g_bind_sets;
static PFN_vkCmdBindDescriptorSets2 g_bind_sets2;

static vacheck *find(VkDevice d)
{
    pthread_mutex_lock(&g_lock);
    vacheck *v = g_list;
    while (v && v->device != d) v = v->next;
    pthread_mutex_unlock(&g_lock);
    return v; /* lives until its device is destroyed, after the device's last call */
}

#define H(x) ((uint64_t)(uintptr_t)(x))

static const char *cmd_name(uint32_t cmd1)
{
    return cmd1 && cmd1 - 1 < VKB_CMD_COUNT && vkb_cmd_names[cmd1 - 1] ? vkb_cmd_names[cmd1 - 1] : "?";
}

/* who is calling: "the app's <request>" when the running request is that call, else the bridge's */
static void who(uint32_t own_cmd, char *b, size_t n)
{
    uint32_t r = vkb_srv_running_cmd();
    if (!r) snprintf(b, n, "the bridge (its own thread)");
    else if (r - 1 == own_cmd) snprintf(b, n, "the app's %s", cmd_name(r));
    else snprintf(b, n, "the bridge, inside the app's %s", cmd_name(r));
}

static void shape(const vres *r, char *b, size_t n)
{
    if (!r) snprintf(b, n, "(not known: made before the probe, or not by this device)");
    else if (r->image)
        snprintf(b, n, "image %ux%ux%u format %u usage 0x%x%s, made by %s%s", r->w, r->h, r->d, r->format, r->usage, r->sparse ? " sparse" : "",
                 r->creator_kind ? "the bridge" : "the app", r->creator_cmd ? "" : " (own thread)");
    else
        snprintf(b, n, "buffer %llu bytes usage 0x%x%s, made by %s%s", (unsigned long long)r->size, r->usage, r->sparse ? " sparse" : "",
                 r->creator_kind ? "the bridge" : "the app", r->creator_cmd ? "" : " (own thread)");
}

static void summary(vacheck *v, int end)
{
    char b[512];
    size_t o = 0;
    int changed = 0;
    for (int k = 0; k < NK; k++) changed |= v->n[k] != v->told[k];
    if (!end && !changed) return;
    for (int k = 0; k < NK; k++) {
        o += (size_t)snprintf(b + o, sizeof(b) - o, "%s%s %lu", k ? ", " : "", k_name[k], v->n[k]);
        v->told[k] = v->n[k];
        if (o >= sizeof(b)) break;
    }
    VKB_INFO("device %u: re8va views%s: %s (images/buffers tracked %zu, views %zu)", v->id, end ? " at the end" : " (running totals)", b,
             v->res.n, v->view.n);
}

/* one counted event (lock held); the first NAMED of a kind get a line */
static void hit(vacheck *v, int k, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void hit(vacheck *v, int k, const char *fmt, ...)
{
    v->n[k]++;
    if (v->named[k] < NAMED) {
        v->named[k]++;
        char b[600];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(b, sizeof(b), fmt, ap);
        va_end(ap);
        VKB_WARN("device %u: re8va views: %s %u of %d named: %s", v->id, k_name[k], v->named[k], NAMED, b);
    }
    uint64_t now = vkb_hitch_now();
    if (now - v->last_ns >= 10000000000ull) {
        v->last_ns = now;
        summary(v, 0);
    }
}

static int mem_alive(vacheck *v, const vres *r)
{
    vmem *m = r->bound ? vm_get(&v->mem, r->mem) : NULL;
    return m && m->gen == r->memgen;
}

static void made(vacheck *v, uint64_t h, int image, int sparse, uint32_t cmd, uint32_t format, uint32_t usage, uint32_t w, uint32_t hh,
                 uint32_t d, uint64_t size)
{
    uint32_t r1 = vkb_srv_running_cmd();
    vres *r = vm_put(&v->res, h);
    if (!r) return;
    r->image = (uint8_t)image, r->sparse = (uint8_t)sparse;
    r->creator_kind = r1 && r1 - 1 == cmd ? 0 : 1;
    r->creator_cmd = (uint16_t)r1;
    r->format = format, r->usage = usage, r->w = w, r->h = hh, r->d = d, r->size = size;
    if (sparse) v->n[K_SPARSE]++;
}

static void bound(vacheck *v, uint64_t h, uint64_t mem, uint32_t cmd)
{
    vres *r = vm_get(&v->res, h);
    if (!r) return;
    if (r->bound) { /* a view made before the first bind is the view kind's, not counted again here */
        char b[160], s[220];
        who(cmd, b, sizeof(b));
        shape(r, s, sizeof(s));
        hit(v, K_REBIND, "0x%llx (%s) bound to memory 0x%llx by %s while %swith %u live view(s)", (unsigned long long)h, s,
            (unsigned long long)mem, b, r->bound ? "bound already, " : "", r->views);
    }
    vmem *m = vm_get(&v->mem, mem);
    r->bound = 1, r->mem = mem, r->memgen = m ? m->gen : 0, r->descs = 0;
}

/* ---------------------------------------------------------------- the hooks */
static VKAPI_ATTR VkResult VKAPI_CALL va_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *o)
{
    vacheck *v = find(d);
    VkResult r = v->create_image(d, ci, a, o);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        made(v, H(*o), 1, (ci->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) != 0, VKB_CMD_vkCreateImage, ci->format, ci->usage,
             ci->extent.width, ci->extent.height, ci->extent.depth, 0);
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL va_DestroyImage(VkDevice d, VkImage o, const VkAllocationCallbacks *a)
{
    vacheck *v = find(d);
    pthread_mutex_lock(&v->lock);
    vm_del(&v->res, H(o));
    pthread_mutex_unlock(&v->lock);
    v->destroy_image(d, o, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL va_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *o)
{
    vacheck *v = find(d);
    VkResult r = v->create_buffer(d, ci, a, o);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        made(v, H(*o), 0, (ci->flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT) != 0, VKB_CMD_vkCreateBuffer, 0, ci->usage, 0, 0, 0, ci->size);
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL va_DestroyBuffer(VkDevice d, VkBuffer o, const VkAllocationCallbacks *a)
{
    vacheck *v = find(d);
    pthread_mutex_lock(&v->lock);
    vm_del(&v->res, H(o));
    pthread_mutex_unlock(&v->lock);
    v->destroy_buffer(d, o, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL va_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a,
                                                        VkDeviceMemory *o)
{
    vacheck *v = find(d);
    VkResult r = v->alloc(d, ai, a, o);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        vmem *m = vm_put(&v->mem, H(*o));
        if (m) m->gen = ++v->gen;
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL va_FreeMemory(VkDevice d, VkDeviceMemory mem, const VkAllocationCallbacks *a)
{
    vacheck *v = find(d);
    pthread_mutex_lock(&v->lock);
    vmem *m = vm_get(&v->mem, H(mem));
    if (m) {
        uint32_t gen = m->gen;
        unsigned long res = 0, views = 0, descs = 0;
        vres *first = NULL;
        uint64_t first_h = 0;
        /* the images/buffers still bound to it (a walk of the table: frees are rare next to draws) */
        for (size_t i = 0; i < v->res.cap; i++) {
            if (v->res.keys[i] < 2) continue;
            vres *r = (vres *)((char *)v->res.vals + i * v->res.vsize);
            if (!r->bound || r->mem != H(mem) || r->memgen != gen || (!r->views && !r->descs)) continue;
            res++, views += r->views, descs += r->descs;
            if (!first) first = r, first_h = v->res.keys[i];
            for (int s = 0; s < 2; s++) {
                vset *st = r->sets[s] ? vm_put(&v->set, r->sets[s]) : NULL;
                if (st) st->stale = 1;
            }
        }
        if (res) {
            char b[160], s[220];
            who(VKB_CMD_vkFreeMemory, b, sizeof(b));
            shape(first, s, sizeof(s));
            hit(v, K_FREE, "memory 0x%llx freed by %s under %lu image(s)/buffer(s) with %lu live view(s) and %lu descriptor write(s); first 0x%llx (%s)",
                (unsigned long long)H(mem), b, res, views, descs, (unsigned long long)first_h, s);
        }
        vm_del(&v->mem, H(mem));
    }
    pthread_mutex_unlock(&v->lock);
    v->free_mem(d, mem, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL va_BindImageMemory(VkDevice d, VkImage img, VkDeviceMemory mem, VkDeviceSize off)
{
    vacheck *v = find(d);
    VkResult r = v->bind_image(d, img, mem, off);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        bound(v, H(img), H(mem), VKB_CMD_vkBindImageMemory);
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL va_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *bi)
{
    vacheck *v = find(d);
    VkResult r = v->bind_image2(d, n, bi);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        for (uint32_t i = 0; i < n; i++)
            if (bi[i].memory) bound(v, H(bi[i].image), H(bi[i].memory), VKB_CMD_vkBindImageMemory2);
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL va_BindBufferMemory(VkDevice d, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off)
{
    vacheck *v = find(d);
    VkResult r = v->bind_buffer(d, buf, mem, off);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        bound(v, H(buf), H(mem), VKB_CMD_vkBindBufferMemory);
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL va_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *bi)
{
    vacheck *v = find(d);
    VkResult r = v->bind_buffer2(d, n, bi);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        for (uint32_t i = 0; i < n; i++) bound(v, H(bi[i].buffer), H(bi[i].memory), VKB_CMD_vkBindBufferMemory2);
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

/* a view's resource checked as the view is made (lock held); the view noted */
static void view_made(vacheck *v, uint64_t view, uint64_t res, uint32_t cmd, const char *what)
{
    vres *r = vm_get(&v->res, res);
    if (r && !r->sparse && (!r->bound || !mem_alive(v, r))) {
        char b[160], s[220];
        who(cmd, b, sizeof(b));
        shape(r, s, sizeof(s));
        hit(v, K_VIEW, "%s 0x%llx made by %s of 0x%llx (%s) %s", what, (unsigned long long)view, b, (unsigned long long)res, s,
            r->bound ? "whose memory is freed" : "with no memory bound");
    }
    if (r) r->views++;
    vview *vv = vm_put(&v->view, view);
    if (vv) vv->res = res;
}

static void view_gone(vacheck *v, uint64_t view)
{
    vview *vv = vm_get(&v->view, view);
    if (!vv) return;
    vres *r = vm_get(&v->res, vv->res);
    if (r && r->views) r->views--;
    vm_del(&v->view, view);
}

static VKAPI_ATTR VkResult VKAPI_CALL va_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                         VkImageView *o)
{
    vacheck *v = find(d);
    VkResult r = v->create_iview(d, ci, a, o);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        view_made(v, H(*o), H(ci->image), VKB_CMD_vkCreateImageView, "image view");
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL va_DestroyImageView(VkDevice d, VkImageView o, const VkAllocationCallbacks *a)
{
    vacheck *v = find(d);
    pthread_mutex_lock(&v->lock);
    view_gone(v, H(o));
    pthread_mutex_unlock(&v->lock);
    v->destroy_iview(d, o, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL va_CreateBufferView(VkDevice d, const VkBufferViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                          VkBufferView *o)
{
    vacheck *v = find(d);
    VkResult r = v->create_bview(d, ci, a, o);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&v->lock);
        view_made(v, H(*o), H(ci->buffer), VKB_CMD_vkCreateBufferView, "buffer view");
        pthread_mutex_unlock(&v->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL va_DestroyBufferView(VkDevice d, VkBufferView o, const VkAllocationCallbacks *a)
{
    vacheck *v = find(d);
    pthread_mutex_lock(&v->lock);
    view_gone(v, H(o));
    pthread_mutex_unlock(&v->lock);
    v->destroy_bview(d, o, a);
}

static void note_set(vres *r, uint64_t set)
{
    r->descs++;
    if (r->sets[0] == set || r->sets[1] == set) return;
    if (!r->sets[0]) r->sets[0] = set;
    else if (!r->sets[1]) r->sets[1] = set;
}

static VKAPI_ATTR void VKAPI_CALL va_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                         const VkCopyDescriptorSet *cp)
{
    vacheck *v = find(d);
    pthread_mutex_lock(&v->lock);
    for (uint32_t i = 0; i < nw; i++) {
        VkDescriptorType ty = w[i].descriptorType;
        uint64_t set = H(w[i].dstSet);
        int buf = ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                  ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        int img = ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                  ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || ty == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        int texel = ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        for (uint32_t j = 0; j < w[i].descriptorCount; j++) {
            uint64_t res = 0;
            if (buf && w[i].pBufferInfo) res = H(w[i].pBufferInfo[j].buffer);
            else if ((img && w[i].pImageInfo) || (texel && w[i].pTexelBufferView)) {
                uint64_t view = img ? H(w[i].pImageInfo[j].imageView) : H(w[i].pTexelBufferView[j]);
                vview *vv = view ? vm_get(&v->view, view) : NULL;
                res = vv ? vv->res : 0;
            }
            vres *r = res ? vm_get(&v->res, res) : NULL;
            if (!r) continue;
            note_set(r, set);
            if (buf && !r->sparse && (!r->bound || !mem_alive(v, r))) {
                char b[160], s[220];
                who(VKB_CMD_vkUpdateDescriptorSets, b, sizeof(b));
                shape(r, s, sizeof(s));
                hit(v, K_DESC, "type %d descriptor written by %s into set 0x%llx binding %u element %u: buffer 0x%llx (%s) %s", ty, b,
                    (unsigned long long)set, w[i].dstBinding, w[i].dstArrayElement + j, (unsigned long long)res, s,
                    r->bound ? "whose memory is freed" : "with no memory bound");
            }
        }
        /* a set written again keeps its stale mark: other elements may still hold the old descriptors */
    }
    pthread_mutex_unlock(&v->lock);
    v->update(d, nw, w, nc, cp);
}

static VKAPI_ATTR VkDeviceAddress VKAPI_CALL va_GetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo *ai)
{
    vacheck *v = find(d);
    VkDeviceAddress a = v->bda(d, ai);
    pthread_mutex_lock(&v->lock);
    vres *r = vm_get(&v->res, H(ai->buffer));
    if (r && !r->sparse && (!r->bound || !mem_alive(v, r))) {
        char b[160], s[220];
        who(VKB_CMD_vkGetBufferDeviceAddress, b, sizeof(b));
        shape(r, s, sizeof(s));
        hit(v, K_BDA, "address 0x%llx of buffer 0x%llx (%s) asked by %s %s", (unsigned long long)a, (unsigned long long)H(ai->buffer), s, b,
            r->bound ? "after its memory was freed" : "with no memory bound");
    }
    if (a < 0x100000ull) {
        char b[160];
        who(VKB_CMD_vkGetBufferDeviceAddress, b, sizeof(b));
        hit(v, K_LOW, "the driver gave address 0x%llx (below 1 MB) for buffer 0x%llx, asked by %s", (unsigned long long)a,
            (unsigned long long)H(ai->buffer), b);
    }
    pthread_mutex_unlock(&v->lock);
    return a;
}

static void sets_bound(vacheck *v, uint32_t n, const VkDescriptorSet *sets)
{
    if (!v->set.n) return; /* no set marked: the common case, one compare */
    pthread_mutex_lock(&v->lock);
    for (uint32_t i = 0; i < n; i++) {
        vset *st = vm_get(&v->set, H(sets[i]));
        if (st && st->stale == 1) {
            st->stale = 2; /* named once per set */
            hit(v, K_STALE, "set 0x%llx bound (index %u) holding descriptors of freed memory", (unsigned long long)H(sets[i]), i);
        }
    }
    pthread_mutex_unlock(&v->lock);
}

static VKAPI_ATTR void VKAPI_CALL va_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first,
                                                          uint32_t n, const VkDescriptorSet *sets, uint32_t nd, const uint32_t *dyn)
{
    vkb_srv_table *t = vkb_srv_current_table();
    vacheck *v = t ? find(t->device) : NULL;
    if (v) sets_bound(v, n, sets);
    (v ? v->bind_sets : g_bind_sets)(cb, bp, l, first, n, sets, nd, dyn);
}

static VKAPI_ATTR void VKAPI_CALL va_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info)
{
    vkb_srv_table *t = vkb_srv_current_table();
    vacheck *v = t ? find(t->device) : NULL;
    if (v) sets_bound(v, info->descriptorSetCount, info->pDescriptorSets);
    (v ? v->bind_sets2 : g_bind_sets2)(cb, info);
}

static VKAPI_ATTR VkResult VKAPI_CALL va_FreeDescriptorSets(VkDevice d, VkDescriptorPool p, uint32_t n, const VkDescriptorSet *sets)
{
    vacheck *v = find(d);
    pthread_mutex_lock(&v->lock);
    for (uint32_t i = 0; i < n; i++) vm_del(&v->set, H(sets[i]));
    pthread_mutex_unlock(&v->lock);
    return v->free_sets(d, p, n, sets);
}

/* ---------------------------------------------------------------- install */
static int on_env(void)
{
    const char *e = vkb_srv_env("VKBRIDGE_RE8VA");
    return e && (!strcasecmp(e, "views") || !strcasecmp(e, "count") || !strcasecmp(e, "guard"));
}

void vkb_vacheck_device_init(vkb_srv_table *t)
{
    vkb_dispatch *r = &t->real;
    if (!on_env()) return;
    if (!r->vkCreateImage || !r->vkDestroyImage || !r->vkCreateBuffer || !r->vkDestroyBuffer || !r->vkAllocateMemory || !r->vkFreeMemory ||
        !r->vkBindImageMemory || !r->vkBindBufferMemory || !r->vkCreateImageView || !r->vkDestroyImageView || !r->vkCreateBufferView ||
        !r->vkDestroyBufferView || !r->vkUpdateDescriptorSets || !r->vkCmdBindDescriptorSets || !r->vkFreeDescriptorSets) {
        VKB_WARN("re8va views: the driver lacks an entry point the probe needs: off");
        return;
    }
    vacheck *v = calloc(1, sizeof(*v));
    if (!v) return;
    v->device = t->device;
    v->id = t->id;
    pthread_mutex_init(&v->lock, NULL);
    v->res.vsize = sizeof(vres), v->mem.vsize = sizeof(vmem), v->view.vsize = sizeof(vview), v->set.vsize = sizeof(vset);
#define HOOK(fn, w, slot) \
    do { \
        v->slot = r->fn; \
        r->fn = w; \
    } while (0)
    HOOK(vkCreateImage, va_CreateImage, create_image);
    HOOK(vkDestroyImage, va_DestroyImage, destroy_image);
    HOOK(vkCreateBuffer, va_CreateBuffer, create_buffer);
    HOOK(vkDestroyBuffer, va_DestroyBuffer, destroy_buffer);
    HOOK(vkAllocateMemory, va_AllocateMemory, alloc);
    HOOK(vkFreeMemory, va_FreeMemory, free_mem);
    HOOK(vkBindImageMemory, va_BindImageMemory, bind_image);
    HOOK(vkBindBufferMemory, va_BindBufferMemory, bind_buffer);
    if (r->vkBindImageMemory2) HOOK(vkBindImageMemory2, va_BindImageMemory2, bind_image2);
    if (r->vkBindBufferMemory2) HOOK(vkBindBufferMemory2, va_BindBufferMemory2, bind_buffer2);
    HOOK(vkCreateImageView, va_CreateImageView, create_iview);
    HOOK(vkDestroyImageView, va_DestroyImageView, destroy_iview);
    HOOK(vkCreateBufferView, va_CreateBufferView, create_bview);
    HOOK(vkDestroyBufferView, va_DestroyBufferView, destroy_bview);
    HOOK(vkUpdateDescriptorSets, va_UpdateDescriptorSets, update);
    if (r->vkGetBufferDeviceAddress) HOOK(vkGetBufferDeviceAddress, va_GetBufferDeviceAddress, bda);
    HOOK(vkCmdBindDescriptorSets, va_CmdBindDescriptorSets, bind_sets);
    if (r->vkCmdBindDescriptorSets2) HOOK(vkCmdBindDescriptorSets2, va_CmdBindDescriptorSets2, bind_sets2);
    HOOK(vkFreeDescriptorSets, va_FreeDescriptorSets, free_sets);
#undef HOOK
    pthread_mutex_lock(&g_lock);
    if (!g_bind_sets) g_bind_sets = v->bind_sets;
    if (!g_bind_sets2) g_bind_sets2 = v->bind_sets2;
    v->next = g_list;
    g_list = v;
    pthread_mutex_unlock(&g_lock);
    VKB_INFO("device %u: re8va views on (VKBRIDGE_RE8VA=%s): views, descriptors and device addresses of images/buffers with no memory "
             "bound or freed memory counted (the first %d of each kind named)", t->id, vkb_srv_env("VKBRIDGE_RE8VA"), NAMED);
}

/* After the driver's vkDestroyDevice is no longer reachable through these hooks: the end's line, the tables freed. */
void vkb_vacheck_device_destroy(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lock);
    vacheck **pp = &g_list, *v = NULL;
    while (*pp && (*pp)->device != t->device) pp = &(*pp)->next;
    if (*pp) v = *pp, *pp = v->next;
    pthread_mutex_unlock(&g_lock);
    if (!v) return;
    pthread_mutex_lock(&v->lock);
    summary(v, 1);
    pthread_mutex_unlock(&v->lock);
    vm_free(&v->res), vm_free(&v->mem), vm_free(&v->view), vm_free(&v->set);
    pthread_mutex_destroy(&v->lock);
    free(v);
}
