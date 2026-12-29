/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * HUD tap (frame warp v2 route B, dev only: debug.droiddeck.lw = 5; host tests VKBRIDGE_HUD_TAP=1).
 *
 * vkd3d's mb_hud_tap copies a game's clean scene S and its final F (scene + HUD + halo) into slot images each real frame and names
 * them (vkSetDebugUtilsObjectNameEXT 'mbhud:S|F:<k>:<layout>:<w>:<h>:<vkformat>'); the client turns the names into vkbHudSlot and the
 * tap label after the copies into vkbHudTap, sent right after the vkQueueSubmit that carries it (client/hudtap.c). Here, at
 * vkbHudTap, the slot's S and F are copied on that same queue (after the game's submit, so after vkd3d's copies) into images of the
 * server's own (S -> RGBA16F by a blit, F -> RGBA8), a ring of 3, each with a fence. DroidDeck's compositor (same process) pulls the
 * newest completed one (vkb_hud_tap_latest, default visibility; found like vkb_dmabuf_ahb_lookup) and gives it back when its repeat
 * is done (vkb_hud_tap_release). Android: the images are AHardwareBuffer-exported for the compositor's own VkDevice; host: LINEAR
 * host-visible, and VKBRIDGE_HUD_TAP_DUMP=<dir> writes each completed copy (tests). Nothing here runs unless the capability was
 * given (vkb_hudtap_setting): an older client never sends the messages, a client never sends them to a server that did not say so.
 */
#include "vkb_server.h"
#include "gen/vkb_server_gen.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
struct AHardwareBuffer;
#include <vulkan/vulkan_android.h>
#include <dlfcn.h>
#endif

#define HT_SLOTS 4u /* vkd3d's ring is 3 */
#include "server_hudtap_ring.h" /* HT_RING (4) and the slot pick */

struct ht_src {
    VkImage img;
    VkImageLayout layout;
    VkFormat fmt;
    uint32_t w, h;
};

struct ht_out {
    VkImage img[2];
    VkDeviceMemory mem[2];
    void *host[2];   /* host: mapped LINEAR pixels */
    void *ahb[2];    /* Android: AHardwareBuffer * */
    VkFence fence;
    uint32_t w, h;
    uint64_t serial;
    int pending;     /* copy submitted, result not handed out yet */
    int in_use;      /* the compositor holds it */
    int64_t submit_ns;
};

static struct {
    pthread_mutex_t lock;
    VkDevice device;
    const vkb_dispatch *dt;
    VkPhysicalDeviceMemoryProperties mp;
    /* the driver's own vkGetFenceStatus: the hand-out runs on the compositor's thread, where the server's layered one (server_syncfb.c,
     * per-thread current table) has no table and answers VK_ERROR_DEVICE_LOST (s8h36 Ultra: copies 1061, handed 0) */
    PFN_vkGetFenceStatus fence_status;
    struct ht_src src[HT_SLOTS][2];
    struct ht_out out[HT_RING];
    uint32_t next;
    VkCommandPool pool;
    uint32_t pool_family;
    VkCommandBuffer cmd[HT_RING];
    uint64_t taps, skipped_busy, skipped_unknown, handed;
    int64_t last_log_ns;
} ht = {PTHREAD_MUTEX_INITIALIZER};

uint32_t vkb_hudtap_setting(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_HUD_TAP");
        v = e && e[0] == '1';
#ifdef __ANDROID__
        char buf[PROP_VALUE_MAX] = "";
        __system_property_get("debug.droiddeck.lw", buf);
        if (!strcmp(buf, "5")) v = 1;
#endif
        if (v) VKB_INFO("hud tap: on (frame warp v2 route B, dev): clients may send vkbHudSlot / vkbHudTap");
    }
    return (uint32_t)v;
}

static int64_t ht_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

#ifndef __ANDROID__ /* host: LINEAR host-visible copies (Android imports AHardwareBuffers) */
static int ht_memtype(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < ht.mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (ht.mp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}
#endif

#ifdef __ANDROID__
/* The copies' AHardwareBuffers are allocated here and imported into the game's device (the compositor imports the same buffers into
 * its own): an export through vkGetMemoryAndroidHardwareBufferANDROID needs the AHardwareBuffer extension on the game's device for
 * the export itself, and a dma-heap device does not have it (s8h36 Ultra: 'could not make the 1280x720 copies'). */
typedef struct {
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, rfu0;
    uint64_t rfu1;
} ht_ahb_desc;
#define HT_AHB_R16G16B16A16_FLOAT 0x16
#define HT_AHB_R8G8B8A8_UNORM 0x1
#define HT_AHB_GPU_SAMPLED_IMAGE (1ull << 8)
#define HT_AHB_GPU_COLOR_OUTPUT (1ull << 9)
static struct {
    int state;
    int (*allocate)(const ht_ahb_desc *, struct AHardwareBuffer **);
    void (*release)(struct AHardwareBuffer *);
} hta;
static int ht_ahb_ok(void)
{
    if (hta.state) return hta.state > 0;
    hta.state = -1;
    void *h = dlopen("libnativewindow.so", RTLD_NOW);
    if (!h) h = dlopen("libandroid.so", RTLD_NOW);
    if (!h) return 0;
    *(void **)&hta.allocate = dlsym(h, "AHardwareBuffer_allocate");
    *(void **)&hta.release = dlsym(h, "AHardwareBuffer_release");
    if (hta.allocate && hta.release) hta.state = 1;
    return hta.state > 0;
}
#endif

#ifndef __ANDROID__
static void ht_selfpull_start(void);
static void *ht_selfpull_once(void *arg);
#endif

/* why the last ht_out_make failed (the warning names it) */
static const char *ht_why = "";
static int ht_vr;

static void ht_out_free(struct ht_out *o)
{
    const vkb_dispatch *dt = ht.dt;
    for (int i = 0; i < 2; i++) {
        if (o->host[i]) dt->vkUnmapMemory(ht.device, o->mem[i]);
        if (o->img[i]) dt->vkDestroyImage(ht.device, o->img[i], NULL);
        if (o->mem[i]) dt->vkFreeMemory(ht.device, o->mem[i], NULL);
#ifdef __ANDROID__
        if (o->ahb[i] && hta.release) hta.release((struct AHardwareBuffer *)o->ahb[i]); /* ours (allocated in ht_out_make) */
#endif
    }
    if (o->fence) dt->vkDestroyFence(ht.device, o->fence, NULL);
    memset(o, 0, sizeof(*o));
}

static int ht_out_make(struct ht_out *o, uint32_t w, uint32_t h)
{
    const vkb_dispatch *dt = ht.dt;
    static const VkFormat fmts[2] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
    VkResult vr = VK_SUCCESS;
    ht_why = "", ht_vr = 0;
#define HT_FAIL(why_, vr_) do { ht_why = (why_); ht_vr = (int)(vr_); goto fail; } while (0)
    for (int i = 0; i < 2; i++) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmts[i];
        ci.extent = (VkExtent3D){w, h, 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
#ifdef __ANDROID__
        PFN_vkGetAndroidHardwareBufferPropertiesANDROID ahb_props = vkb_mem_gdpa ?
            (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)vkb_mem_gdpa(ht.device, "vkGetAndroidHardwareBufferPropertiesANDROID") : NULL;
        if (!ht_ahb_ok()) HT_FAIL("no AHardwareBuffer_allocate", 0);
        if (!ahb_props) HT_FAIL("the device has no vkGetAndroidHardwareBufferPropertiesANDROID (AHardwareBuffer extension off)", 0);
        ht_ahb_desc d = {w, h, 1, i ? HT_AHB_R8G8B8A8_UNORM : HT_AHB_R16G16B16A16_FLOAT, HT_AHB_GPU_SAMPLED_IMAGE | HT_AHB_GPU_COLOR_OUTPUT,
                         0, 0, 0};
        struct AHardwareBuffer *ahb = NULL;
        int ar = hta.allocate(&d, &ahb);
        if (ar != 0 || !ahb) HT_FAIL(i ? "AHardwareBuffer_allocate RGBA8" : "AHardwareBuffer_allocate RGBA16F", ar);
        o->ahb[i] = ahb;
        VkAndroidHardwareBufferFormatPropertiesANDROID fp = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
        VkAndroidHardwareBufferPropertiesANDROID hp = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, &fp};
        if ((vr = ahb_props(ht.device, ahb, &hp)) != VK_SUCCESS) HT_FAIL("vkGetAndroidHardwareBufferPropertiesANDROID", vr);
        if (fp.format != fmts[i] || !hp.memoryTypeBits) HT_FAIL("the buffer's Vulkan format or memory types", fp.format);
        VkExternalMemoryImageCreateInfo ei = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, NULL,
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
        ci.pNext = &ei;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        if ((vr = dt->vkCreateImage(ht.device, &ci, NULL, &o->img[i])) != VK_SUCCESS) HT_FAIL("vkCreateImage (AHardwareBuffer)", vr);
        VkImportAndroidHardwareBufferInfoANDROID ii = {VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, NULL, ahb};
        VkMemoryDedicatedAllocateInfo di = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &ii, o->img[i], VK_NULL_HANDLE};
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &di, hp.allocationSize,
                                   (uint32_t)__builtin_ctz(hp.memoryTypeBits)};
        if ((vr = dt->vkAllocateMemory(ht.device, &ai, NULL, &o->mem[i])) != VK_SUCCESS) HT_FAIL("vkAllocateMemory (import)", vr);
        if ((vr = dt->vkBindImageMemory(ht.device, o->img[i], o->mem[i], 0)) != VK_SUCCESS) HT_FAIL("vkBindImageMemory", vr);
#else
        ci.tiling = VK_IMAGE_TILING_LINEAR;
        if ((vr = dt->vkCreateImage(ht.device, &ci, NULL, &o->img[i])) != VK_SUCCESS) HT_FAIL("vkCreateImage", vr);
        VkMemoryRequirements req;
        dt->vkGetImageMemoryRequirements(ht.device, o->img[i], &req);
        int t = ht_memtype(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (t < 0) HT_FAIL("no host-visible memory type", 0);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, (uint32_t)t};
        if ((vr = dt->vkAllocateMemory(ht.device, &ai, NULL, &o->mem[i])) != VK_SUCCESS) HT_FAIL("vkAllocateMemory", vr);
        if ((vr = dt->vkBindImageMemory(ht.device, o->img[i], o->mem[i], 0)) != VK_SUCCESS) HT_FAIL("vkBindImageMemory", vr);
        if ((vr = dt->vkMapMemory(ht.device, o->mem[i], 0, VK_WHOLE_SIZE, 0, &o->host[i])) != VK_SUCCESS) HT_FAIL("vkMapMemory", vr);
#endif
    }
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if ((vr = dt->vkCreateFence(ht.device, &fi, NULL, &o->fence)) != VK_SUCCESS) HT_FAIL("vkCreateFence", vr);
#undef HT_FAIL
    o->w = w, o->h = h;
    return 0;
fail:
    ht_out_free(o);
    return -1;
}

static void ht_device_set(vkb_srv_call *c)
{
    if (ht.device == c->table->device) return;
    if (ht.device) { /* another device: start over (one game device at a time) */
        for (uint32_t i = 0; i < HT_RING; i++) ht_out_free(&ht.out[i]);
        if (ht.pool) ht.dt->vkDestroyCommandPool(ht.device, ht.pool, NULL);
        ht.pool = VK_NULL_HANDLE;
    }
    memset(ht.src, 0, sizeof(ht.src));
    ht.device = c->table->device;
    ht.dt = c->dt;
    ht.fence_status = vkb_mem_gdpa ? (PFN_vkGetFenceStatus)vkb_mem_gdpa(ht.device, "vkGetFenceStatus") : NULL;
    const vkb_srv_table *inst = c->table->parent;
    memset(&ht.mp, 0, sizeof(ht.mp));
    if (inst && inst->dt.vkGetPhysicalDeviceMemoryProperties)
        inst->dt.vkGetPhysicalDeviceMemoryProperties(c->table->physical, &ht.mp);
}

/* vkbHudSlot: device, image, role (0 = S, 1 = F), slot k, vkd3d's layout for it, VkFormat, w, h */
void vkb_sv_vkbHudSlot(vkb_srv_call *c)
{
    VkDevice device = (VkDevice)(uintptr_t)vkb_dec_u64(&c->d);
    VkImage img = (VkImage)(uintptr_t)vkb_dec_u64(&c->d);
    uint32_t role = vkb_dec_u32(&c->d), k = vkb_dec_u32(&c->d), layout = vkb_dec_u32(&c->d), fmt = vkb_dec_u32(&c->d);
    uint32_t w = vkb_dec_u32(&c->d), h = vkb_dec_u32(&c->d);
    if (c->d.err || !c->table || !c->table->is_device || c->table->device != device || role > 1 || k >= HT_SLOTS || !w || !h ||
        w > 8192 || h > 8192 || !vkb_hudtap_setting()) {
        vkb_srv_bad_message(c);
        return;
    }
    pthread_mutex_lock(&ht.lock);
    ht_device_set(c);
    ht.src[k][role] = (struct ht_src){img, (VkImageLayout)layout, (VkFormat)fmt, w, h};
    pthread_mutex_unlock(&ht.lock);
    VKB_ONCE(VKB_LOG_INFO, "hud tap: slot images named by the game (first: slot %u %s %ux%u format %u layout %u)", k, role ? "F" : "S", w,
             h, fmt, layout);
}

static void ht_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da)
{
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = sa, b.dstAccessMask = da, b.oldLayout = from, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    ht.dt->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkImageLayout ht_xfer(VkImageLayout l, VkImageLayout x)
{
    return l == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : x;
}

#ifndef __ANDROID__
static void ht_dump(const struct ht_out *o)
{
    const char *dir = getenv("VKBRIDGE_HUD_TAP_DUMP");
    if (!dir || !*dir) return;
    static const char *nm[2] = {"S-rgba16f", "F-rgba8"};
    static const uint32_t bpp[2] = {8, 4};
    for (int i = 0; i < 2; i++) {
        VkImageSubresource sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        VkSubresourceLayout lo;
        ht.dt->vkGetImageSubresourceLayout(ht.device, o->img[i], &sr, &lo);
        char path[1024];
        snprintf(path, sizeof(path), "%s/hudtap-%llu-%s-%ux%u.raw", dir, (unsigned long long)o->serial, nm[i], o->w, o->h);
        FILE *f = fopen(path, "wb");
        if (!f) continue;
        for (uint32_t y = 0; y < o->h; y++) fwrite((const char *)o->host[i] + lo.offset + y * lo.rowPitch, 1, (size_t)o->w * bpp[i], f);
        fclose(f);
    }
}
#endif

/* vkbHudTap: device, queue, its family, slot k, serial. The slot was written by the command buffers just submitted on the queue. */
void vkb_sv_vkbHudTap(vkb_srv_call *c)
{
    VkDevice device = (VkDevice)(uintptr_t)vkb_dec_u64(&c->d);
    VkQueue queue = (VkQueue)(uintptr_t)vkb_dec_u64(&c->d);
    uint32_t family = vkb_dec_u32(&c->d), k = vkb_dec_u32(&c->d);
    uint64_t serial = vkb_dec_u64(&c->d);
    if (c->d.err || !c->table || !c->table->is_device || c->table->device != device || !queue || k >= HT_SLOTS ||
        !vkb_hudtap_setting()) {
        vkb_srv_bad_message(c);
        return;
    }
    const vkb_dispatch *dt = c->dt;
    pthread_mutex_lock(&ht.lock);
    ht_device_set(c);
    const struct ht_src *s = &ht.src[k][0], *f = &ht.src[k][1];
    if (!s->img || !f->img || s->w != f->w || s->h != f->h) {
        ht.skipped_unknown++;
        pthread_mutex_unlock(&ht.lock);
        return;
    }
    if (!ht.pool || ht.pool_family != family) {
        if (ht.pool) dt->vkDestroyCommandPool(ht.device, ht.pool, NULL);
        ht.pool = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      family};
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE,
                                          VK_COMMAND_BUFFER_LEVEL_PRIMARY, HT_RING};
        if (dt->vkCreateCommandPool(ht.device, &pi, NULL, &ht.pool) != VK_SUCCESS) {
            ht.pool = VK_NULL_HANDLE;
            pthread_mutex_unlock(&ht.lock);
            return;
        }
        ai.commandPool = ht.pool;
        if (dt->vkAllocateCommandBuffers(ht.device, &ai, ht.cmd) != VK_SUCCESS) {
            dt->vkDestroyCommandPool(ht.device, ht.pool, NULL);
            ht.pool = VK_NULL_HANDLE;
            pthread_mutex_unlock(&ht.lock);
            return;
        }
        ht.pool_family = family;
    }
    /* the ring entry: never one the compositor holds or whose copy is still running */
    int in_use[HT_RING], copying[HT_RING];
    for (uint32_t j = 0; j < HT_RING; j++) {
        const struct ht_out *q = &ht.out[j];
        in_use[j] = q->in_use;
        copying[j] = q->fence && q->pending && dt->vkGetFenceStatus(ht.device, q->fence) != VK_SUCCESS; /* as before: not done = busy */
    }
    const int pick = ht_ring_pick(ht.next, in_use, copying);
    if (pick < 0) {
        ht.skipped_busy++;
        pthread_mutex_unlock(&ht.lock);
        return;
    }
    const uint32_t i = (uint32_t)pick;
    struct ht_out *o = &ht.out[i];
    if (o->img[0] && (o->w != s->w || o->h != s->h)) ht_out_free(o);
    if (!o->img[0] && ht_out_make(o, s->w, s->h) != 0) {
        VKB_ONCE(VKB_LOG_WARN, "hud tap: could not make the %ux%u copies (%s, result %d); the tap stays off", s->w, s->h, ht_why, ht_vr);
        pthread_mutex_unlock(&ht.lock);
        return;
    }
    VkCommandBuffer cb = ht.cmd[i];
    dt->vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    dt->vkBeginCommandBuffer(cb, &bi);
    const VkImageLayout sl = ht_xfer(s->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL), fl = ht_xfer(f->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    ht_barrier(cb, s->img, s->layout, sl, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    ht_barrier(cb, f->img, f->layout, fl, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    for (int j = 0; j < 2; j++)
        ht_barrier(cb, o->img[j], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)s->w, (int32_t)s->h, 1}},
                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)s->w, (int32_t)s->h, 1}}};
    dt->vkCmdBlitImage(cb, s->img, sl, o->img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST); /* S -> RGBA16F */
    VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {s->w, s->h, 1}};
    if (f->fmt == VK_FORMAT_R8G8B8A8_UNORM || f->fmt == VK_FORMAT_R8G8B8A8_SRGB || f->fmt == VK_FORMAT_R8G8B8A8_UINT)
        dt->vkCmdCopyImage(cb, f->img, fl, o->img[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp); /* same bytes */
    else
        dt->vkCmdBlitImage(cb, f->img, fl, o->img[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST); /* BGRA etc. */
    ht_barrier(cb, s->img, sl, s->layout, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    ht_barrier(cb, f->img, fl, f->layout, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    for (int j = 0; j < 2; j++)
        ht_barrier(cb, o->img[j], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_MEMORY_READ_BIT);
    dt->vkEndCommandBuffer(cb);
    dt->vkResetFences(ht.device, 1, &o->fence);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    if (dt->vkQueueSubmit(queue, 1, &si, o->fence) == VK_SUCCESS) {
        o->serial = serial, o->pending = 1, o->submit_ns = ht_now();
#ifndef __ANDROID__
        ht_selfpull_start();
#endif
        ht.next = (i + 1) % HT_RING;
        ht.taps++;
    }
    const int64_t now = ht_now();
    if (!ht.last_log_ns || now - ht.last_log_ns > 10000000000LL) {
        ht.last_log_ns = now;
        VKB_INFO("hud tap: copies %llu (serial %llu, %ux%u), handed to the compositor %llu; skipped: ring busy %llu, slot unknown %llu",
                 (unsigned long long)ht.taps, (unsigned long long)serial, s->w, s->h, (unsigned long long)ht.handed,
                 (unsigned long long)ht.skipped_busy, (unsigned long long)ht.skipped_unknown);
    }
    pthread_mutex_unlock(&ht.lock);
#ifndef __ANDROID__
    if (getenv("VKBRIDGE_HUD_TAP_DUMP")) { /* tests: wait for this copy and write it */
        dt->vkWaitForFences(ht.device, 1, &o->fence, VK_TRUE, 2000000000ull);
        pthread_mutex_lock(&ht.lock);
        ht_dump(o);
        pthread_mutex_unlock(&ht.lock);
        /* the copy is done and the game's device still lives: a thread outside the server pulls it now and is waited for (the
         * polling self-pull below could lose the race with the test client's device teardown: flaky on a loaded host) */
        if (getenv("VKBRIDGE_HUD_TAP_SELFPULL")) {
            pthread_t th;
            if (pthread_create(&th, NULL, ht_selfpull_once, NULL) == 0) pthread_join(th, NULL);
        }
    }
#endif
}

/* the game's device goes (server_instance.c vkDestroyDevice, before the device): the copies and the pool go with it */
void vkb_hudtap_device_gone(VkDevice device)
{
    pthread_mutex_lock(&ht.lock);
    if (ht.device == device && ht.dt) {
        ht.dt->vkDeviceWaitIdle(device);
        for (uint32_t i = 0; i < HT_RING; i++) ht_out_free(&ht.out[i]);
        if (ht.pool) ht.dt->vkDestroyCommandPool(device, ht.pool, NULL);
        ht.pool = VK_NULL_HANDLE;
        memset(ht.src, 0, sizeof(ht.src));
        ht.device = VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&ht.lock);
}

/* The compositor's pull (default visibility): the newest completed copy with a serial after `after`, held until released.
 * 1 = *out filled, 0 = none. */
struct vkb_hud_tap {
    uint32_t abi;        /* 1 */
    uint32_t w, h;
    uint64_t serial;
    void *ahb_scene;     /* Android: AHardwareBuffer *, RGBA16F linear light */
    void *ahb_final;     /* Android: AHardwareBuffer *, RGBA8 sRGB-encoded */
    int64_t submit_ns;   /* CLOCK_MONOTONIC */
};

__attribute__((visibility("default"))) int vkb_hud_tap_latest(struct vkb_hud_tap *out, uint64_t after);
__attribute__((visibility("default"))) void vkb_hud_tap_release(uint64_t serial);
#ifndef __ANDROID__
/* tests (VKBRIDGE_HUD_TAP_SELFPULL=1): a thread outside the server pulls the taps as the compositor does from its own thread */
static void *ht_selfpull(void *arg)
{
    (void)arg;
    uint64_t last = 0, got = 0;
    for (int k = 0; k < 500; k++) {
        struct vkb_hud_tap t;
        if (vkb_hud_tap_latest(&t, last) == 1) {
            if (!got++) VKB_INFO("hud tap: self-pull got a tap (serial %llu) from a thread outside the server", (unsigned long long)t.serial);
            last = t.serial;
            vkb_hud_tap_release(t.serial);
        }
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}
static void *ht_selfpull_once(void *arg)
{
    (void)arg;
    struct vkb_hud_tap t;
    if (vkb_hud_tap_latest(&t, 0) == 1) {
        VKB_INFO("hud tap: self-pull got a tap (serial %llu) from a thread outside the server", (unsigned long long)t.serial);
        vkb_hud_tap_release(t.serial);
    }
    return NULL;
}
static void ht_selfpull_start(void)
{
    static int started;
    if (started || !getenv("VKBRIDGE_HUD_TAP_SELFPULL")) return;
    started = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, ht_selfpull, NULL) == 0) pthread_detach(th);
}
#endif

__attribute__((visibility("default"))) int vkb_hud_tap_latest(struct vkb_hud_tap *out, uint64_t after)
{
    int got = 0;
    if (!out || !vkb_hudtap_setting()) return 0;
    pthread_mutex_lock(&ht.lock);
    int best = -1;
    for (uint32_t i = 0; i < HT_RING; i++) {
        struct ht_out *o = &ht.out[i];
        if (!o->img[0] || !o->pending || o->in_use || o->serial <= after) continue;
        if (!ht.fence_status || ht.fence_status(ht.device, o->fence) != VK_SUCCESS) continue;
        if (best < 0 || o->serial > ht.out[best].serial) best = (int)i;
    }
    if (best >= 0) {
        struct ht_out *o = &ht.out[best];
        o->in_use = 1;
        out->abi = 1, out->w = o->w, out->h = o->h, out->serial = o->serial;
        out->ahb_scene = o->ahb[0], out->ahb_final = o->ahb[1], out->submit_ns = o->submit_ns;
        ht.handed++;
        got = 1;
    }
    pthread_mutex_unlock(&ht.lock);
    return got;
}

__attribute__((visibility("default"))) void vkb_hud_tap_release(uint64_t serial)
{
    pthread_mutex_lock(&ht.lock);
    for (uint32_t i = 0; i < HT_RING; i++)
        if (ht.out[i].in_use && ht.out[i].serial == serial) ht.out[i].in_use = 0;
    pthread_mutex_unlock(&ht.lock);
}
