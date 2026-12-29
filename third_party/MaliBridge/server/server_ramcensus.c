/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * ramcensus: (12-07, RAM study  'More ideas' M1-M3; LOG ONLY, VKBRIDGE_RAM_CENSUS=1, off by default).
 * Of the 13.7 GB used in a Lies of P session on the 16 GB Mali-G925 tablet the bridge can steer three more kinds of memory than the
 * levers there name, each needing a size before anything is built. Per device, one line per counter, at the device's end and every
 * VKBRIDGE_RAM_CENSUS_S (60; 0 = the end only) seconds on the mem: thread's tick:
 *   M1 transient candidates: images made as colour/depth/stencil attachments (optimal tiling) whose content never leaves their
 *      render pass, which a tiler could keep in tile memory only (VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT + LAZILY_ALLOCATED memory).
 *      (a) every pass that used it stored DONT_CARE or NONE (classic render passes by their attachment descriptions, dynamic
 *          rendering by its storeOp; a resolve target counts as stored; the stencil ops only for formats with stencil);
 *      (b) no pass loaded it (loadOp LOAD) and nothing read it outside a pass: no descriptor write as a sampled, combined, storage or
 *          input-attachment image (vkUpdateDescriptorSets, templates, push descriptors), no copy, blit or resolve from it, not LINEAR.
 *      Live now and ever (live + destroyed, classified at their destroy), size = the image's vkGetImageMemoryRequirements (placed
 *      images of one heap overlap, so the MB of placed images is an upper bound); and how many already ask for TRANSIENT usage or sit
 *      in LAZILY_ALLOCATED memory. Not seen: descriptor buffers (VK_EXT_descriptor_buffer), vkCmdPushDescriptorSet2.
 *   M2 pipelines never bound (vkCmdBindPipeline in a replayed command stream), graphics and compute, live and destroyed, and the same
 *      for pipelines bound at least once, with an estimate of the driver's memory at VKBRIDGE_RAM_CENSUS_PIPE_KB (18 = ~18 KB of GPU
 *      pages a pipeline on the G925, plan row 1c). It reuses the lazy pipelines count's table (server_pcache.c, the 'found and never
 *      bound' line; binds marked there from the command stream already): this layer only adds the kind and the destroy to it.
 *   M3 host-visible device memory (vkd3d-proton's UPLOAD and READBACK heaps are such allocations): resident MB and peak, split
 *      HOST_CACHED (readback-like) or not (upload-like) and DEVICE_LOCAL or not, and how much of it is shared with the client (imported
 *      or exported memory: the client holds a mapping of every shared allocation for the app's vkMapMemory, client/memory.c; the
 *      server never sees the app's map calls). All device memory beside it for scale.
 * Cost: off = nothing installed (one switch read at vkCreateDevice) and one load of a flag in the mem: thread's 5 s tick. On = the
 * creates/destroys of images, views, render passes, framebuffers, templates, pipelines and memory, descriptor writes, pass begins and
 * image copies take this device's census lock once a call; draws and binds nothing (the binds are the count table's).
 * Installed outermost (the client's handles), restored at the device's end before any other layer goes.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "nd_map.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RC_MAX 4096

/* an attachment image's census bits */
#define RI_USED 1u     /* named by a pass */
#define RI_STORED 2u   /* a pass stored it (or resolved into it) */
#define RI_LOADED 4u   /* a pass loaded it */
#define RI_READ 8u     /* read outside a pass: descriptor, copy/blit/resolve source, LINEAR */
#define RI_TRANS 16u   /* TRANSIENT_ATTACHMENT usage */
#define RI_LAZY 32u    /* bound to LAZILY_ALLOCATED memory */

typedef struct {
    uint64_t size;
    uint32_t f;
} rc_img;

typedef struct {
    uint32_t n;
    uint8_t *load, *store;
} rc_rp;

typedef struct {
    uint32_t n; /* 0: imageless */
    uint64_t v[];
} rc_fb;

typedef struct {
    uint32_t n;
    struct {
        uint32_t count;
        size_t off, stride;
    } e[];
} rc_tmpl;

typedef struct {
    uint64_t size;
    uint32_t flags;
    int shared;
} rc_mem;

/* sums of images by class: [0] attachment, [1] used, [2] (a), [3] (b), [4] both, [5] TRANSIENT, [6] LAZILY */
#define RC_CLASSES 7
typedef struct {
    uint64_t n[RC_CLASSES], b[RC_CLASSES];
} rc_sum;

typedef struct rc_dev {
    VkDevice dev;
    vkb_srv_table *t;
    uint32_t id;
    pthread_mutex_t lk;
    nd_map imgs, views, rps, fbs, tmpls, mems;
    VkMemoryPropertyFlags tflags[VK_MAX_MEMORY_TYPES];
    uint32_t ntypes;
    rc_sum gone;
    /* M3 (under lk) */
    uint64_t all_b, all_n, all_peak, hv_b, hv_n, hv_peak, hv_cached_b, hv_dl_b, sh_b, sh_n, sh_peak;
    /* M2 (under lk): the app's creates, those the count table could not hold, destroyed by [kind][bound] (kind 2: not marked) */
    uint64_t app_g, app_c, notin, gone_p[3][2];
    long last_tick;
    /* the layers beneath */
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkGetImageMemoryRequirements image_reqs;
    PFN_vkBindImageMemory bind_image;
    PFN_vkBindImageMemory2 bind_image2;
    PFN_vkCreateImageView create_view;
    PFN_vkDestroyImageView destroy_view;
    PFN_vkCreateRenderPass create_rp;
    PFN_vkCreateRenderPass2 create_rp2;
    PFN_vkDestroyRenderPass destroy_rp;
    PFN_vkCreateFramebuffer create_fb;
    PFN_vkDestroyFramebuffer destroy_fb;
    PFN_vkCreateDescriptorUpdateTemplate create_tmpl;
    PFN_vkDestroyDescriptorUpdateTemplate destroy_tmpl;
    PFN_vkUpdateDescriptorSets update_sets;
    PFN_vkUpdateDescriptorSetWithTemplate update_tmpl;
    PFN_vkCmdPushDescriptorSet push_set;
    PFN_vkCmdPushDescriptorSetWithTemplate push_tmpl;
    PFN_vkCmdBeginRenderPass begin_rp;
    PFN_vkCmdBeginRenderPass2 begin_rp2;
    PFN_vkCmdBeginRendering begin_rendering;
    PFN_vkCmdCopyImage copy_image;
    PFN_vkCmdCopyImage2 copy_image2;
    PFN_vkCmdCopyImageToBuffer copy_i2b;
    PFN_vkCmdCopyImageToBuffer2 copy_i2b2;
    PFN_vkCmdBlitImage blit;
    PFN_vkCmdBlitImage2 blit2;
    PFN_vkCmdResolveImage resolve;
    PFN_vkCmdResolveImage2 resolve2;
    PFN_vkCreateGraphicsPipelines create_gfx;
    PFN_vkCreateComputePipelines create_comp;
    PFN_vkDestroyPipeline destroy_pipe;
    PFN_vkAllocateMemory alloc;
    PFN_vkFreeMemory free_mem;
} rc_dev;

static rc_dev *states[RC_MAX];
static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER; /* states[] for the tick */
static int g_live;                                       /* devices with the census on (atomic): the tick looks only when some are */
static long g_every = -1;
static unsigned g_pipe_kb = 18;

/* The device's state: from the request's table, else by its handle (a thread of the server's own) */
static rc_dev *cur(VkDevice dev)
{
    vkb_srv_table *t = vkb_srv_current_table();
    rc_dev *s = t && t->id < RC_MAX ? states[t->id] : NULL;
    if (s && (!dev || s->dev == dev)) return s;
    for (int i = 0; i < RC_MAX; i++)
        if (states[i] && (!dev || states[i]->dev == dev)) return states[i];
    return NULL;
}

/* ------------------------------------------------------------------ M1: images, views, passes */

static int has_stencil(VkFormat f)
{
    return f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

static void classify(const rc_img *r, rc_sum *s)
{
    uint32_t f = r->f;
    int used = f & RI_USED, a = used && !(f & RI_STORED), b = used && !(f & (RI_LOADED | RI_READ));
    int in[RC_CLASSES] = {1, used, a, b, a && b, !!(f & RI_TRANS), !!(f & RI_LAZY)};
    for (int i = 0; i < RC_CLASSES; i++)
        if (in[i]) s->n[i]++, s->b[i] += r->size;
}

static rc_img *img_of_view(rc_dev *s, VkImageView v) /* lk held */
{
    nd_ent *e = v ? map_find(&s->views, (uint64_t)v) : NULL;
    nd_ent *i = e ? map_find(&s->imgs, e->val) : NULL;
    return i ? (rc_img *)(uintptr_t)i->val : NULL;
}

static void mark_image(rc_dev *s, VkImage h, uint32_t f) /* lk held */
{
    nd_ent *e = h ? map_find(&s->imgs, (uint64_t)h) : NULL;
    if (e) ((rc_img *)(uintptr_t)e->val)->f |= f;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->create_image(d, ci, a, out);
    const VkImageUsageFlags att = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (r != VK_SUCCESS || !ci || !out || !*out || !(ci->usage & att)) return r;
    rc_img *n = calloc(1, sizeof(*n));
    if (!n) return r;
    int ahb = 0;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO &&
            (((const VkExternalMemoryImageCreateInfo *)b)->handleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID))
            ahb = 1;
    if (!ahb && !(ci->flags & VK_IMAGE_CREATE_DISJOINT_BIT) && s->image_reqs) {
        VkMemoryRequirements mr;
        memset(&mr, 0, sizeof(mr));
        s->image_reqs(d, *out, &mr);
        n->size = mr.size;
    }
    if (ci->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) n->f |= RI_TRANS;
    if (ci->tiling == VK_IMAGE_TILING_LINEAR) n->f |= RI_READ; /* the host may read it */
    pthread_mutex_lock(&s->lk);
    nd_ent *e = map_get(&s->imgs, (uint64_t)*out, 1024);
    if (e) free((void *)(uintptr_t)e->val), e->val = (uint64_t)(uintptr_t)n;
    else free(n);
    pthread_mutex_unlock(&s->lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL rc_DestroyImage(VkDevice d, VkImage h, const VkAllocationCallbacks *a)
{
    rc_dev *s = cur(d);
    if (h) {
        pthread_mutex_lock(&s->lk);
        rc_img *r = (rc_img *)(uintptr_t)map_take(&s->imgs, (uint64_t)h);
        if (r) classify(r, &s->gone);
        pthread_mutex_unlock(&s->lk);
        free(r);
    }
    s->destroy_image(d, h, a);
}

static void bound_mem(rc_dev *s, VkImage img, VkDeviceMemory m) /* lk held */
{
    nd_ent *e = m ? map_find(&s->mems, (uint64_t)m) : NULL;
    if (e && (((rc_mem *)(uintptr_t)e->val)->flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) mark_image(s, img, RI_LAZY);
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_BindImageMemory(VkDevice d, VkImage img, VkDeviceMemory m, VkDeviceSize off)
{
    rc_dev *s = cur(d);
    VkResult r = s->bind_image(d, img, m, off);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&s->lk);
        bound_mem(s, img, m);
        pthread_mutex_unlock(&s->lk);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *bi)
{
    rc_dev *s = cur(d);
    VkResult r = s->bind_image2(d, n, bi);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&s->lk);
        for (uint32_t i = 0; i < n; i++) bound_mem(s, bi[i].image, bi[i].memory);
        pthread_mutex_unlock(&s->lk);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->create_view(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    pthread_mutex_lock(&s->lk);
    if (map_find(&s->imgs, (uint64_t)ci->image)) { /* only views of attachment images */
        nd_ent *e = map_get(&s->views, (uint64_t)*out, 1024);
        if (e) e->val = (uint64_t)ci->image;
    }
    pthread_mutex_unlock(&s->lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL rc_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{
    rc_dev *s = cur(d);
    if (v) {
        pthread_mutex_lock(&s->lk);
        map_take(&s->views, (uint64_t)v);
        pthread_mutex_unlock(&s->lk);
    }
    s->destroy_view(d, v, a);
}

static rc_rp *rp_new(uint32_t n)
{
    rc_rp *p = calloc(1, sizeof(*p) + 2 * (size_t)n);
    if (p) p->n = n, p->load = (uint8_t *)(p + 1), p->store = p->load + n;
    return p;
}

static void rp_att(rc_rp *p, uint32_t i, VkFormat fmt, VkAttachmentLoadOp lo, VkAttachmentStoreOp so, VkAttachmentLoadOp slo, VkAttachmentStoreOp sso)
{
    int main_aspect = fmt != VK_FORMAT_S8_UINT, st = has_stencil(fmt);
    p->load[i] = (main_aspect && lo == VK_ATTACHMENT_LOAD_OP_LOAD) || (st && slo == VK_ATTACHMENT_LOAD_OP_LOAD);
    p->store[i] = (main_aspect && so == VK_ATTACHMENT_STORE_OP_STORE) || (st && sso == VK_ATTACHMENT_STORE_OP_STORE);
}

static void rp_keep(rc_dev *s, VkRenderPass h, rc_rp *p)
{
    pthread_mutex_lock(&s->lk);
    nd_ent *e = map_get(&s->rps, (uint64_t)h, 256);
    if (e) free((void *)(uintptr_t)e->val), e->val = (uint64_t)(uintptr_t)p, p = NULL;
    pthread_mutex_unlock(&s->lk);
    free(p);
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a, VkRenderPass *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->create_rp(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    rc_rp *p = rp_new(ci->attachmentCount);
    if (!p) return r;
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        const VkAttachmentDescription *ad = &ci->pAttachments[i];
        rp_att(p, i, ad->format, ad->loadOp, ad->storeOp, ad->stencilLoadOp, ad->stencilStoreOp);
    }
    rp_keep(s, *out, p);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *a, VkRenderPass *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->create_rp2(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    rc_rp *p = rp_new(ci->attachmentCount);
    if (!p) return r;
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        const VkAttachmentDescription2 *ad = &ci->pAttachments[i];
        rp_att(p, i, ad->format, ad->loadOp, ad->storeOp, ad->stencilLoadOp, ad->stencilStoreOp);
    }
    rp_keep(s, *out, p);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL rc_DestroyRenderPass(VkDevice d, VkRenderPass h, const VkAllocationCallbacks *a)
{
    rc_dev *s = cur(d);
    if (h) {
        pthread_mutex_lock(&s->lk);
        free((void *)(uintptr_t)map_take(&s->rps, (uint64_t)h));
        pthread_mutex_unlock(&s->lk);
    }
    s->destroy_rp(d, h, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *a, VkFramebuffer *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->create_fb(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    uint32_t n = (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) || !ci->pAttachments ? 0 : ci->attachmentCount;
    rc_fb *f = calloc(1, sizeof(*f) + n * sizeof(f->v[0]));
    if (!f) return r;
    f->n = n;
    for (uint32_t i = 0; i < n; i++) f->v[i] = (uint64_t)ci->pAttachments[i];
    pthread_mutex_lock(&s->lk);
    nd_ent *e = map_get(&s->fbs, (uint64_t)*out, 256);
    if (e) free((void *)(uintptr_t)e->val), e->val = (uint64_t)(uintptr_t)f, f = NULL;
    pthread_mutex_unlock(&s->lk);
    free(f);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL rc_DestroyFramebuffer(VkDevice d, VkFramebuffer h, const VkAllocationCallbacks *a)
{
    rc_dev *s = cur(d);
    if (h) {
        pthread_mutex_lock(&s->lk);
        free((void *)(uintptr_t)map_take(&s->fbs, (uint64_t)h));
        pthread_mutex_unlock(&s->lk);
    }
    s->destroy_fb(d, h, a);
}

static void pass_begin(rc_dev *s, const VkRenderPassBeginInfo *bi)
{
    if (!bi) return;
    const VkRenderPassAttachmentBeginInfo *ab = NULL;
    for (const VkBaseInStructure *b = bi->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) ab = (const VkRenderPassAttachmentBeginInfo *)b;
    pthread_mutex_lock(&s->lk);
    nd_ent *pe = map_find(&s->rps, (uint64_t)bi->renderPass), *fe = map_find(&s->fbs, (uint64_t)bi->framebuffer);
    const rc_rp *p = pe ? (const rc_rp *)(uintptr_t)pe->val : NULL;
    const rc_fb *f = fe ? (const rc_fb *)(uintptr_t)fe->val : NULL;
    for (uint32_t i = 0; p && i < p->n; i++) {
        VkImageView v = f && i < f->n ? (VkImageView)f->v[i] : ab && i < ab->attachmentCount ? ab->pAttachments[i] : VK_NULL_HANDLE;
        rc_img *r = img_of_view(s, v);
        if (r) r->f |= RI_USED | (p->store[i] ? RI_STORED : 0) | (p->load[i] ? RI_LOADED : 0);
    }
    pthread_mutex_unlock(&s->lk);
}

static VKAPI_ATTR void VKAPI_CALL rc_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    pass_begin(s, bi);
    s->begin_rp(cb, bi, c);
}

static VKAPI_ATTR void VKAPI_CALL rc_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, const VkSubpassBeginInfo *sb)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    pass_begin(s, bi);
    s->begin_rp2(cb, bi, sb);
}

static void rendering_att(rc_dev *s, const VkRenderingAttachmentInfo *at, int resuming, int suspending) /* lk held */
{
    if (!at) return;
    rc_img *r = img_of_view(s, at->imageView);
    if (r)
        r->f |= RI_USED | (!suspending && at->storeOp == VK_ATTACHMENT_STORE_OP_STORE ? RI_STORED : 0) |
                (!resuming && at->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD ? RI_LOADED : 0);
    if (at->resolveMode != VK_RESOLVE_MODE_NONE && (r = img_of_view(s, at->resolveImageView))) r->f |= RI_USED | RI_STORED;
}

static VKAPI_ATTR void VKAPI_CALL rc_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    if (ri) {
        int res = !!(ri->flags & VK_RENDERING_RESUMING_BIT), sus = !!(ri->flags & VK_RENDERING_SUSPENDING_BIT);
        pthread_mutex_lock(&s->lk);
        for (uint32_t i = 0; ri->pColorAttachments && i < ri->colorAttachmentCount; i++) rendering_att(s, &ri->pColorAttachments[i], res, sus);
        rendering_att(s, ri->pDepthAttachment, res, sus);
        rendering_att(s, ri->pStencilAttachment, res, sus);
        pthread_mutex_unlock(&s->lk);
    }
    s->begin_rendering(cb, ri);
}

/* read outside a pass */
static void read_image(rc_dev *s, VkImage h)
{
    pthread_mutex_lock(&s->lk);
    mark_image(s, h, RI_READ);
    pthread_mutex_unlock(&s->lk);
}

static VKAPI_ATTR void VKAPI_CALL rc_CmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                  const VkImageCopy *r)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    read_image(s, src);
    s->copy_image(cb, src, sl, dst, dl, n, r);
}
static VKAPI_ATTR void VKAPI_CALL rc_CmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2 *i)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    if (i) read_image(s, i->srcImage);
    s->copy_image2(cb, i);
}
static VKAPI_ATTR void VKAPI_CALL rc_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkBuffer dst, uint32_t n,
                                                          const VkBufferImageCopy *r)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    read_image(s, src);
    s->copy_i2b(cb, src, sl, dst, n, r);
}
static VKAPI_ATTR void VKAPI_CALL rc_CmdCopyImageToBuffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *i)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    if (i) read_image(s, i->srcImage);
    s->copy_i2b2(cb, i);
}
static VKAPI_ATTR void VKAPI_CALL rc_CmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                  const VkImageBlit *r, VkFilter f)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    read_image(s, src);
    s->blit(cb, src, sl, dst, dl, n, r, f);
}
static VKAPI_ATTR void VKAPI_CALL rc_CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2 *i)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    if (i) read_image(s, i->srcImage);
    s->blit2(cb, i);
}
static VKAPI_ATTR void VKAPI_CALL rc_CmdResolveImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                     const VkImageResolve *r)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    read_image(s, src);
    s->resolve(cb, src, sl, dst, dl, n, r);
}
static VKAPI_ATTR void VKAPI_CALL rc_CmdResolveImage2(VkCommandBuffer cb, const VkResolveImageInfo2 *i)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    if (i) read_image(s, i->srcImage);
    s->resolve2(cb, i);
}

/* descriptors: an attachment image's view written as something a shader reads */
static int image_read_type(VkDescriptorType t)
{
    return t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
           t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

static void writes_read(rc_dev *s, uint32_t n, const VkWriteDescriptorSet *w)
{
    int any = 0;
    for (uint32_t i = 0; i < n && !any; i++) any = image_read_type(w[i].descriptorType) && w[i].pImageInfo;
    if (!any) return;
    pthread_mutex_lock(&s->lk);
    if (s->views.count)
        for (uint32_t i = 0; i < n; i++)
            if (image_read_type(w[i].descriptorType) && w[i].pImageInfo)
                for (uint32_t k = 0; k < w[i].descriptorCount; k++) {
                    rc_img *r = img_of_view(s, w[i].pImageInfo[k].imageView);
                    if (r) r->f |= RI_READ;
                }
    pthread_mutex_unlock(&s->lk);
}

static void tmpl_read(rc_dev *s, VkDescriptorUpdateTemplate t, const void *data)
{
    if (!data) return;
    pthread_mutex_lock(&s->lk);
    nd_ent *e = s->views.count ? map_find(&s->tmpls, (uint64_t)t) : NULL;
    const rc_tmpl *tm = e ? (const rc_tmpl *)(uintptr_t)e->val : NULL;
    for (uint32_t i = 0; tm && i < tm->n; i++)
        for (uint32_t k = 0; k < tm->e[i].count; k++) {
            const VkDescriptorImageInfo *ii = (const VkDescriptorImageInfo *)((const char *)data + tm->e[i].off + k * tm->e[i].stride);
            rc_img *r = img_of_view(s, ii->imageView);
            if (r) r->f |= RI_READ;
        }
    pthread_mutex_unlock(&s->lk);
}

static VKAPI_ATTR void VKAPI_CALL rc_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                          const VkCopyDescriptorSet *c)
{
    rc_dev *s = cur(d);
    writes_read(s, nw, w);
    s->update_sets(d, nw, w, nc, c);
}

static VKAPI_ATTR void VKAPI_CALL rc_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n,
                                                          const VkWriteDescriptorSet *w)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    writes_read(s, n, w);
    s->push_set(cb, bp, l, set, n, w);
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                        const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->create_tmpl(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    uint32_t k = 0;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; i++) k += image_read_type(ci->pDescriptorUpdateEntries[i].descriptorType);
    if (!k) return r;
    rc_tmpl *t = calloc(1, sizeof(*t) + k * sizeof(t->e[0]));
    if (!t) return r;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &ci->pDescriptorUpdateEntries[i];
        if (image_read_type(e->descriptorType)) t->e[t->n].count = e->descriptorCount, t->e[t->n].off = e->offset, t->e[t->n].stride = e->stride, t->n++;
    }
    pthread_mutex_lock(&s->lk);
    nd_ent *e = map_get(&s->tmpls, (uint64_t)*out, 64);
    if (e) free((void *)(uintptr_t)e->val), e->val = (uint64_t)(uintptr_t)t, t = NULL;
    pthread_mutex_unlock(&s->lk);
    free(t);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL rc_DestroyDescriptorUpdateTemplate(VkDevice d, VkDescriptorUpdateTemplate h, const VkAllocationCallbacks *a)
{
    rc_dev *s = cur(d);
    if (h) {
        pthread_mutex_lock(&s->lk);
        free((void *)(uintptr_t)map_take(&s->tmpls, (uint64_t)h));
        pthread_mutex_unlock(&s->lk);
    }
    s->destroy_tmpl(d, h, a);
}

static VKAPI_ATTR void VKAPI_CALL rc_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet set, VkDescriptorUpdateTemplate t, const void *data)
{
    rc_dev *s = cur(d);
    tmpl_read(s, t, data);
    s->update_tmpl(d, set, t, data);
}

static VKAPI_ATTR void VKAPI_CALL rc_CmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout l, uint32_t set,
                                                                      const void *data)
{
    rc_dev *s = cur(VK_NULL_HANDLE);
    tmpl_read(s, t, data);
    s->push_tmpl(cb, t, l, set, data);
}

/* ------------------------------------------------------------------ M2: pipelines (the count table's, server_pcache.c) */

static void pipes_made(rc_dev *s, int compute, uint32_t n, const VkPipeline *out, VkResult r)
{
    if (r < 0 || !out) return;
    vkb_srv_table *t = s->t;
    uint32_t made = 0;
    for (uint32_t i = 0; i < n; i++) made += out[i] != VK_NULL_HANDLE;
    uint32_t miss = t ? vkb_pcache_census_kind(t, out, n, compute) : made;
    pthread_mutex_lock(&s->lk);
    if (compute) s->app_c += made;
    else s->app_g += made;
    s->notin += miss;
    pthread_mutex_unlock(&s->lk);
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                 const VkAllocationCallbacks *a, VkPipeline *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->create_gfx(d, c, n, ci, a, out);
    pipes_made(s, 0, n, out, r);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                                const VkAllocationCallbacks *a, VkPipeline *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->create_comp(d, c, n, ci, a, out);
    pipes_made(s, 1, n, out, r);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL rc_DestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a)
{
    rc_dev *s = cur(d);
    vkb_srv_table *t = p ? s->t : NULL;
    int f = t ? vkb_pcache_census_gone(t, p) : -1; /* its kind and whether it was bound, before it goes */
    if (f >= 0) {
        pthread_mutex_lock(&s->lk);
        s->gone_p[f & VKB_PCC_COMPUTE ? 1 : f & VKB_PCC_GRAPHICS ? 0 : 2][!!(f & VKB_PCC_BOUND)]++;
        pthread_mutex_unlock(&s->lk);
    }
    s->destroy_pipe(d, p, a);
}

/* ------------------------------------------------------------------ M3: device memory */

static void mem_peaks(rc_dev *s)
{
    if (s->all_b > s->all_peak) s->all_peak = s->all_b;
    if (s->hv_b > s->hv_peak) s->hv_peak = s->hv_b;
    if (s->sh_b > s->sh_peak) s->sh_peak = s->sh_b;
}

static void mem_add(rc_dev *s, const rc_mem *m, int k) /* lk held; k +1 / -1 */
{
    uint64_t b = m->size;
#define RC_ADD(x, v) ((x) = k > 0 ? (x) + (v) : (x) - (v))
    RC_ADD(s->all_b, b), RC_ADD(s->all_n, 1);
    if (m->flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        RC_ADD(s->hv_b, b), RC_ADD(s->hv_n, 1);
        if (m->flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) RC_ADD(s->hv_cached_b, b);
        if (m->flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) RC_ADD(s->hv_dl_b, b);
        if (m->shared) RC_ADD(s->sh_b, b), RC_ADD(s->sh_n, 1);
    }
#undef RC_ADD
    if (k > 0) mem_peaks(s);
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *out)
{
    rc_dev *s = cur(d);
    VkResult r = s->alloc(d, ai, a, out);
    if (r != VK_SUCCESS || !ai || !out || !*out) return r;
    rc_mem *m = calloc(1, sizeof(*m));
    if (!m) return r;
    m->size = ai->allocationSize;
    m->flags = ai->memoryTypeIndex < s->ntypes ? s->tflags[ai->memoryTypeIndex] : 0;
    for (const VkBaseInStructure *b = ai->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR || b->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT ||
            b->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO || b->sType == VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID)
            m->shared = 1;
    pthread_mutex_lock(&s->lk);
    nd_ent *e = map_get(&s->mems, (uint64_t)*out, 1024);
    if (e) {
        rc_mem *old = (rc_mem *)(uintptr_t)e->val;
        if (old) mem_add(s, old, -1), free(old);
        e->val = (uint64_t)(uintptr_t)m, mem_add(s, m, 1), m = NULL;
    }
    pthread_mutex_unlock(&s->lk);
    free(m);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL rc_FreeMemory(VkDevice d, VkDeviceMemory h, const VkAllocationCallbacks *a)
{
    rc_dev *s = cur(d);
    if (h) {
        pthread_mutex_lock(&s->lk);
        rc_mem *m = (rc_mem *)(uintptr_t)map_take(&s->mems, (uint64_t)h);
        if (m) mem_add(s, m, -1);
        pthread_mutex_unlock(&s->lk);
        free(m);
    }
    s->free_mem(d, h, a);
}

/* ------------------------------------------------------------------ the lines */

#define RC_MB(b) ((double)(b) / (1024.0 * 1024.0))

static void say(rc_dev *s, const char *when)
{
    rc_sum live;
    memset(&live, 0, sizeof(live));
    pthread_mutex_lock(&s->lk);
    for (uint32_t i = 0; s->imgs.b && i <= s->imgs.mask; i++)
        for (nd_ent *e = s->imgs.b[i]; e; e = e->next) classify((const rc_img *)(uintptr_t)e->val, &live);
    rc_sum g = s->gone;
    uint64_t all_b = s->all_b, all_n = s->all_n, all_peak = s->all_peak, hv_b = s->hv_b, hv_n = s->hv_n, hv_peak = s->hv_peak,
             hv_cached_b = s->hv_cached_b, hv_dl_b = s->hv_dl_b, sh_b = s->sh_b, sh_n = s->sh_n, sh_peak = s->sh_peak;
    uint64_t app_g = s->app_g, app_c = s->app_c, notin = s->notin, gp[3][2];
    memcpy(gp, s->gone_p, sizeof(gp));
    pthread_mutex_unlock(&s->lk);
#define LE(i) (unsigned long long)live.n[i], RC_MB(live.b[i]), (unsigned long long)(live.n[i] + g.n[i]), RC_MB(live.b[i] + g.b[i])
    VKB_INFO("ramcensus: device %u M1 transient candidates%s: attachment images live %llu (%.1f MB), ever %llu (%.1f MB); used in a pass "
             "live %llu (%.1f MB), ever %llu (%.1f MB); (a) every store DONT_CARE/NONE live %llu (%.1f MB), ever %llu (%.1f MB); (b) never "
             "loaded or read outside a pass live %llu (%.1f MB), ever %llu (%.1f MB); both live %llu (%.1f MB), ever %llu (%.1f MB); already "
             "TRANSIENT usage live %llu (%.1f MB), in LAZILY_ALLOCATED memory live %llu (%.1f MB)",
             s->id, when, LE(0), LE(1), LE(2), LE(3), LE(4), (unsigned long long)live.n[5], RC_MB(live.b[5]), (unsigned long long)live.n[6],
             RC_MB(live.b[6]));
#undef LE
    vkb_srv_table *t = s->t;
    uint64_t lp[3][2];
    memset(lp, 0, sizeof(lp));
    if (!t || !vkb_pcache_census_pipes(t, lp)) {
        VKB_INFO("ramcensus: device %u M2 pipelines%s: not counted (no persistent pipeline cache on this device, or VKBRIDGE_LAZY_PIPES=0: "
                 "the census reads the lazy pipelines count's table); app creates %llu graphics + %llu compute",
                 s->id, when, (unsigned long long)app_g, (unsigned long long)app_c);
    } else {
        VKB_INFO("ramcensus: device %u M2 pipelines%s: never bound live %llu graphics + %llu compute = ~%.1f MB at %u KB each "
                 "(VKBRIDGE_RAM_CENSUS_PIPE_KB), destroyed never bound %llu + %llu; bound at least once live %llu graphics + %llu compute "
                 "= ~%.1f MB, destroyed %llu + %llu; not the app's own create (made beneath it) live %llu never bound, %llu bound; app creates "
                 "%llu graphics + %llu compute, %llu not in the count table",
                 s->id, when, (unsigned long long)lp[0][0], (unsigned long long)lp[1][0], (double)(lp[0][0] + lp[1][0]) * g_pipe_kb / 1024.0,
                 g_pipe_kb, (unsigned long long)gp[0][0], (unsigned long long)gp[1][0], (unsigned long long)lp[0][1],
                 (unsigned long long)lp[1][1], (double)(lp[0][1] + lp[1][1]) * g_pipe_kb / 1024.0, (unsigned long long)gp[0][1],
                 (unsigned long long)gp[1][1], (unsigned long long)lp[2][0], (unsigned long long)lp[2][1], (unsigned long long)app_g,
                 (unsigned long long)app_c, (unsigned long long)notin);
    }
    VKB_INFO("ramcensus: device %u M3 host-visible memory%s: resident %.1f MB in %llu allocations (peak %.1f MB): HOST_CACHED (readback-like) "
             "%.1f MB, not cached (upload-like) %.1f MB; DEVICE_LOCAL %.1f MB, not %.1f MB; shared with the client (it maps each) %.1f MB in "
             "%llu (peak %.1f MB); all device memory %.1f MB in %llu (peak %.1f MB)",
             s->id, when, RC_MB(hv_b), (unsigned long long)hv_n, RC_MB(hv_peak), RC_MB(hv_cached_b), RC_MB(hv_b - hv_cached_b), RC_MB(hv_dl_b),
             RC_MB(hv_b - hv_dl_b), RC_MB(sh_b), (unsigned long long)sh_n, RC_MB(sh_peak), RC_MB(all_b), (unsigned long long)all_n, RC_MB(all_peak));
}

/* the mem: thread's tick (server_memory.c st_thread, every 5 s with the lines on) */
void vkb_ramcensus_tick(long now_s)
{
    if (!__atomic_load_n(&g_live, __ATOMIC_RELAXED) || g_every <= 0) return;
    char when[48];
    snprintf(when, sizeof(when), " (every %ld s)", g_every);
    pthread_mutex_lock(&g_lk);
    for (int i = 0; i < RC_MAX; i++) {
        rc_dev *s = states[i];
        if (!s || (s->last_tick && now_s - s->last_tick < g_every)) continue;
        s->last_tick = now_s;
        say(s, when);
    }
    pthread_mutex_unlock(&g_lk);
}

/* ------------------------------------------------------------------ install */

#define HOOK(field, name, fn) \
    do { \
        s->field = dt->name; \
        if (s->field) dt->name = fn; \
    } while (0)
#define UNHOOK(field, name, fn) \
    do { \
        if (s->field && t->dt.name == fn) t->dt.name = s->field; \
    } while (0)
#define ALL_HOOKS(X) \
    X(create_image, vkCreateImage, rc_CreateImage); \
    X(destroy_image, vkDestroyImage, rc_DestroyImage); \
    X(bind_image, vkBindImageMemory, rc_BindImageMemory); \
    X(bind_image2, vkBindImageMemory2, rc_BindImageMemory2); \
    X(create_view, vkCreateImageView, rc_CreateImageView); \
    X(destroy_view, vkDestroyImageView, rc_DestroyImageView); \
    X(create_rp, vkCreateRenderPass, rc_CreateRenderPass); \
    X(create_rp2, vkCreateRenderPass2, rc_CreateRenderPass2); \
    X(destroy_rp, vkDestroyRenderPass, rc_DestroyRenderPass); \
    X(create_fb, vkCreateFramebuffer, rc_CreateFramebuffer); \
    X(destroy_fb, vkDestroyFramebuffer, rc_DestroyFramebuffer); \
    X(create_tmpl, vkCreateDescriptorUpdateTemplate, rc_CreateDescriptorUpdateTemplate); \
    X(destroy_tmpl, vkDestroyDescriptorUpdateTemplate, rc_DestroyDescriptorUpdateTemplate); \
    X(update_sets, vkUpdateDescriptorSets, rc_UpdateDescriptorSets); \
    X(update_tmpl, vkUpdateDescriptorSetWithTemplate, rc_UpdateDescriptorSetWithTemplate); \
    X(push_set, vkCmdPushDescriptorSet, rc_CmdPushDescriptorSet); \
    X(push_tmpl, vkCmdPushDescriptorSetWithTemplate, rc_CmdPushDescriptorSetWithTemplate); \
    X(begin_rp, vkCmdBeginRenderPass, rc_CmdBeginRenderPass); \
    X(begin_rp2, vkCmdBeginRenderPass2, rc_CmdBeginRenderPass2); \
    X(begin_rendering, vkCmdBeginRendering, rc_CmdBeginRendering); \
    X(copy_image, vkCmdCopyImage, rc_CmdCopyImage); \
    X(copy_image2, vkCmdCopyImage2, rc_CmdCopyImage2); \
    X(copy_i2b, vkCmdCopyImageToBuffer, rc_CmdCopyImageToBuffer); \
    X(copy_i2b2, vkCmdCopyImageToBuffer2, rc_CmdCopyImageToBuffer2); \
    X(blit, vkCmdBlitImage, rc_CmdBlitImage); \
    X(blit2, vkCmdBlitImage2, rc_CmdBlitImage2); \
    X(resolve, vkCmdResolveImage, rc_CmdResolveImage); \
    X(resolve2, vkCmdResolveImage2, rc_CmdResolveImage2); \
    X(create_gfx, vkCreateGraphicsPipelines, rc_CreateGraphicsPipelines); \
    X(create_comp, vkCreateComputePipelines, rc_CreateComputePipelines); \
    X(destroy_pipe, vkDestroyPipeline, rc_DestroyPipeline); \
    X(alloc, vkAllocateMemory, rc_AllocateMemory); \
    X(free_mem, vkFreeMemory, rc_FreeMemory)

void vkb_ramcensus_device_init(vkb_srv_table *t)
{
    const char *v = vkb_srv_env("VKBRIDGE_RAM_CENSUS");
    if (!v || strcmp(v, "1") || !t || !t->device) return; /* off: nothing installed */
    if (t->id >= RC_MAX) {
        VKB_INFO("ramcensus: device %u: not counted (table id over %d)", t->id, RC_MAX);
        return;
    }
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateImage || !dt->vkDestroyImage || !dt->vkAllocateMemory || !dt->vkFreeMemory || !dt->vkDestroyPipeline) return;
    rc_dev *s = calloc(1, sizeof(*s));
    if (!s) return;
    s->dev = t->device, s->t = t, s->id = t->id;
    pthread_mutex_init(&s->lk, NULL);
    if (t->real.vkGetPhysicalDeviceMemoryProperties) {
        VkPhysicalDeviceMemoryProperties mp;
        memset(&mp, 0, sizeof(mp));
        t->real.vkGetPhysicalDeviceMemoryProperties(t->physical, &mp);
        s->ntypes = mp.memoryTypeCount < VK_MAX_MEMORY_TYPES ? mp.memoryTypeCount : VK_MAX_MEMORY_TYPES;
        for (uint32_t i = 0; i < s->ntypes; i++) s->tflags[i] = mp.memoryTypes[i].propertyFlags;
    }
    s->image_reqs = dt->vkGetImageMemoryRequirements;
    {
        const char *e = vkb_srv_env("VKBRIDGE_RAM_CENSUS_S");
        g_every = e && *e ? atol(e) : 60;
        const char *k = vkb_srv_env("VKBRIDGE_RAM_CENSUS_PIPE_KB");
        g_pipe_kb = k && *k && atoi(k) > 0 ? (unsigned)atoi(k) : 18;
    }
    ALL_HOOKS(HOOK);
    pthread_mutex_lock(&g_lk);
    states[t->id] = s;
    pthread_mutex_unlock(&g_lk);
    __atomic_add_fetch(&g_live, 1, __ATOMIC_RELAXED);
    VKB_INFO("ramcensus: device %u: on (VKBRIDGE_RAM_CENSUS=1, log only): M1 transient candidates, M2 never-bound pipelines (%u KB each), "
             "M3 host-visible memory, at the device's end%s", t->id, g_pipe_kb, g_every > 0 ? " and every VKBRIDGE_RAM_CENSUS_S seconds" : "");
}

/* first in the device's teardown: the lines, then every hook gives its place back */
void vkb_ramcensus_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= RC_MAX || !states[t->id]) return;
    pthread_mutex_lock(&g_lk);
    rc_dev *s = states[t->id];
    if (s) say(s, " (device end)");
    states[t->id] = NULL;
    pthread_mutex_unlock(&g_lk);
    if (!s) return;
    __atomic_sub_fetch(&g_live, 1, __ATOMIC_RELAXED);
    ALL_HOOKS(UNHOOK);
    map_free(&s->imgs, 1);
    map_free(&s->views, 0);
    map_free(&s->rps, 1);
    map_free(&s->fbs, 1);
    map_free(&s->tmpls, 1);
    map_free(&s->mems, 1);
    pthread_mutex_destroy(&s->lk);
    free(s);
}
