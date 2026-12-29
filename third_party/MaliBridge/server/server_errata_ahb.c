/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * ahb_twin (idea from PR #35 by yujikaido; Retroid Pocket 4 Pro: Mali-G77, r32p1): under the
 * AHardwareBuffer memory strategy (no dma-heap) the client makes every mappable LINEAR image with
 * the AHB handle type (client/memory.c), and the server binds it to a BLOB AHardwareBuffer once
 * the app allocates. Vulkan gives such an image no memory requirements and no subresource layout
 * until a buffer is bound (VUID-vkGetImageMemoryRequirements-image-04004; the same for
 * vkGetImageSubresourceLayout): the driver's layout comes from the buffer. The app asks before it
 * allocates, as for any image. r32p1 answers the requirements with size 0 and faults inside
 * vkGetImageSubresourceLayout (address 0x18), which takes the server and the session down.
 *
 * The fix answers both from a twin: the same image made without the external handle type (the
 * rest of the create info's chain kept), which has requirements and layouts of its own. A twin is
 * made once per image shape at vkCreateImage (format, extent, levels, layers, samples, tiling,
 * usage, flags), bound to plain device memory for the moment its layouts are read (every
 * subresource), and then destroyed; the answers stay cached for the device's life. Then:
 *   requirements, nothing bound  the driver's answer (r32p1 answers without faulting, and its
 *                                memory types are the ones the buffer import takes), with size and
 *                                alignment from the twin where it said 0, the types where it said
 *                                none;
 *   layout, nothing bound        the twin's; the driver is not asked;
 *   layout, bound                the driver's, unless it reads rowPitch 0 for an image of more
 *                                than one row (r32p1 with a BLOB buffer): then the twin's.
 * Images without the AHB handle type, OPTIMAL ones and everything after a layout question has a
 * sane answer are left alone. On host builds there is no AHardwareBuffer: any external handle
 * type (the strategy's, which the client puts on the same images) stands in for it, so the host
 * suite runs the fix and its imitation.
 *
 * Imitation (host, VKBRIDGE_ERRATA_IMITATE=ahb_twin), beneath the fix, for LINEAR images with an
 * external handle type: requirements before binding answer size 0, alignment 0, no types; a layout
 * asked before binding is where r32p1 faults - logged as such (a warning) and answered with zeros;
 * after binding the layout reads rowPitch 0 and four times the size.
 */
#define _GNU_SOURCE
#include "server_errata.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define BUCKETS 1024
#define SHAPES_MAX 128 /* shapes cached per device; past it, a shape lives with its image */
#define SUBS_MAX 64    /* subresource layouts read per shape */

typedef struct shape {
    VkImageCreateFlags flags;
    VkImageType type;
    VkFormat format;
    VkExtent3D extent;
    uint32_t mips, layers;
    VkSampleCountFlagBits samples;
    VkImageTiling tiling;
    VkImageUsageFlags usage;
    /* the twin's answers */
    VkMemoryRequirements req;
    uint32_t nsub;
    struct {
        VkImageSubresource sub;
        VkSubresourceLayout l;
    } sub[SUBS_MAX];
    int cached, refs; /* refs: images using an uncached shape */
    struct shape *next;
} shape;

typedef struct rec {
    uint64_t img;
    VkExternalMemoryHandleTypeFlags types;
    uint32_t height, depth;
    uint8_t linear, bound;
    shape *s; /* the fix's: the twin's answers (NULL: none) */
    struct rec *next;
} rec;

typedef struct vkb_errata_ahb {
    pthread_mutex_t lock;
    rec *b[BUCKETS];
    shape *shapes;
    int nshapes;
    int life_on;
    vkb_dispatch life, fix, imi;
    VkExternalMemoryHandleTypeFlags match; /* the handle types whose images get twins */
    uint64_t images, twins, twin_failed, req_answered, layout_unbound, layout_pitch0;
    uint64_t imi_req, imi_fault, imi_pitch0;
} vkb_errata_ahb;

static vkb_errata_ahb *last_ahb;

#define ADD(x, n) __atomic_add_fetch(&(x), (n), __ATOMIC_RELAXED)

static vkb_errata_ahb *A(void)
{
    vkb_errata_dev *e = vkb_errata_cur();
    return e && e->ahb ? e->ahb : __atomic_load_n(&last_ahb, __ATOMIC_ACQUIRE);
}

static unsigned hsh(uint64_t k)
{
    k ^= k >> 30;
    k *= 0xbf58476d1ce4e5b9ull;
    k ^= k >> 27;
    return (unsigned)(k % BUCKETS);
}

/* The image's record, copied out under the lock (0: none) */
static int rec_get(vkb_errata_ahb *m, uint64_t h, rec *out)
{
    int found = 0;
    unsigned k = hsh(h);
    pthread_mutex_lock(&m->lock);
    for (rec *r = m->b[k]; r; r = r->next)
        if (r->img == h) {
            *out = *r;
            found = 1;
            break;
        }
    pthread_mutex_unlock(&m->lock);
    return found;
}

static const VkExternalMemoryImageCreateInfo *ext_info(const VkImageCreateInfo *ci)
{
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) return (const void *)b;
    return NULL;
}

/* ------------------------------------------------------------------ the record (beneath both) */

static VKAPI_ATTR VkResult VKAPI_CALL l_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    vkb_errata_ahb *m = A();
    VkResult r = m->life.vkCreateImage(d, ci, a, out);
    const VkExternalMemoryImageCreateInfo *x = ext_info(ci);
    if (r != VK_SUCCESS || !x || !x->handleTypes || ci->tiling != VK_IMAGE_TILING_LINEAR) return r;
    rec *n = calloc(1, sizeof(*n));
    if (!n) return r;
    n->img = (uint64_t)(uintptr_t)*out;
    n->types = x->handleTypes;
    n->height = ci->extent.height, n->depth = ci->extent.depth;
    n->linear = 1;
    unsigned k = hsh(n->img);
    pthread_mutex_lock(&m->lock);
    n->next = m->b[k];
    m->b[k] = n;
    pthread_mutex_unlock(&m->lock);
    return r;
}

static void shape_release(vkb_errata_ahb *m, shape *s); /* under the lock */

static VKAPI_ATTR void VKAPI_CALL l_DestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks *a)
{
    vkb_errata_ahb *m = A();
    uint64_t h = (uint64_t)(uintptr_t)img;
    if (h) {
        unsigned k = hsh(h);
        pthread_mutex_lock(&m->lock);
        for (rec **pp = &m->b[k]; *pp; pp = &(*pp)->next)
            if ((*pp)->img == h) {
                rec *r = *pp;
                *pp = r->next;
                if (r->s) shape_release(m, r->s);
                free(r);
                break;
            }
        pthread_mutex_unlock(&m->lock);
    }
    m->life.vkDestroyImage(d, img, a);
}

static void mark_bound(vkb_errata_ahb *m, VkImage img)
{
    uint64_t h = (uint64_t)(uintptr_t)img;
    unsigned k = hsh(h);
    pthread_mutex_lock(&m->lock);
    for (rec *r = m->b[k]; r; r = r->next)
        if (r->img == h) {
            r->bound = 1;
            break;
        }
    pthread_mutex_unlock(&m->lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL l_BindImageMemory(VkDevice d, VkImage img, VkDeviceMemory mem, VkDeviceSize off)
{
    vkb_errata_ahb *m = A();
    VkResult r = m->life.vkBindImageMemory(d, img, mem, off);
    if (r == VK_SUCCESS) mark_bound(m, img);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL l_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *infos)
{
    vkb_errata_ahb *m = A();
    VkResult r = m->life.vkBindImageMemory2(d, n, infos);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++) mark_bound(m, infos[i].image);
    return r;
}

/* ------------------------------------------------------------------ the twin */

static int planes_of(VkFormat f)
{
    switch ((int)f) {
    case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM: case VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM: case VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM:
    case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16: case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16:
    case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16: case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16:
    case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16: case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16:
    case VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM: case VK_FORMAT_G16_B16_R16_3PLANE_422_UNORM: case VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM:
        return 3;
    case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM: case VK_FORMAT_G8_B8R8_2PLANE_422_UNORM: case VK_FORMAT_G8_B8R8_2PLANE_444_UNORM:
    case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16: case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16:
    case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16: case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16:
    case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16: case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16:
    case VK_FORMAT_G16_B16R16_2PLANE_420_UNORM: case VK_FORMAT_G16_B16R16_2PLANE_422_UNORM: case VK_FORMAT_G16_B16R16_2PLANE_444_UNORM:
        return 2;
    default:
        return 0;
    }
}

/* The aspects a layout can be asked for: the planes, depth and/or stencil, else colour */
static int aspects_of(VkFormat f, VkImageAspectFlags out[3])
{
    int p = planes_of(f);
    if (p) {
        for (int i = 0; i < p; i++) out[i] = VK_IMAGE_ASPECT_PLANE_0_BIT << i;
        return p;
    }
    switch ((int)f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
        out[0] = VK_IMAGE_ASPECT_DEPTH_BIT;
        return 1;
    case VK_FORMAT_S8_UINT:
        out[0] = VK_IMAGE_ASPECT_STENCIL_BIT;
        return 1;
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        out[0] = VK_IMAGE_ASPECT_DEPTH_BIT, out[1] = VK_IMAGE_ASPECT_STENCIL_BIT;
        return 2;
    default:
        out[0] = VK_IMAGE_ASPECT_COLOR_BIT;
        return 1;
    }
}

static void shape_key(const VkImageCreateInfo *ci, shape *s)
{
    memset(s, 0, sizeof(*s));
    s->flags = ci->flags, s->type = ci->imageType, s->format = ci->format, s->extent = ci->extent;
    s->mips = ci->mipLevels, s->layers = ci->arrayLayers, s->samples = ci->samples, s->tiling = ci->tiling, s->usage = ci->usage;
}

static int shape_same(const shape *a, const shape *b)
{
    return a->flags == b->flags && a->type == b->type && a->format == b->format && a->extent.width == b->extent.width &&
           a->extent.height == b->extent.height && a->extent.depth == b->extent.depth && a->mips == b->mips && a->layers == b->layers &&
           a->samples == b->samples && a->tiling == b->tiling && a->usage == b->usage;
}

static void shape_release(vkb_errata_ahb *m, shape *s)
{
    (void)m;
    if (!s->cached && --s->refs <= 0) free(s);
}

static uint32_t type_index(uint32_t bits)
{
    for (uint32_t i = 0; i < 32; i++)
        if (bits >> i & 1) return i;
    return UINT32_MAX;
}

/* Makes the twin of ci (its chain without the external-memory struct, unlinked for the call and put
 * back: the chain belongs to the caller) and reads its answers into s; 1 on success */
static int twin_answers(vkb_errata_ahb *m, VkDevice dev, const VkImageCreateInfo *ci, shape *s)
{
    const VkExternalMemoryImageCreateInfo *x = ext_info(ci);
    VkBaseInStructure *prev = NULL;
    for (VkBaseInStructure *b = (VkBaseInStructure *)ci->pNext; b && b != (const void *)x; b = (VkBaseInStructure *)b->pNext) prev = b;
    VkImageCreateInfo tci = *ci;
    if (x) {
        if (prev)
            prev->pNext = x->pNext;
        else
            tci.pNext = x->pNext;
    }
    VkImage twin = VK_NULL_HANDLE;
    VkResult r = m->fix.vkCreateImage(dev, &tci, NULL, &twin);
    if (x && prev) prev->pNext = (const VkBaseInStructure *)x;
    if (r != VK_SUCCESS) return 0;
    m->fix.vkGetImageMemoryRequirements(dev, twin, &s->req);
    /* Its layouts are read bound: a plain image has them from creation, but bound is the state
     * every driver answers in. Without memory for it they are asked unbound (valid for it). */
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, s->req.size, type_index(s->req.memoryTypeBits)};
    if (s->req.size && ai.memoryTypeIndex != UINT32_MAX && m->fix.vkAllocateMemory(dev, &ai, NULL, &mem) == VK_SUCCESS &&
        m->fix.vkBindImageMemory(dev, twin, mem, 0) != VK_SUCCESS) {
        m->fix.vkFreeMemory(dev, mem, NULL);
        mem = VK_NULL_HANDLE;
    }
    VkImageAspectFlags asp[3];
    int na = aspects_of(ci->format, asp);
    s->nsub = 0;
    for (int a = 0; a < na; a++)
        for (uint32_t mip = 0; mip < ci->mipLevels; mip++)
            for (uint32_t layer = 0; layer < ci->arrayLayers && s->nsub < SUBS_MAX; layer++) {
                VkImageSubresource sub = {asp[a], mip, layer};
                s->sub[s->nsub].sub = sub;
                m->fix.vkGetImageSubresourceLayout(dev, twin, &sub, &s->sub[s->nsub].l);
                s->nsub++;
            }
    m->fix.vkDestroyImage(dev, twin, NULL);
    if (mem) m->fix.vkFreeMemory(dev, mem, NULL);
    return s->req.size != 0;
}

static const VkSubresourceLayout *twin_layout(const shape *s, const VkImageSubresource *sub)
{
    for (uint32_t i = 0; i < s->nsub; i++)
        if (s->sub[i].sub.aspectMask == sub->aspectMask && s->sub[i].sub.mipLevel == sub->mipLevel &&
            s->sub[i].sub.arrayLayer == sub->arrayLayer)
            return &s->sub[i].l;
    return NULL;
}

/* ------------------------------------------------------------------ the fix */

static VKAPI_ATTR VkResult VKAPI_CALL f_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    vkb_errata_ahb *m = A();
    VkResult r = m->fix.vkCreateImage(d, ci, a, out);
    const VkExternalMemoryImageCreateInfo *x = ext_info(ci);
    if (r != VK_SUCCESS || ci->tiling != VK_IMAGE_TILING_LINEAR || !x || !(x->handleTypes & m->match)) return r;
    ADD(m->images, 1);
    shape key;
    shape_key(ci, &key);
    shape *s = NULL;
    pthread_mutex_lock(&m->lock);
    for (shape *c = m->shapes; c; c = c->next)
        if (shape_same(c, &key)) {
            s = c;
            break;
        }
    pthread_mutex_unlock(&m->lock);
    if (!s) {
        s = malloc(sizeof(*s));
        if (!s) return r;
        *s = key;
        if (!twin_answers(m, d, ci, s)) {
            free(s);
            if (!__atomic_fetch_add(&m->twin_failed, 1, __ATOMIC_RELAXED))
                VKB_WARN("errata: ahb_twin: no twin could be made for a %ux%u LINEAR image (format %d); the driver answers it", ci->extent.width,
                         ci->extent.height, ci->format);
            return r;
        }
        ADD(m->twins, 1);
        pthread_mutex_lock(&m->lock);
        shape *again = NULL; /* another thread may have made the same shape meanwhile */
        for (shape *c = m->shapes; c; c = c->next)
            if (shape_same(c, &key)) again = c;
        if (again) {
            free(s);
            s = again;
        } else if (m->nshapes < SHAPES_MAX) {
            s->cached = 1;
            s->next = m->shapes;
            m->shapes = s;
            m->nshapes++;
        } else
            s->refs = 0;
        pthread_mutex_unlock(&m->lock);
    }
    uint64_t h = (uint64_t)(uintptr_t)*out;
    unsigned k = hsh(h);
    int attached = 0;
    pthread_mutex_lock(&m->lock);
    for (rec *c = m->b[k]; c; c = c->next)
        if (c->img == h) {
            c->s = s;
            if (!s->cached) s->refs++;
            attached = 1;
            break;
        }
    if (!attached && !s->cached && s->refs <= 0) free(s);
    pthread_mutex_unlock(&m->lock);
    return r;
}

/* The fix's view of an image: its record, with a twin, when it is one of the fix's */
static int fixed_image(vkb_errata_ahb *m, VkImage img, rec *r)
{
    return rec_get(m, (uint64_t)(uintptr_t)img, r) && r->s && (r->types & m->match);
}

static void fix_requirements(vkb_errata_ahb *m, VkImage img, VkMemoryRequirements *req)
{
    rec r;
    if (!fixed_image(m, img, &r) || r.bound || (req->size && req->alignment && req->memoryTypeBits)) return;
    if (!__atomic_fetch_add(&m->req_answered, 1, __ATOMIC_RELAXED))
        vkb_errata_info_once("errata: ahb_twin: an unbound AHardwareBuffer image's requirements (size %llu, alignment %llu, types 0x%x) "
                             "answered from its twin: size %llu, alignment %llu, types 0x%x",
                             (unsigned long long)req->size, (unsigned long long)req->alignment, req->memoryTypeBits,
                             (unsigned long long)r.s->req.size, (unsigned long long)r.s->req.alignment, r.s->req.memoryTypeBits);
    if (!req->size) req->size = r.s->req.size;
    if (!req->alignment) req->alignment = r.s->req.alignment;
    if (!req->memoryTypeBits) req->memoryTypeBits = r.s->req.memoryTypeBits;
}

static VKAPI_ATTR void VKAPI_CALL f_GetImageMemoryRequirements(VkDevice d, VkImage img, VkMemoryRequirements *req)
{
    vkb_errata_ahb *m = A();
    m->fix.vkGetImageMemoryRequirements(d, img, req);
    fix_requirements(m, img, req);
}

static VKAPI_ATTR void VKAPI_CALL f_GetImageMemoryRequirements2(VkDevice d, const VkImageMemoryRequirementsInfo2 *info,
                                                               VkMemoryRequirements2 *req)
{
    vkb_errata_ahb *m = A();
    m->fix.vkGetImageMemoryRequirements2(d, info, req);
    fix_requirements(m, info->image, &req->memoryRequirements);
}

/* 1 when the layout was answered (from the twin); 0: ask the driver, then fix_bound_layout */
static int unbound_layout(vkb_errata_ahb *m, VkImage img, const VkImageSubresource *sub, VkSubresourceLayout *l, rec *r)
{
    if (!fixed_image(m, img, r) || r->bound) return 0;
    const VkSubresourceLayout *t = twin_layout(r->s, sub);
    if (!__atomic_fetch_add(&m->layout_unbound, 1, __ATOMIC_RELAXED))
        vkb_errata_info_once("errata: ahb_twin: an unbound AHardwareBuffer image's layout answered from its twin (rowPitch %llu, size %llu), "
                             "not asked of the driver", t ? (unsigned long long)t->rowPitch : 0ull, t ? (unsigned long long)t->size : 0ull);
    if (t)
        *l = *t;
    else
        memset(l, 0, sizeof(*l)); /* a subresource the twin had none for: still not the driver's to answer */
    return 1;
}

static void fix_bound_layout(vkb_errata_ahb *m, const rec *r, const VkImageSubresource *sub, VkSubresourceLayout *l)
{
    if (!r->s || !r->bound || l->rowPitch) return;
    uint32_t rows = r->height >> sub->mipLevel;
    if (rows <= 1 && r->depth <= 1) return; /* one row: no pitch to speak of */
    const VkSubresourceLayout *t = twin_layout(r->s, sub);
    if (!t || !t->rowPitch) return;
    if (!__atomic_fetch_add(&m->layout_pitch0, 1, __ATOMIC_RELAXED))
        vkb_errata_info_once("errata: ahb_twin: a bound AHardwareBuffer image read rowPitch 0 (size %llu); its twin's layout given "
                             "(rowPitch %llu, size %llu)", (unsigned long long)l->size, (unsigned long long)t->rowPitch,
                             (unsigned long long)t->size);
    *l = *t;
}

static VKAPI_ATTR void VKAPI_CALL f_GetImageSubresourceLayout(VkDevice d, VkImage img, const VkImageSubresource *sub, VkSubresourceLayout *l)
{
    vkb_errata_ahb *m = A();
    rec r = {0};
    if (unbound_layout(m, img, sub, l, &r)) return;
    m->fix.vkGetImageSubresourceLayout(d, img, sub, l);
    if (r.s) fix_bound_layout(m, &r, sub, l);
}

static VKAPI_ATTR void VKAPI_CALL f_GetImageSubresourceLayout2(VkDevice d, VkImage img, const VkImageSubresource2 *sub, VkSubresourceLayout2 *l)
{
    vkb_errata_ahb *m = A();
    rec r = {0};
    if (unbound_layout(m, img, &sub->imageSubresource, &l->subresourceLayout, &r)) return;
    m->fix.vkGetImageSubresourceLayout2(d, img, sub, l);
    if (r.s) fix_bound_layout(m, &r, &sub->imageSubresource, &l->subresourceLayout);
}

/* ------------------------------------------------------------------ the imitation */

static int imitated_image(vkb_errata_ahb *m, VkImage img, rec *r)
{
    return rec_get(m, (uint64_t)(uintptr_t)img, r) && r->linear && r->types;
}

static VKAPI_ATTR void VKAPI_CALL i_GetImageMemoryRequirements(VkDevice d, VkImage img, VkMemoryRequirements *req)
{
    vkb_errata_ahb *m = A();
    rec r;
    if (imitated_image(m, img, &r) && !r.bound) {
        ADD(m->imi_req, 1);
        memset(req, 0, sizeof(*req));
        return;
    }
    m->imi.vkGetImageMemoryRequirements(d, img, req);
}

static VKAPI_ATTR void VKAPI_CALL i_GetImageMemoryRequirements2(VkDevice d, const VkImageMemoryRequirementsInfo2 *info,
                                                               VkMemoryRequirements2 *req)
{
    vkb_errata_ahb *m = A();
    rec r;
    m->imi.vkGetImageMemoryRequirements2(d, info, req);
    if (imitated_image(m, info->image, &r) && !r.bound) {
        ADD(m->imi_req, 1);
        memset(&req->memoryRequirements, 0, sizeof(req->memoryRequirements));
    }
}

/* 1: the imitated fault (answered with zeros); else the driver's answer is made r32p1's after */
static int imi_layout_before(vkb_errata_ahb *m, VkImage img, VkSubresourceLayout *l, rec *r)
{
    if (!imitated_image(m, img, r)) return 0;
    if (r->bound) return 0;
    ADD(m->imi_fault, 1);
    VKB_WARN("errata: ahb_twin imitation: vkGetImageSubresourceLayout on an unbound AHardwareBuffer image - r32p1 faults here "
             "(address 0x18); answered with zeros");
    memset(l, 0, sizeof(*l));
    return 1;
}

static void imi_layout_after(vkb_errata_ahb *m, const rec *r, VkSubresourceLayout *l)
{
    if (!r->bound || !r->types || r->height <= 1) return;
    ADD(m->imi_pitch0, 1);
    l->rowPitch = 0;
    l->size *= 4;
}

static VKAPI_ATTR void VKAPI_CALL i_GetImageSubresourceLayout(VkDevice d, VkImage img, const VkImageSubresource *sub, VkSubresourceLayout *l)
{
    vkb_errata_ahb *m = A();
    rec r = {0};
    if (imi_layout_before(m, img, l, &r)) return;
    m->imi.vkGetImageSubresourceLayout(d, img, sub, l);
    imi_layout_after(m, &r, l);
}

static VKAPI_ATTR void VKAPI_CALL i_GetImageSubresourceLayout2(VkDevice d, VkImage img, const VkImageSubresource2 *sub, VkSubresourceLayout2 *l)
{
    vkb_errata_ahb *m = A();
    rec r = {0};
    if (imi_layout_before(m, img, &l->subresourceLayout, &r)) return;
    m->imi.vkGetImageSubresourceLayout2(d, img, sub, l);
    imi_layout_after(m, &r, &l->subresourceLayout);
}

/* ------------------------------------------------------------------ installs */

static vkb_errata_ahb *ahb_get(vkb_srv_table *t, vkb_errata_dev *e)
{
    (void)t;
    if (e->ahb) return e->ahb;
    vkb_errata_ahb *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    pthread_mutex_init(&m->lock, NULL);
    e->ahb = m;
    if (!e->probe) __atomic_store_n(&last_ahb, m, __ATOMIC_RELEASE);
    return m;
}

static void life_install(vkb_srv_table *t, vkb_errata_ahb *m)
{
    if (m->life_on) return;
    m->life_on = 1;
    m->life = t->real;
    ERRATA_HOOK(t, vkCreateImage, l_CreateImage);
    ERRATA_HOOK(t, vkDestroyImage, l_DestroyImage);
    ERRATA_HOOK(t, vkBindImageMemory, l_BindImageMemory);
    ERRATA_HOOK(t, vkBindImageMemory2, l_BindImageMemory2);
}

void vkb_errata_ahb_install(vkb_srv_table *t, vkb_errata_dev *e)
{
    vkb_errata_ahb *m = ahb_get(t, e);
    if (!m) return;
    life_install(t, m);
    m->fix = t->real;
#ifdef __ANDROID__
    m->match = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
#else
    m->match = ~0u; /* no AHardwareBuffer on a host: the strategy's handle type stands in */
#endif
    ERRATA_HOOK(t, vkCreateImage, f_CreateImage);
    ERRATA_HOOK(t, vkGetImageMemoryRequirements, f_GetImageMemoryRequirements);
    ERRATA_HOOK(t, vkGetImageMemoryRequirements2, f_GetImageMemoryRequirements2);
    ERRATA_HOOK(t, vkGetImageSubresourceLayout, f_GetImageSubresourceLayout);
    ERRATA_HOOK(t, vkGetImageSubresourceLayout2, f_GetImageSubresourceLayout2);
    vkb_errata_info_once("errata: ahb_twin: LINEAR AHardwareBuffer images get their requirements and layouts from a twin without the "
                         "handle type until a buffer is bound");
}

void vkb_errata_ahb_imitate(vkb_srv_table *t, vkb_errata_dev *e)
{
    vkb_errata_ahb *m = ahb_get(t, e);
    if (!m) return;
    life_install(t, m);
    m->imi = t->real;
    ERRATA_HOOK(t, vkGetImageMemoryRequirements, i_GetImageMemoryRequirements);
    ERRATA_HOOK(t, vkGetImageMemoryRequirements2, i_GetImageMemoryRequirements2);
    ERRATA_HOOK(t, vkGetImageSubresourceLayout, i_GetImageSubresourceLayout);
    ERRATA_HOOK(t, vkGetImageSubresourceLayout2, i_GetImageSubresourceLayout2);
}

void vkb_errata_ahb_destroy(vkb_srv_table *t, vkb_errata_dev *e)
{
    (void)t;
    vkb_errata_ahb *m = e->ahb;
    if (!m) return;
    if (!e->probe && (m->images || m->imi_req || m->imi_fault))
        VKB_INFO("errata: ahb_twin: %llu image(s), %llu twin(s) made, %llu failed; answered from a twin: %llu requirement(s), %llu unbound "
                 "layout(s), %llu bound layout(s) with rowPitch 0; imitated: %llu empty requirement(s), %llu fault(s), %llu rowPitch 0",
                 (unsigned long long)m->images, (unsigned long long)m->twins, (unsigned long long)m->twin_failed,
                 (unsigned long long)m->req_answered, (unsigned long long)m->layout_unbound, (unsigned long long)m->layout_pitch0,
                 (unsigned long long)m->imi_req, (unsigned long long)m->imi_fault, (unsigned long long)m->imi_pitch0);
    for (unsigned k = 0; k < BUCKETS; k++)
        for (rec *r = m->b[k], *n; r; r = n) {
            n = r->next;
            if (r->s && !r->s->cached && --r->s->refs <= 0) free(r->s);
            free(r);
        }
    for (shape *s = m->shapes, *n; s; s = n) n = s->next, free(s);
    pthread_mutex_destroy(&m->lock);
    vkb_errata_ahb *exp = m;
    __atomic_compare_exchange_n(&last_ahb, &exp, NULL, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    free(m);
    e->ahb = NULL;
}
