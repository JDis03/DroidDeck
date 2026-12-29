/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Two answers the client keeps for Steam's Big Picture UI (Chromium's GPU process, ANGLE over Zink), which draws one frame at a
 * time and asks the server the same things in every one (x826b uiD server log, 'round trip split', per 10 s per webhelper
 * process: vkGetMemoryFdKHR 1,107-3,053 of the same few memories, with vkGetSemaphoreFdKHR and vkImportSemaphoreFdKHR half as
 * many each: Zink attaching each frame's sync file to the dma-buf; vkGetPhysicalDeviceImageFormatProperties2 up to 917 while
 * pages change, ~0.05-0.13 ms each on the server alone).
 *
 *   Image format answers by the whole query: the physical device, every field of VkPhysicalDeviceImageFormatInfo2, every input
 *   struct's contents (external memory, DRM modifier with its queue families where concurrent, format list, stencil usage,
 *   compression control, view type) and which output structs the caller chained. A chain with any other struct, input or
 *   output, is asked every time. Kept: the result (VK_ERROR_FORMAT_NOT_SUPPORTED too; other errors are asked again), the
 *   image format properties, and of each output struct the bytes the answer wrote (a byte the answer left as the caller had
 *   it is left as the next caller has it). physdev.c's older cache keeps the simple shapes; this one only those it refuses.
 *   The answers of an instance's physical devices go with vkDestroyInstance.
 *
 *   vkGetMemoryFdKHR(DMA_BUF or OPAQUE_FD) by (device, memory, handle type): the first export's fd is kept (a dup) and later
 *   calls get a dup of it. Every export of one memory is the same file on the server today (server_memory.c exp_GetMemoryFdKHR
 *   and server_dmabuf_ahb.c dab_GetMemoryFdKHR dup the memory's one dma-buf; OPAQUE_FD is that dma-buf, server_opaque.c; the
 *   driver's own dma-buf export is the buffer object's one dma-buf) and a new fd of the same file is what a further export
 *   gives. The kept fd is closed at vkFreeMemory of that memory and at vkDestroyDevice. An export that was in flight while any
 *   memory was freed is not kept (a freed and reallocated handle value can never meet an older memory's fd). At most
 *   UIC_MAX_FDS kept fds per process; beyond them exports are asked every time.
 *
 * VKBRIDGE_UICACHE=0 (read once): neither kept, every query and export a round trip as before. One mutex per cache, never held
 * across a server call.
 */
#define _GNU_SOURCE
#include "vkb_client.h"

#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int vkb_uicache_on(void)
{
    static int v = -1;
    int cur = __atomic_load_n(&v, __ATOMIC_RELAXED);
    if (cur >= 0) return cur;
    const char *e = getenv("VKBRIDGE_UICACHE");
    cur = !(e && *e == '0');
    __atomic_store_n(&v, cur, __ATOMIC_RELAXED);
    return cur;
}

static uint64_t uic_fd_hits, uic_fmt_hits;

static void note_hit(uint64_t *counter)
{
    uint64_t n = __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
    if (n == 1 || (n >= 1024 && (n & (n - 1)) == 0))
        VKB_INFO("ui cache: %llu memory fd(s) and %llu image format answer(s) given from the client's cache so far (VKBRIDGE_UICACHE=0: "
                 "asked every time)",
                 (unsigned long long)__atomic_load_n(&uic_fd_hits, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&uic_fmt_hits, __ATOMIC_RELAXED));
}

/* ------------------------------------------------------------------ image format answers */

#define UIC_FMT_BUCKETS 512
#define UIC_FMT_MAX 4096

typedef struct uic_fmt {
    struct uic_fmt *next;
    VkPhysicalDevice pd;
    uint32_t key_len, out_len;
    VkResult r;
    VkImageFormatProperties props;
    uint8_t *key;   /* key_len bytes */
    uint8_t *out;   /* out_len bytes of the output structs' bodies, then out_len bytes of mask (1 = the answer wrote it) */
} uic_fmt;

static uic_fmt *fmt_buckets[UIC_FMT_BUCKETS];
static unsigned fmt_count;
static pthread_mutex_t fmt_lock = PTHREAD_MUTEX_INITIALIZER;

static void kput(vkb_uic_query *q, const void *p, size_t n)
{
    if (q->bad) return;
    if (q->key_len + n > sizeof(q->key)) {
        q->bad = 1;
        return;
    }
    memcpy(q->key + q->key_len, p, n);
    q->key_len += (uint32_t)n;
}
#define KPUT(q, v)                                                                                                                         \
    do {                                                                                                                                   \
        __typeof__(v) v_ = (v);                                                                                                            \
        kput(q, &v_, sizeof(v_));                                                                                                          \
    } while (0)

/* The output structs whose bodies are kept: plain data after sType and pNext. 0 = not one. */
static size_t out_body(VkStructureType t)
{
    size_t h = sizeof(VkBaseOutStructure), s;
    switch (t) {
    case VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES: s = sizeof(VkExternalImageFormatProperties); break;
    case VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES: s = sizeof(VkSamplerYcbcrConversionImageFormatProperties); break;
    case VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT: s = sizeof(VkImageCompressionPropertiesEXT); break;
    case VK_STRUCTURE_TYPE_HOST_IMAGE_COPY_DEVICE_PERFORMANCE_QUERY: s = sizeof(VkHostImageCopyDevicePerformanceQuery); break;
    case VK_STRUCTURE_TYPE_FILTER_CUBIC_IMAGE_VIEW_IMAGE_FORMAT_PROPERTIES_EXT: s = sizeof(VkFilterCubicImageViewImageFormatPropertiesEXT); break;
    case VK_STRUCTURE_TYPE_TEXTURE_LOD_GATHER_FORMAT_PROPERTIES_AMD: s = sizeof(VkTextureLODGatherFormatPropertiesAMD); break;
    default: return 0;
    }
    return s - h;
}

/* The query's key into q (q->bad: not kept). The output structs' bodies as the caller passed them go to q->before. */
static void fmt_key(vkb_uic_query *q, VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2 *info, const VkImageFormatProperties2 *props)
{
    memset(q, 0, offsetof(vkb_uic_query, key));
    KPUT(q, (uint64_t)(uintptr_t)pd);
    KPUT(q, (uint32_t)info->format);
    KPUT(q, (uint32_t)info->type);
    KPUT(q, (uint32_t)info->tiling);
    KPUT(q, (uint32_t)info->usage);
    KPUT(q, (uint32_t)info->flags);
    uint64_t seen = 0; /* one of each struct: a second is not a valid chain, asked as it is */
    for (const VkBaseInStructure *b = info->pNext; b && !q->bad; b = b->pNext) {
        uint64_t bit;
        KPUT(q, (uint32_t)b->sType);
        switch (b->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO:
            bit = 1;
            KPUT(q, (uint32_t)((const VkPhysicalDeviceExternalImageFormatInfo *)b)->handleType);
            break;
        case VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO:
            bit = 2;
            KPUT(q, (uint32_t)((const VkImageStencilUsageCreateInfo *)b)->stencilUsage);
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT: {
            const VkPhysicalDeviceImageDrmFormatModifierInfoEXT *m = (const void *)b;
            bit = 4;
            KPUT(q, (uint64_t)m->drmFormatModifier);
            KPUT(q, (uint32_t)m->sharingMode);
            /* the queue families count only for concurrent sharing (the spec ignores them otherwise) */
            if (m->sharingMode == VK_SHARING_MODE_CONCURRENT) {
                KPUT(q, (uint32_t)m->queueFamilyIndexCount);
                if (m->queueFamilyIndexCount && !m->pQueueFamilyIndices) q->bad = 1;
                else if (m->queueFamilyIndexCount) kput(q, m->pQueueFamilyIndices, (size_t)m->queueFamilyIndexCount * sizeof(uint32_t));
            }
            break;
        }
        case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO: {
            const VkImageFormatListCreateInfo *l = (const void *)b;
            bit = 8;
            KPUT(q, (uint32_t)l->viewFormatCount);
            if (l->viewFormatCount && !l->pViewFormats) q->bad = 1;
            else if (l->viewFormatCount) kput(q, l->pViewFormats, (size_t)l->viewFormatCount * sizeof(VkFormat));
            break;
        }
        case VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT: {
            const VkImageCompressionControlEXT *c = (const void *)b;
            bit = 16;
            KPUT(q, (uint32_t)c->flags);
            KPUT(q, (uint32_t)c->compressionControlPlaneCount);
            /* the per-plane rates count only for explicit fixed-rate compression */
            if (c->flags == VK_IMAGE_COMPRESSION_FIXED_RATE_EXPLICIT_EXT && c->compressionControlPlaneCount) {
                if (!c->pFixedRateFlags) q->bad = 1;
                else kput(q, c->pFixedRateFlags, (size_t)c->compressionControlPlaneCount * sizeof(VkImageCompressionFixedRateFlagsEXT));
            }
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_VIEW_IMAGE_FORMAT_INFO_EXT:
            bit = 32;
            KPUT(q, (uint32_t)((const VkPhysicalDeviceImageViewImageFormatInfoEXT *)b)->imageViewType);
            break;
        default:
            q->bad = 1; /* not known: asked every time */
            bit = 0;
            break;
        }
        if (seen & bit) q->bad = 1;
        seen |= bit;
    }
    KPUT(q, (uint32_t)0x7fffffff); /* the outputs from here */
    uint64_t out_seen = 0;
    for (const VkBaseOutStructure *b = props->pNext; b && !q->bad; b = b->pNext) {
        size_t n = out_body(b->sType);
        if (!n || q->before_len + n > sizeof(q->before) || q->nout >= 8) {
            q->bad = 1;
            break;
        }
        uint64_t bit = 1ull << (b->sType % 61);
        if (out_seen & bit) q->bad = 1;
        out_seen |= bit;
        KPUT(q, (uint32_t)b->sType);
        memcpy(q->before + q->before_len, (const uint8_t *)b + sizeof(VkBaseOutStructure), n);
        q->before_len += (uint32_t)n;
        q->nout++;
    }
    q->pd = pd;
}

static uint32_t key_hash(const uint8_t *k, uint32_t n)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) h = (h ^ k[i]) * 1099511628211ull;
    return (uint32_t)(h ^ (h >> 32));
}

int vkb_uicache_fmt_get(VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *props, VkResult *r,
                        vkb_uic_query *q)
{
    if (!vkb_uicache_on()) {
        q->bad = 1;
        return 0;
    }
    fmt_key(q, pd, info, props);
    if (q->bad) return 0;
    q->hash = key_hash(q->key, q->key_len);
    int hit = 0;
    pthread_mutex_lock(&fmt_lock);
    for (uic_fmt *e = fmt_buckets[q->hash % UIC_FMT_BUCKETS]; e; e = e->next) {
        if (e->key_len != q->key_len || memcmp(e->key, q->key, q->key_len)) continue;
        *r = e->r;
        props->imageFormatProperties = e->props;
        uint32_t off = 0;
        for (VkBaseOutStructure *b = props->pNext; b; b = b->pNext) {
            size_t n = out_body(b->sType);
            uint8_t *dst = (uint8_t *)b + sizeof(VkBaseOutStructure);
            for (size_t i = 0; i < n; i++)
                if (e->out[e->out_len + off + i]) dst[i] = e->out[off + i];
            off += (uint32_t)n;
        }
        hit = 1;
        break;
    }
    pthread_mutex_unlock(&fmt_lock);
    if (hit) note_hit(&uic_fmt_hits);
    return hit;
}

void vkb_uicache_fmt_put(vkb_uic_query *q, VkResult r, const VkImageFormatProperties2 *props)
{
    if (q->bad || (r != VK_SUCCESS && r != VK_ERROR_FORMAT_NOT_SUPPORTED)) return; /* out of memory and the like: asked again */
    uic_fmt *n = calloc(1, sizeof(*n));
    uint8_t *key = malloc(q->key_len);
    uint8_t *out = malloc(2 * (size_t)q->before_len + 1);
    if (!n || !key || !out) {
        free(n);
        free(key);
        free(out);
        return;
    }
    n->pd = q->pd;
    n->key_len = q->key_len;
    n->out_len = q->before_len;
    n->r = r;
    n->props = props->imageFormatProperties;
    memcpy(key, q->key, q->key_len);
    n->key = key;
    uint32_t off = 0;
    for (const VkBaseOutStructure *b = props->pNext; b && off < q->before_len; b = b->pNext) {
        size_t sz = out_body(b->sType);
        const uint8_t *src = (const uint8_t *)b + sizeof(VkBaseOutStructure);
        for (size_t i = 0; i < sz; i++) {
            out[off + i] = src[i];
            out[q->before_len + off + i] = src[i] != q->before[off + i];
        }
        off += (uint32_t)sz;
    }
    n->out = out;
    pthread_mutex_lock(&fmt_lock);
    uic_fmt **bucket = &fmt_buckets[q->hash % UIC_FMT_BUCKETS];
    int have = 0;
    for (uic_fmt *e = *bucket; e && !have; e = e->next) have = e->key_len == n->key_len && !memcmp(e->key, n->key, n->key_len);
    if (!have && fmt_count < UIC_FMT_MAX) {
        n->next = *bucket;
        *bucket = n;
        fmt_count++;
        n = NULL;
    }
    pthread_mutex_unlock(&fmt_lock);
    if (n) {
        free(n->key);
        free(n->out);
        free(n);
    }
}

void vkb_uicache_drop_physdev(VkPhysicalDevice pd)
{
    uic_fmt *gone = NULL;
    pthread_mutex_lock(&fmt_lock);
    for (unsigned b = 0; b < UIC_FMT_BUCKETS; b++)
        for (uic_fmt **pp = &fmt_buckets[b]; *pp;) {
            uic_fmt *e = *pp;
            if (e->pd == pd) {
                *pp = e->next;
                e->next = gone;
                gone = e;
                fmt_count--;
            } else
                pp = &e->next;
        }
    pthread_mutex_unlock(&fmt_lock);
    while (gone) {
        uic_fmt *n = gone->next;
        free(gone->key);
        free(gone->out);
        free(gone);
        gone = n;
    }
}

/* ------------------------------------------------------------------ memory fds */

#define UIC_FD_BUCKETS 256
#define UIC_MAX_FDS 512

typedef struct uic_fd {
    struct uic_fd *next;
    const void *dev;
    uint64_t mem;
    uint32_t handle_type;
    int fd;
} uic_fd;

static uic_fd *fd_buckets[UIC_FD_BUCKETS];
static unsigned fd_count;
static uint64_t fd_free_seq; /* frees so far (under fd_lock) */
static pthread_mutex_t fd_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned fd_slot(uint64_t mem)
{
    uint64_t h = mem * 0x9e3779b97f4a7c15ull;
    return (unsigned)(h >> 40) % UIC_FD_BUCKETS;
}

static int fd_kind(const VkMemoryGetFdInfoKHR *gi)
{
    return gi && gi->memory && (gi->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ||
                                gi->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT);
}

int vkb_uicache_memfd_get(VkDevice device, const VkMemoryGetFdInfoKHR *gi, int *pFd, uint64_t *seq)
{
    *seq = UINT64_MAX;
    if (!pFd || !fd_kind(gi) || !vkb_uicache_on()) return 0;
    uint64_t mem = (uint64_t)gi->memory;
    int fd = -1;
    pthread_mutex_lock(&fd_lock);
    *seq = fd_free_seq;
    for (uic_fd *e = fd_buckets[fd_slot(mem)]; e; e = e->next)
        if (e->mem == mem && e->dev == (const void *)device && e->handle_type == (uint32_t)gi->handleType) {
            fd = fcntl(e->fd, F_DUPFD_CLOEXEC, 0); /* under the lock: a free closing it cannot come between */
            break;
        }
    pthread_mutex_unlock(&fd_lock);
    if (fd < 0) return 0;
    *pFd = fd;
    note_hit(&uic_fd_hits);
    return 1;
}

void vkb_uicache_memfd_put(VkDevice device, const VkMemoryGetFdInfoKHR *gi, int fd, uint64_t seq)
{
    if (seq == UINT64_MAX || fd < 0 || !fd_kind(gi)) return;
    uint64_t mem = (uint64_t)gi->memory;
    uic_fd *n = malloc(sizeof(*n));
    if (!n) return;
    int keep = -1, full;
    pthread_mutex_lock(&fd_lock);
    /* a free since the export was asked: the handle may be another memory's by now (only when the app freed a memory while
     * exporting it, which it must not; cheap to rule out) */
    int ok = fd_free_seq == seq && fd_count < UIC_MAX_FDS;
    uic_fd **bucket = &fd_buckets[fd_slot(mem)];
    for (uic_fd *e = *bucket; e && ok; e = e->next)
        if (e->mem == mem && e->dev == (const void *)device && e->handle_type == (uint32_t)gi->handleType) ok = 0;
    if (ok) keep = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (keep >= 0) {
        *n = (uic_fd){*bucket, device, mem, (uint32_t)gi->handleType, keep};
        *bucket = n;
        fd_count++;
        n = NULL;
    }
    full = fd_count >= UIC_MAX_FDS;
    pthread_mutex_unlock(&fd_lock);
    free(n);
    if (full) VKB_ONCE(VKB_LOG_INFO, "ui cache: %d memory fds kept, the most it keeps: further exports asked every time", UIC_MAX_FDS);
}

/* memory 0: every memory of the device */
static void fd_drop(const void *dev, uint64_t mem)
{
    uic_fd *gone = NULL;
    pthread_mutex_lock(&fd_lock);
    fd_free_seq++;
    if (fd_count) {
        unsigned from = mem ? fd_slot(mem) : 0, to = mem ? from + 1 : UIC_FD_BUCKETS;
        for (unsigned b = from; b < to; b++)
            for (uic_fd **pp = &fd_buckets[b]; *pp;) {
                uic_fd *e = *pp;
                if (e->dev == dev && (!mem || e->mem == mem)) {
                    *pp = e->next;
                    e->next = gone;
                    gone = e;
                    fd_count--;
                } else
                    pp = &e->next;
            }
    }
    pthread_mutex_unlock(&fd_lock);
    while (gone) {
        uic_fd *n = gone->next;
        close(gone->fd);
        free(gone);
        gone = n;
    }
}

void vkb_uicache_memfd_drop(VkDevice device, VkDeviceMemory memory)
{
    if (memory) fd_drop(device, (uint64_t)memory);
}

void vkb_uicache_memfd_drop_device(VkDevice device)
{
    fd_drop(device, 0);
}
