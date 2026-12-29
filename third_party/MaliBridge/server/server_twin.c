/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Export twin: a LINEAR dma-buf image the driver refuses with the
 * storage usage the client asked for gets an OPTIMAL twin that takes it.
 *
 * Mali r18p0 (Kirin 980/990 Mali-G76, Kirin 810 Mali-G52; Vulkan 1.1.97, Android 10) refuses a LINEAR
 * B8G8R8A8 image with STORAGE. On the dma-buf-over-AHardwareBuffer route gamescope's output images are
 * plain LINEAR ones (the LINEAR modifier) and linear_usages() makes them without STORAGE (players' logs:
 * 'the driver refuses a LINEAR image of format 44 with usage 0xd; image made with usage 0x5'); gamescope's
 * compute composite then writes them as storage images anyway, outside the spec, and its first submit
 * came back VK_ERROR_DEVICE_LOST a few lines later, every start (five players' logs).
 *
 * Here, when the driver refuses the asked usage at LINEAR, takes it at OPTIMAL, and takes the LINEAR image
 * with the transfer-destination bit (all three asked of the driver by format query, no GPU name):
 *   - the LINEAR image (the one exported, its memory and layout the client's) is made with the asked usage
 *     minus STORAGE plus TRANSFER_DST;
 *   - the twin: the same format, size and view formats at OPTIMAL with the asked usage plus TRANSFER_SRC,
 *     its own device memory;
 *   - every view the client makes of the LINEAR image is made of the twin (storage writes, and reads too,
 *     see the twin's texels);
 *   - every image barrier naming the LINEAR image is given to the twin as well (same layouts, no queue
 *     family transfer), so both follow the client's layouts;
 *   - a submission holding a command buffer whose barriers named the image gets one more command buffer at
 *     the end of its last batch, before that batch's semaphores and fence signal: twin -> LINEAR copy
 *     (vkCmdCopyImage, both in transfer layouts and back). Readers of the dma-buf see the composite.
 *   - transfer commands naming the image (clear, copy, blit, resolve, buffer<->image) name the twin
 *     instead, so every write lands in the twin and the copy at the end carries it all (a clear alone
 *     too: dmabufahb_test step 6, the plain export without a composite).
 * Cost: none where the driver takes the asked usage at LINEAR (every Mali r38 and later: no twin is made, the
 * hooks see an empty list: one load); where twins exist one OPTIMAL image per output image (720p BGRA8:
 * 3.7 MB) and one copy per submission that composited into it.
 * VKBRIDGE_EXPORT_TWIN=0: no twin (today's reduced image).
 *
 * R8G8B8A8 twin (GitHub #95, Huawei's Maleoon 910; the reporter's probes on driver V100R001C10B221): B8G8R8A8 has
 * no STORAGE at OPTIMAL either (R8G8B8A8 has), so the twin above is refused and gamescope's output image was made
 * without storage: the composite landed nowhere and every exported frame stayed zero. Where (and only where) the
 * B8G8R8A8 twin is refused, the twin is made R8G8B8A8 (UNORM <-> UNORM, sRGB <-> sRGB, its view list mapped the
 * same way) when the driver takes that at OPTIMAL with the asked usage, can blit from it, and can blit into the
 * LINEAR B8G8R8A8 image (format features, no GPU name). The client's B8G8R8A8 views are made R8G8B8A8 views of it:
 * a shader's (r,g,b,a) reads and writes the same values through either, and the copy at the end of a submission
 * is a vkCmdBlitImage (NEAREST, same extent), which converts, so the dma-buf holds B8G8R8A8 bytes as the client
 * said (nothing for the compositor to know). Left raw (said once): image <-> buffer and image <-> image copies
 * naming such a twin move bytes in R8G8B8A8 order (gamescope's screenshots; its composite and clears are right).
 * VKBRIDGE_EXPORT_TWIN_RGBA=0: not made (the image stays without storage, as before). Cost: one 720p R8G8B8A8
 * image (3.7 MB) and one blit per compositing submission, on such drivers only.
 *
 * Our own code (no other implementation looked at).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define TW_MAX 16
#define TW_MARKS 128
#define TW_QUEUES 32
#define TW_FAMS 16
#define TW_RING 8

typedef struct twin {
    VkImage lin, opt;
    VkDeviceMemory mem;
    VkExtent3D extent;
    uint32_t layers;
    VkImageLayout lay; /* the last layout a barrier named (record time); UNDEFINED: not used yet */
    int live;
    int rgba; /* the twin holds R8G8B8A8 for a B8G8R8A8 image: views mapped, the end copy a blit */
} twin;

typedef struct tw_slot {
    VkCommandBuffer cb;
    VkFence fence;
    uint32_t fam;
    int used;
} tw_slot;

typedef struct tw_dev {
    pthread_mutex_t lock;
    vkb_srv_table *t;
    twin tw[TW_MAX];
    uint32_t live; /* read without the lock: 0 = every hook goes straight on */
    struct {
        VkCommandBuffer cb;
        uint32_t mask;
    } marks[TW_MARKS];
    struct {
        VkQueue q;
        uint32_t fam;
    } queues[TW_QUEUES];
    VkCommandPool pool[TW_FAMS];
    tw_slot ring[TW_RING];
    unsigned long long copies, submits;
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkCreateImageView create_view;
    PFN_vkGetImageMemoryRequirements image_reqs;
    PFN_vkAllocateMemory alloc;
    PFN_vkFreeMemory free_mem;
    PFN_vkBindImageMemory bind;
    PFN_vkCmdPipelineBarrier barrier;
    PFN_vkCmdPipelineBarrier2 barrier2;
    PFN_vkBeginCommandBuffer begin;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkGetDeviceQueue get_queue;
    PFN_vkGetDeviceQueue2 get_queue2;
    PFN_vkCmdClearColorImage clear;
    PFN_vkCmdCopyImage copy;
    PFN_vkCmdCopyImage2 copy2;
    PFN_vkCmdCopyBufferToImage buf2img;
    PFN_vkCmdCopyBufferToImage2 buf2img2;
    PFN_vkCmdCopyImageToBuffer img2buf;
    PFN_vkCmdCopyImageToBuffer2 img2buf2;
    PFN_vkCmdBlitImage blit;
    PFN_vkCmdBlitImage2 blit2;
    PFN_vkCmdResolveImage resolve;
    PFN_vkCmdResolveImage2 resolve2;
} tw_dev;

static tw_dev *devs[4096];

/* vkb_twin_plan -> the outer vkCreateImage of the same call */
static __thread int twin_want;
static __thread VkImageUsageFlags twin_asked;
static __thread VkFormat twin_fmt; /* the twin's format: the client's, or its R8G8B8A8 sibling */

static tw_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < 4096 ? devs[t->id] : NULL;
}

static int twin_off(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_EXPORT_TWIN");
    return v && !strcmp(v, "0");
}

static int twin_rgba_off(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_EXPORT_TWIN_RGBA");
    return v && !strcmp(v, "0");
}

/* B8G8R8A8's R8G8B8A8 sibling (same encoding); anything else: itself */
static VkFormat rgba_of(VkFormat f)
{
    return f == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_R8G8B8A8_SRGB : f;
}

/* The R8G8B8A8 twin (see the top): the format the twin can be made in where the client's is refused at OPTIMAL, or
 * VK_FORMAT_UNDEFINED. opt / fl: the twin's usage and flags; lin: the LINEAR image's usage (taken already). */
static VkFormat rgba_twin(vkb_srv_table *t, const VkImageCreateInfo *ci, VkImageUsageFlags opt, VkImageCreateFlags fl, char *why, size_t n)
{
    VkFormat s = rgba_of(ci->format);
    *why = 0;
    if (s == ci->format || twin_rgba_off() || !t->real.vkGetPhysicalDeviceFormatProperties || !t->real.vkCmdBlitImage) {
        snprintf(why, n, "%s", twin_rgba_off() ? "VKBRIDGE_EXPORT_TWIN_RGBA=0" : s == ci->format ? "not B8G8R8A8" : "no blit");
        return VK_FORMAT_UNDEFINED;
    }
    VkImageFormatProperties p;
    VkResult r = t->real.vkGetPhysicalDeviceImageFormatProperties(t->physical, s, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, opt, fl, &p);
    VkFormatProperties fs, fc;
    t->real.vkGetPhysicalDeviceFormatProperties(t->physical, s, &fs);
    t->real.vkGetPhysicalDeviceFormatProperties(t->physical, ci->format, &fc);
    int src = !!(fs.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT), dst = !!(fc.linearTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
    if (r != VK_SUCCESS || !src || !dst) {
        snprintf(why, n, "R8G8B8A8 OPTIMAL with 0x%x: %d, blit from it %d, into LINEAR %d", opt, r, src, dst);
        return VK_FORMAT_UNDEFINED;
    }
    return s;
}

VkImageUsageFlags vkb_twin_plan(vkb_srv_table *t, const VkImageCreateInfo *ci, VkImageUsageFlags asked)
{
    if (!t || t->id >= 4096 || !devs[t->id] || twin_off() || !(asked & VK_IMAGE_USAGE_STORAGE_BIT) || ci->imageType != VK_IMAGE_TYPE_2D ||
        ci->mipLevels != 1 || ci->samples != VK_SAMPLE_COUNT_1_BIT || !t->real.vkGetPhysicalDeviceImageFormatProperties)
        return 0;
    VkImageFormatProperties p;
    VkImageUsageFlags opt = asked | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImageUsageFlags lin = (asked & ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT) | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageCreateFlags fl = ci->flags & ~(VkImageCreateFlags)VK_IMAGE_CREATE_DISJOINT_BIT;
    VkResult ro = t->real.vkGetPhysicalDeviceImageFormatProperties(t->physical, ci->format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, opt, fl, &p);
    VkResult rl = t->real.vkGetPhysicalDeviceImageFormatProperties(t->physical, ci->format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_LINEAR, lin, ci->flags, &p);
    static int told;
    VkFormat tf = ci->format;
    char why[120] = "";
    /* the client's format refused at OPTIMAL too: its R8G8B8A8 sibling where the driver takes that (GitHub #95) */
    if (ro != VK_SUCCESS && rl == VK_SUCCESS) {
        VkFormat s = rgba_twin(t, ci, opt, fl, why, sizeof(why));
        if (s != VK_FORMAT_UNDEFINED) tf = s, ro = VK_SUCCESS;
    }
    if (ro != VK_SUCCESS || rl != VK_SUCCESS) {
        if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4)
            VKB_WARN("export twin: format %d usage 0x%x: no twin (OPTIMAL with 0x%x: %d, LINEAR with 0x%x: %d%s%s); the image is made without storage",
                     ci->format, asked, opt, ro, lin, rl, *why ? "; " : "", why);
        return 0;
    }
    twin_want = 1;
    twin_asked = asked;
    twin_fmt = tf;
    return lin;
}

static uint32_t pick_type(tw_dev *d, uint32_t bits)
{
    VkPhysicalDeviceMemoryProperties mp;
    d->t->real.vkGetPhysicalDeviceMemoryProperties(d->t->physical, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
            !(mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT))
            return i;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && !(mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) return i;
    return UINT32_MAX;
}

static twin *find(tw_dev *d, VkImage lin, int *idx)
{
    for (int i = 0; i < TW_MAX; i++)
        if (d->tw[i].live && d->tw[i].lin == lin) {
            if (idx) *idx = i;
            return &d->tw[i];
        }
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL tw_CreateImage(VkDevice device, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *img)
{
    tw_dev *d = cur();
    /* what the client asked, before the layers beneath change *ci in place */
    VkImageCreateInfo asked = *ci;
    VkFormat views[8];
    uint32_t nviews = 0;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            const VkImageFormatListCreateInfo *l = (const void *)b;
            for (uint32_t i = 0; i < l->viewFormatCount && nviews < 8; i++) views[nviews++] = l->pViewFormats[i];
        }
    twin_want = 0;
    VkResult r = d->create_image(device, ci, a, img);
    if (r != VK_SUCCESS || !twin_want) return r;
    twin_want = 0;
    const VkFormat tf = twin_fmt ? twin_fmt : asked.format;
    const int rgba = tf != asked.format; /* the R8G8B8A8 twin: its view list the same way */
    if (rgba)
        for (uint32_t i = 0; i < nviews; i++) views[i] = rgba_of(views[i]);
    twin_fmt = VK_FORMAT_UNDEFINED;
    VkImageFormatListCreateInfo fl = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, nviews, views};
    VkImageCreateInfo oci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nviews ? &fl : NULL, asked.flags & ~(VkImageCreateFlags)VK_IMAGE_CREATE_DISJOINT_BIT,
                             VK_IMAGE_TYPE_2D, tf, asked.extent, 1, asked.arrayLayers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                             twin_asked | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage opt = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult ro = d->create_image(device, &oci, NULL, &opt);
    twin_want = 0;
    VkMemoryRequirements req = {0};
    uint32_t type = UINT32_MAX;
    if (ro == VK_SUCCESS) {
        d->image_reqs(device, opt, &req);
        type = pick_type(d, req.memoryTypeBits);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, type};
        ro = type == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : d->alloc(device, &ai, NULL, &mem);
        if (ro == VK_SUCCESS) ro = d->bind(device, opt, mem, 0);
    }
    int slot = -1;
    pthread_mutex_lock(&d->lock);
    if (ro == VK_SUCCESS)
        for (int i = 0; i < TW_MAX && slot < 0; i++)
            if (!d->tw[i].live) slot = i;
    if (slot >= 0) {
        d->tw[slot] = (twin){*img, opt, mem, asked.extent, asked.arrayLayers, VK_IMAGE_LAYOUT_UNDEFINED, 1, rgba};
        __atomic_add_fetch(&d->live, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&d->lock);
    static int told;
    if (slot < 0) {
        if (opt) d->destroy_image(device, opt, NULL);
        if (mem) d->free_mem(device, mem, NULL);
        VKB_WARN("export twin: image %llx (format %d %ux%u, usage 0x%x): the twin was not made (%d%s); the image stays without storage",
                 (unsigned long long)(uintptr_t)*img, asked.format, asked.extent.width, asked.extent.height, twin_asked, ro,
                 ro == VK_SUCCESS ? ", no free slot" : "");
    } else if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4) {
        if (rgba)
            VKB_INFO("export twin: image %llx (format %d %ux%u): B8G8R8A8 has no storage at LINEAR or OPTIMAL on this driver; LINEAR made with 0x%x, "
                     "an OPTIMAL R8G8B8A8 twin (format %d) with 0x%x (%llu bytes, type %u) takes its views (as R8G8B8A8) and barriers and is "
                     "blitted into it (B8G8R8A8 order) at the end of each submission that used it (GitHub #95; VKBRIDGE_EXPORT_TWIN_RGBA=0: off)",
                     (unsigned long long)(uintptr_t)*img, asked.format, asked.extent.width, asked.extent.height, ci->usage, tf,
                     twin_asked | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, (unsigned long long)req.size, type);
        else
            VKB_INFO("export twin: image %llx (format %d %ux%u): the driver refuses LINEAR with usage 0x%x; LINEAR made with 0x%x, an OPTIMAL twin "
                     "with 0x%x (%llu bytes, type %u) takes its views and barriers and is copied into it at the end of each submission that used it",
                     (unsigned long long)(uintptr_t)*img, asked.format, asked.extent.width, asked.extent.height, twin_asked, ci->usage,
                     twin_asked | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, (unsigned long long)req.size, type);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tw_DestroyImage(VkDevice device, VkImage img, const VkAllocationCallbacks *a)
{
    tw_dev *d = cur();
    if (img && __atomic_load_n(&d->live, __ATOMIC_ACQUIRE)) {
        twin w = {0};
        int idx = -1;
        pthread_mutex_lock(&d->lock);
        twin *p = find(d, img, &idx);
        if (p) {
            w = *p;
            p->live = 0;
            __atomic_sub_fetch(&d->live, 1, __ATOMIC_RELEASE);
            for (int i = 0; i < TW_MARKS; i++) d->marks[i].mask &= ~(1u << idx);
        }
        pthread_mutex_unlock(&d->lock);
        if (w.opt) {
            d->destroy_image(device, w.opt, NULL);
            d->free_mem(device, w.mem, NULL);
        }
    }
    d->destroy_image(device, img, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL tw_CreateImageView(VkDevice device, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                        VkImageView *v)
{
    tw_dev *d = cur();
    if (__atomic_load_n(&d->live, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&d->lock);
        twin *p = find(d, ci->image, NULL);
        VkImage opt = p ? p->opt : VK_NULL_HANDLE;
        int rgba = p && p->rgba;
        pthread_mutex_unlock(&d->lock);
        if (opt) {
            VkImageViewCreateInfo c = *ci;
            c.image = opt;
            if (rgba) c.format = rgba_of(c.format); /* the same values through the R8G8B8A8 twin */
            return d->create_view(device, &c, a, v);
        }
    }
    return d->create_view(device, ci, a, v);
}

static void mark(tw_dev *d, VkCommandBuffer cb, uint32_t bits)
{
    int free_i = -1;
    for (int i = 0; i < TW_MARKS; i++) {
        if (d->marks[i].cb == cb) {
            d->marks[i].mask |= bits;
            return;
        }
        if (free_i < 0 && !d->marks[i].mask) free_i = i;
    }
    if (free_i >= 0) {
        d->marks[free_i].cb = cb;
        d->marks[free_i].mask = bits;
    } else {
        static int told;
        if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
            VKB_WARN("export twin: more than %d command buffers name twinned images at once; one is not followed (logged once)", TW_MARKS);
    }
}

static uint32_t marked(tw_dev *d, VkCommandBuffer cb)
{
    for (int i = 0; i < TW_MARKS; i++)
        if (d->marks[i].cb == cb) return d->marks[i].mask;
    return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL tw_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    tw_dev *d = cur();
    if (__atomic_load_n(&d->live, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&d->lock);
        for (int i = 0; i < TW_MARKS; i++)
            if (d->marks[i].cb == cb) d->marks[i].mask = 0;
        pthread_mutex_unlock(&d->lock);
    }
    return d->begin(cb, bi);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep,
                                                       uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
                                                       uint32_t ni, const VkImageMemoryBarrier *im)
{
    tw_dev *d = cur();
    if (!ni || !__atomic_load_n(&d->live, __ATOMIC_ACQUIRE)) {
        d->barrier(cb, src, dst, dep, nm, m, nb, b, ni, im);
        return;
    }
    VkImageMemoryBarrier stack[16], *all = ni * 2 <= 16 ? stack : malloc(ni * 2 * sizeof(*all));
    if (!all) {
        d->barrier(cb, src, dst, dep, nm, m, nb, b, ni, im);
        return;
    }
    uint32_t n = 0, bits = 0;
    pthread_mutex_lock(&d->lock);
    for (uint32_t i = 0; i < ni; i++) {
        all[n++] = im[i];
        int idx;
        twin *p = find(d, im[i].image, &idx);
        if (!p) continue;
        bits |= 1u << idx;
        /* a queue family transfer's second half: the twin (no transfer of its own) is there already */
        if (p->lay == im[i].newLayout && im[i].oldLayout != im[i].newLayout) continue;
        VkImageMemoryBarrier o = im[i];
        o.image = p->opt;
        o.srcQueueFamilyIndex = o.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        all[n++] = o;
        p->lay = im[i].newLayout;
    }
    if (bits) mark(d, cb, bits);
    pthread_mutex_unlock(&d->lock);
    d->barrier(cb, src, dst, dep, nm, m, nb, b, n, all);
    if (all != stack) free(all);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di)
{
    tw_dev *d = cur();
    if (!di->imageMemoryBarrierCount || !__atomic_load_n(&d->live, __ATOMIC_ACQUIRE)) {
        d->barrier2(cb, di);
        return;
    }
    uint32_t ni = di->imageMemoryBarrierCount;
    /* in a command buffer Arm's driver defers barriers in, the array it reads at the submit is the command buffer's (server_barrierpin.c) */
    VkImageMemoryBarrier2 stack[16], *own = vkb_bstore_replay_alloc(cb, ni * 2 * sizeof(*own));
    VkImageMemoryBarrier2 *all = own ? own : ni * 2 <= 16 ? stack : malloc(ni * 2 * sizeof(*all));
    if (!all) {
        d->barrier2(cb, di);
        return;
    }
    uint32_t n = 0, bits = 0;
    pthread_mutex_lock(&d->lock);
    for (uint32_t i = 0; i < ni; i++) {
        all[n++] = di->pImageMemoryBarriers[i];
        int idx;
        twin *p = find(d, di->pImageMemoryBarriers[i].image, &idx);
        if (!p) continue;
        bits |= 1u << idx;
        /* a queue family transfer's second half: the twin (no transfer of its own) is there already */
        if (p->lay == di->pImageMemoryBarriers[i].newLayout && di->pImageMemoryBarriers[i].oldLayout != di->pImageMemoryBarriers[i].newLayout) continue;
        VkImageMemoryBarrier2 o = di->pImageMemoryBarriers[i];
        o.image = p->opt;
        o.srcQueueFamilyIndex = o.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        all[n++] = o;
        p->lay = di->pImageMemoryBarriers[i].newLayout;
    }
    if (bits) mark(d, cb, bits);
    pthread_mutex_unlock(&d->lock);
    VkDependencyInfo c = *di;
    c.imageMemoryBarrierCount = n;
    c.pImageMemoryBarriers = all;
    d->barrier2(cb, &c);
    if (all != stack && all != own) free(all);
}

/* Transfer commands naming a twinned image: the twin instead (it holds the texels; the LINEAR image
 * gets them by the copy at the end of the submission), the command buffer noted for that copy. */
static VkImage swap_img_raw(tw_dev *d, VkCommandBuffer cb, VkImage img, int raw)
{
    if (!img || !__atomic_load_n(&d->live, __ATOMIC_ACQUIRE)) return img;
    pthread_mutex_lock(&d->lock);
    int idx;
    twin *p = find(d, img, &idx);
    VkImage r = img;
    int rgba = 0;
    if (p) {
        r = p->opt;
        rgba = p->rgba;
        mark(d, cb, 1u << idx);
    }
    pthread_mutex_unlock(&d->lock);
    static int told;
    if (rgba && raw && !__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
        VKB_INFO("export twin: a copy names an image with an R8G8B8A8 twin: its bytes move in R8G8B8A8 order (said once; the composite, "
                 "clears, blits and the dma-buf are in the client's order)");
    return r;
}

static VkImage swap_img(tw_dev *d, VkCommandBuffer cb, VkImage img)
{
    return swap_img_raw(d, cb, img, 0);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdClearColorImage(VkCommandBuffer cb, VkImage img, VkImageLayout lay, const VkClearColorValue *c, uint32_t n,
                                                       const VkImageSubresourceRange *r)
{
    tw_dev *d = cur();
    d->clear(cb, swap_img(d, cb, img), lay, c, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                 const VkImageCopy *r)
{
    tw_dev *d = cur();
    d->copy(cb, swap_img_raw(d, cb, src, 1), sl, swap_img_raw(d, cb, dst, 1), dl, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2 *i)
{
    tw_dev *d = cur();
    VkCopyImageInfo2 c = *i;
    c.srcImage = swap_img_raw(d, cb, i->srcImage, 1);
    c.dstImage = swap_img_raw(d, cb, i->dstImage, 1);
    d->copy2(cb, &c);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage img, VkImageLayout l, uint32_t n,
                                                         const VkBufferImageCopy *r)
{
    tw_dev *d = cur();
    d->buf2img(cb, b, swap_img_raw(d, cb, img, 1), l, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdCopyBufferToImage2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *i)
{
    tw_dev *d = cur();
    VkCopyBufferToImageInfo2 c = *i;
    c.dstImage = swap_img_raw(d, cb, i->dstImage, 1);
    d->buf2img2(cb, &c);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage img, VkImageLayout l, VkBuffer b, uint32_t n,
                                                         const VkBufferImageCopy *r)
{
    tw_dev *d = cur();
    d->img2buf(cb, swap_img_raw(d, cb, img, 1), l, b, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdCopyImageToBuffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *i)
{
    tw_dev *d = cur();
    VkCopyImageToBufferInfo2 c = *i;
    c.srcImage = swap_img_raw(d, cb, i->srcImage, 1);
    d->img2buf2(cb, &c);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                 const VkImageBlit *r, VkFilter f)
{
    tw_dev *d = cur();
    d->blit(cb, swap_img(d, cb, src), sl, swap_img(d, cb, dst), dl, n, r, f);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2 *i)
{
    tw_dev *d = cur();
    VkBlitImageInfo2 c = *i;
    c.srcImage = swap_img(d, cb, i->srcImage);
    c.dstImage = swap_img(d, cb, i->dstImage);
    d->blit2(cb, &c);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdResolveImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                    const VkImageResolve *r)
{
    tw_dev *d = cur();
    d->resolve(cb, swap_img(d, cb, src), sl, swap_img(d, cb, dst), dl, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tw_CmdResolveImage2(VkCommandBuffer cb, const VkResolveImageInfo2 *i)
{
    tw_dev *d = cur();
    VkResolveImageInfo2 c = *i;
    c.srcImage = swap_img(d, cb, i->srcImage);
    c.dstImage = swap_img(d, cb, i->dstImage);
    d->resolve2(cb, &c);
}

static void note_queue(tw_dev *d, VkQueue q, uint32_t fam)
{
    pthread_mutex_lock(&d->lock);
    for (int i = 0; i < TW_QUEUES; i++)
        if (!d->queues[i].q || d->queues[i].q == q) {
            d->queues[i].q = q;
            d->queues[i].fam = fam;
            break;
        }
    pthread_mutex_unlock(&d->lock);
}

static VKAPI_ATTR void VKAPI_CALL tw_GetDeviceQueue(VkDevice device, uint32_t fam, uint32_t index, VkQueue *q)
{
    tw_dev *d = cur();
    d->get_queue(device, fam, index, q);
    if (*q) note_queue(d, *q, fam);
}

static VKAPI_ATTR void VKAPI_CALL tw_GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2 *qi, VkQueue *q)
{
    tw_dev *d = cur();
    d->get_queue2(device, qi, q);
    if (*q) note_queue(d, *q, qi->queueFamilyIndex);
}

/* The copy command buffer for the twins in bits, on q's family; NULL (said) when it cannot be made.
 * Called with d->lock held. *slot_out: the ring slot whose fence follows it. */
static VkCommandBuffer copy_cb(tw_dev *d, VkQueue q, uint32_t bits, int *slot_out)
{
    const vkb_dispatch *r = &d->t->real;
    VkDevice dev = d->t->device;
    uint32_t fam = UINT32_MAX;
    for (int i = 0; i < TW_QUEUES && d->queues[i].q; i++)
        if (d->queues[i].q == q) fam = d->queues[i].fam;
    if (fam >= TW_FAMS) return NULL;
    if (!d->pool[fam]) {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam};
        if (r->vkCreateCommandPool(dev, &pci, NULL, &d->pool[fam]) != VK_SUCCESS) {
            d->pool[fam] = VK_NULL_HANDLE;
            return NULL;
        }
    }
    int s = -1;
    for (int i = 0; i < TW_RING && s < 0; i++) {
        tw_slot *x = &d->ring[i];
        if (!x->used) s = i;
        else if (x->fam == fam && r->vkGetFenceStatus(dev, x->fence) == VK_SUCCESS) s = i;
    }
    if (s < 0) return NULL;
    tw_slot *x = &d->ring[s];
    if (x->used && x->fam != fam) return NULL;
    if (!x->used) {
        VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, d->pool[fam], VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
        if (r->vkAllocateCommandBuffers(dev, &cai, &x->cb) != VK_SUCCESS) return NULL;
        if (r->vkCreateFence(dev, &fci, NULL, &x->fence) != VK_SUCCESS) {
            r->vkFreeCommandBuffers(dev, d->pool[fam], 1, &x->cb);
            return NULL;
        }
        x->fam = fam;
        x->used = 1;
    }
    /* signalled here (made so, or its submission done): reset only when the copy goes out (below) */
    if (r->vkResetCommandBuffer(x->cb, 0) != VK_SUCCESS) return NULL;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    if (r->vkBeginCommandBuffer(x->cb, &bi) != VK_SUCCESS) return NULL;
    VkImageMemoryBarrier pre[2 * TW_MAX], post[2 * TW_MAX];
    uint32_t n = 0;
    for (int i = 0; i < TW_MAX; i++) {
        twin *w = &d->tw[i];
        if (!(bits & (1u << i)) || !w->live || w->lay == VK_IMAGE_LAYOUT_UNDEFINED || w->lay == VK_IMAGE_LAYOUT_PREINITIALIZED) continue;
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, w->layers};
        pre[n] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, w->lay,
                                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, w->opt, rg};
        post[n] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_READ_BIT,
                                         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, w->lay,
                                         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, w->opt, rg};
        n++;
        pre[n] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                                        VK_ACCESS_TRANSFER_WRITE_BIT, w->lay, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                                        VK_QUEUE_FAMILY_IGNORED, w->lin, rg};
        post[n] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                                         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, w->lay,
                                         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, w->lin, rg};
        n++;
    }
    r->vkCmdPipelineBarrier(x->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, n, pre);
    for (uint32_t k = 0; k < n; k += 2) {
        int i = -1;
        for (int j = 0; j < TW_MAX && i < 0; j++)
            if (d->tw[j].live && d->tw[j].opt == pre[k].image) i = j;
        if (i < 0) continue;
        twin *w = &d->tw[i];
        if (w->rgba) { /* R8G8B8A8 -> B8G8R8A8: a blit converts (a copy would move the bytes as they are) */
            VkOffset3D e = {(int32_t)w->extent.width, (int32_t)w->extent.height, 1};
            VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, w->layers}, {{0, 0, 0}, e}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, w->layers}, {{0, 0, 0}, e}};
            r->vkCmdBlitImage(x->cb, w->opt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, w->lin, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
        } else {
            VkImageCopy c = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, w->layers}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, w->layers}, {0, 0, 0}, w->extent};
            r->vkCmdCopyImage(x->cb, w->opt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, w->lin, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        d->copies++;
    }
    r->vkCmdPipelineBarrier(x->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, n, post);
    if (r->vkEndCommandBuffer(x->cb) != VK_SUCCESS || r->vkResetFences(dev, 1, &x->fence) != VK_SUCCESS) return NULL;
    *slot_out = s;
    return x->cb;
}

static void told_nocopy(void)
{
    static int told;
    if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 4)
        VKB_WARN("export twin: the twin -> LINEAR copy could not be added to a submission (no queue family known, or no command buffer); "
                 "the LINEAR image keeps its last copy");
}

static VKAPI_ATTR VkResult VKAPI_CALL tw_QueueSubmit(VkQueue q, uint32_t count, const VkSubmitInfo *s, VkFence f)
{
    tw_dev *d = cur();
    if (!count || !__atomic_load_n(&d->live, __ATOMIC_ACQUIRE)) return d->submit(q, count, s, f);
    pthread_mutex_lock(&d->lock);
    uint32_t bits = 0;
    for (uint32_t i = 0; i < count; i++)
        for (uint32_t k = 0; k < s[i].commandBufferCount; k++) bits |= marked(d, s[i].pCommandBuffers[k]);
    int slot = -1;
    VkCommandBuffer cb = bits ? copy_cb(d, q, bits, &slot) : NULL;
    if (bits && !cb) told_nocopy();
    if (!cb) {
        pthread_mutex_unlock(&d->lock);
        return d->submit(q, count, s, f);
    }
    VkSubmitInfo *c = malloc(count * sizeof(*c));
    VkCommandBuffer *cbs = malloc((s[count - 1].commandBufferCount + 1) * sizeof(*cbs));
    VkResult r;
    if (!c || !cbs) {
        free(c), free(cbs);
        pthread_mutex_unlock(&d->lock);
        told_nocopy();
        return d->submit(q, count, s, f);
    }
    memcpy(c, s, count * sizeof(*c));
    if (s[count - 1].commandBufferCount) memcpy(cbs, s[count - 1].pCommandBuffers, s[count - 1].commandBufferCount * sizeof(*cbs));
    cbs[s[count - 1].commandBufferCount] = cb;
    c[count - 1].commandBufferCount++;
    c[count - 1].pCommandBuffers = cbs;
    d->submits++;
    r = d->submit(q, count, c, f);
    /* an empty submission: its fence signals once everything before it on the queue (the copy) is done */
    /* the submission failed (a lost device): the fence stays unsignalled and the slot is not taken again */
    if (r == VK_SUCCESS) d->submit(q, 0, NULL, d->ring[slot].fence);
    pthread_mutex_unlock(&d->lock);
    free(c), free(cbs);
    static int told;
    if (r == VK_SUCCESS && !__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
        VKB_INFO("export twin: first twin -> LINEAR copy added to a submission (device %u)", d->t->id);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL tw_QueueSubmit2(VkQueue q, uint32_t count, const VkSubmitInfo2 *s, VkFence f)
{
    tw_dev *d = cur();
    if (!count || !__atomic_load_n(&d->live, __ATOMIC_ACQUIRE)) return d->submit2(q, count, s, f);
    pthread_mutex_lock(&d->lock);
    uint32_t bits = 0;
    for (uint32_t i = 0; i < count; i++)
        for (uint32_t k = 0; k < s[i].commandBufferInfoCount; k++) bits |= marked(d, s[i].pCommandBufferInfos[k].commandBuffer);
    int slot = -1;
    VkCommandBuffer cb = bits ? copy_cb(d, q, bits, &slot) : NULL;
    if (bits && !cb) told_nocopy();
    if (!cb) {
        pthread_mutex_unlock(&d->lock);
        return d->submit2(q, count, s, f);
    }
    uint32_t last = s[count - 1].commandBufferInfoCount;
    VkSubmitInfo2 *c = malloc(count * sizeof(*c));
    VkCommandBufferSubmitInfo *cbs = malloc((last + 1) * sizeof(*cbs));
    if (!c || !cbs) {
        free(c), free(cbs);
        pthread_mutex_unlock(&d->lock);
        told_nocopy();
        return d->submit2(q, count, s, f);
    }
    memcpy(c, s, count * sizeof(*c));
    if (last) memcpy(cbs, s[count - 1].pCommandBufferInfos, last * sizeof(*cbs));
    cbs[last] = (VkCommandBufferSubmitInfo){VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, NULL, cb, last ? cbs[0].deviceMask : 0};
    c[count - 1].commandBufferInfoCount = last + 1;
    c[count - 1].pCommandBufferInfos = cbs;
    d->submits++;
    VkResult r = d->submit2(q, count, c, f);
    if (r == VK_SUCCESS) d->submit2(q, 0, NULL, d->ring[slot].fence);
    pthread_mutex_unlock(&d->lock);
    free(c), free(cbs);
    return r;
}

void vkb_twin_device_install(vkb_srv_table *t)
{
    if (t->id >= 4096 || !vkb_dab_on() || twin_off()) return;
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateImage || !dt->vkDestroyImage || !dt->vkCreateImageView || !dt->vkGetImageMemoryRequirements || !dt->vkAllocateMemory ||
        !dt->vkFreeMemory || !dt->vkBindImageMemory || !dt->vkCmdPipelineBarrier || !dt->vkBeginCommandBuffer || !dt->vkQueueSubmit ||
        !dt->vkGetDeviceQueue || !t->real.vkCmdCopyImage || !t->real.vkGetFenceStatus)
        return;
    tw_dev *d = calloc(1, sizeof(*d));
    if (!d) return;
    pthread_mutex_init(&d->lock, NULL);
    d->t = t;
    d->create_image = dt->vkCreateImage;
    d->destroy_image = dt->vkDestroyImage;
    d->create_view = dt->vkCreateImageView;
    d->image_reqs = dt->vkGetImageMemoryRequirements;
    d->alloc = dt->vkAllocateMemory;
    d->free_mem = dt->vkFreeMemory;
    d->bind = dt->vkBindImageMemory;
    d->barrier = dt->vkCmdPipelineBarrier;
    d->barrier2 = dt->vkCmdPipelineBarrier2;
    d->begin = dt->vkBeginCommandBuffer;
    d->submit = dt->vkQueueSubmit;
    d->submit2 = dt->vkQueueSubmit2;
    d->get_queue = dt->vkGetDeviceQueue;
    d->get_queue2 = dt->vkGetDeviceQueue2;
    d->clear = dt->vkCmdClearColorImage;
    d->copy = dt->vkCmdCopyImage;
    d->copy2 = dt->vkCmdCopyImage2;
    d->buf2img = dt->vkCmdCopyBufferToImage;
    d->buf2img2 = dt->vkCmdCopyBufferToImage2;
    d->img2buf = dt->vkCmdCopyImageToBuffer;
    d->img2buf2 = dt->vkCmdCopyImageToBuffer2;
    d->blit = dt->vkCmdBlitImage;
    d->blit2 = dt->vkCmdBlitImage2;
    d->resolve = dt->vkCmdResolveImage;
    d->resolve2 = dt->vkCmdResolveImage2;
    devs[t->id] = d;
#define TW_HOOK(field, fn, saved) do { if (saved) dt->field = fn; } while (0)
    TW_HOOK(vkCmdClearColorImage, tw_CmdClearColorImage, d->clear);
    TW_HOOK(vkCmdCopyImage, tw_CmdCopyImage, d->copy);
    TW_HOOK(vkCmdCopyImage2, tw_CmdCopyImage2, d->copy2);
    TW_HOOK(vkCmdCopyBufferToImage, tw_CmdCopyBufferToImage, d->buf2img);
    TW_HOOK(vkCmdCopyBufferToImage2, tw_CmdCopyBufferToImage2, d->buf2img2);
    TW_HOOK(vkCmdCopyImageToBuffer, tw_CmdCopyImageToBuffer, d->img2buf);
    TW_HOOK(vkCmdCopyImageToBuffer2, tw_CmdCopyImageToBuffer2, d->img2buf2);
    TW_HOOK(vkCmdBlitImage, tw_CmdBlitImage, d->blit);
    TW_HOOK(vkCmdBlitImage2, tw_CmdBlitImage2, d->blit2);
    TW_HOOK(vkCmdResolveImage, tw_CmdResolveImage, d->resolve);
    TW_HOOK(vkCmdResolveImage2, tw_CmdResolveImage2, d->resolve2);
#undef TW_HOOK
    dt->vkCreateImage = tw_CreateImage;
    dt->vkDestroyImage = tw_DestroyImage;
    dt->vkCreateImageView = tw_CreateImageView;
    dt->vkCmdPipelineBarrier = tw_CmdPipelineBarrier;
    if (d->barrier2) dt->vkCmdPipelineBarrier2 = tw_CmdPipelineBarrier2;
    dt->vkBeginCommandBuffer = tw_BeginCommandBuffer;
    dt->vkQueueSubmit = tw_QueueSubmit;
    if (d->submit2) dt->vkQueueSubmit2 = tw_QueueSubmit2;
    dt->vkGetDeviceQueue = tw_GetDeviceQueue;
    if (d->get_queue2) dt->vkGetDeviceQueue2 = tw_GetDeviceQueue2;
}

void vkb_twin_device_destroy(vkb_srv_table *t)
{
    if (t->id >= 4096 || !devs[t->id]) return;
    tw_dev *d = devs[t->id];
    devs[t->id] = NULL;
    const vkb_dispatch *r = &t->real;
    if (d->copies) VKB_INFO("export twin, device %u: %llu copy(ies) in %llu submission(s)", t->id, d->copies, d->submits);
    for (int i = 0; i < TW_RING; i++)
        if (d->ring[i].used) r->vkDestroyFence(t->device, d->ring[i].fence, NULL);
    for (int i = 0; i < TW_FAMS; i++)
        if (d->pool[i]) r->vkDestroyCommandPool(t->device, d->pool[i], NULL);
    for (int i = 0; i < TW_MAX; i++)
        if (d->tw[i].live) {
            r->vkDestroyImage(t->device, d->tw[i].opt, NULL);
            r->vkFreeMemory(t->device, d->tw[i].mem, NULL);
        }
    pthread_mutex_destroy(&d->lock);
    free(d);
}
