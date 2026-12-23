/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * dmabufmod_check: Xwayland's import of a dma-buf exported at one of the driver's own (compressed) DRM modifiers, in
 * the desktop mode (a player log: XRing O3, Mali-G2-Ultra r56p0; Mali-G925, G715 and G1-Ultra the same). Zink makes
 * every shareable image from the modifier list it is given and picks the last modifier the driver takes, so the
 * exporter (Xwayland's own pixmaps, Steam's browser window over DRI3) is made at a compressed modifier, about a byte a
 * texel (88x88 BGRA8 in 12288 bytes), with a plane-0 row pitch far over a texel row (2048 bytes). The importer lays
 * the dma-buf out LINEAR at that pitch (Zink takes a buffer that comes without a modifier as LINEAR) and asks for
 * 178528 bytes: the import fails (VK_ERROR_INVALID_EXTERNAL_HANDLE), the X server answers BadAlloc, Steam's window
 * never shows.
 * Host imitation: VKBRIDGE_FAKE_MISSING=modpitch (a memory plane's row pitch at a modifier other than LINEAR reads 16
 * times what the driver says, as Mali's does) with the export emulation on (dmabufexport,
 * VKBRIDGE_TEST_EXPORT_PAGES=driver).
 *   A  88x88 and 1575x990 (the log's shapes), exported from Zink's list (every one-plane modifier, LINEAR too), red; the
 *      importer at the LINEAR modifier with the export's plane-0 layout: its memory requirement fits in the dma-buf, the
 *      import binds, red is read out of it, and the description the importer was given passes the compositor's
 *      linux-dmabuf check (KWin: offset + pitch * height <= the dma-buf's size, lseek(fd, 0, SEEK_END), whatever the
 *      modifier). Xwayland forwards that same description to KWin for its window pixmaps; test75 made the import fit at
 *      the export's modifier and KWin dropped Xwayland on exactly this check ("invalid buffer stride of height for plane 0")
 *   B  88x88 from the list without LINEAR (a list the bridge leaves as it is): made at a modifier other than LINEAR; an
 *      importer that names it: fits, binds, red
 *   C  88x88: a LINEAR export imported at the LINEAR modifier (works today): fits, binds, red, passes the compositor's check
 * Exit status 0 only if all pass.
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DMABUF VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
#define FMT VK_FORMAT_B8G8R8A8_UNORM

static int failures, checks;

static void check(int ok, const char *what, const char *detail)
{
    checks++;
    if (!ok) failures++;
    printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail && *detail ? ": " : "", detail ? detail : "");
    fflush(stdout);
}

typedef struct {
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue queue;
    VkCommandPool pool;
    uint32_t qf;
    VkPhysicalDeviceMemoryProperties mp;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    uint64_t mods[64];
    uint32_t nmods;
    uint64_t nolin[64]; /* the same without LINEAR */
    uint32_t nnolin;
} ctx;

#define I(name) ((PFN_##name)c->gipa(c->inst, #name))
#define D(name) ((PFN_##name)c->gdpa(c->dev, #name))

static VkImageUsageFlags USAGE = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

static int setup(ctx *c)
{
    memset(c, 0, sizeof(*c));
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return 0;
    c->gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "dmabufmod_check", 1, NULL, 0, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app};
    if (I(vkCreateInstance)(&ici, NULL, &c->inst) != VK_SUCCESS) return 0;
    uint32_t n = 1;
    I(vkEnumeratePhysicalDevices)(c->inst, &n, &c->pd);
    if (!n) return 0;
    I(vkGetPhysicalDeviceMemoryProperties)(c->pd, &c->mp);
    uint32_t nq = 8;
    VkQueueFamilyProperties qp[8];
    I(vkGetPhysicalDeviceQueueFamilyProperties)(c->pd, &nq, qp);
    for (uint32_t i = 0; i < nq; i++)
        if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            c->qf = i;
            break;
        }
    /* the modifiers of one memory plane the format takes for what the images do (Zink's list: every one, LINEAR too) */
    VkDrmFormatModifierPropertiesEXT mp[64];
    VkDrmFormatModifierPropertiesListEXT ml = {VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT, NULL, 64, mp};
    VkFormatProperties2 fp = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &ml};
    I(vkGetPhysicalDeviceFormatProperties2)(c->pd, FMT, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    for (uint32_t i = 0; i < ml.drmFormatModifierCount && c->nmods < 64; i++)
        if (mp[i].drmFormatModifierPlaneCount == 1 && (mp[i].drmFormatModifierTilingFeatures & need) == need) {
            c->mods[c->nmods++] = mp[i].drmFormatModifier;
            if (mp[i].drmFormatModifier) c->nolin[c->nnolin++] = mp[i].drmFormatModifier;
        }
    float prio = 1.0f;
    const char *exts[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier"};
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, c->qf, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 3, exts, NULL};
    if (I(vkCreateDevice)(c->pd, &dci, NULL, &c->dev) != VK_SUCCESS) return 0;
    c->gdpa = (PFN_vkGetDeviceProcAddr)c->gipa(c->inst, "vkGetDeviceProcAddr");
    D(vkGetDeviceQueue)(c->dev, c->qf, 0, &c->queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, c->qf};
    return D(vkCreateCommandPool)(c->dev, &pci, NULL, &c->pool) == VK_SUCCESS;
}

static uint32_t pick_type(ctx *c, uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < c->mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (c->mp.memoryTypes[i].propertyFlags & want) == want) return i;
    for (uint32_t i = 0; i < c->mp.memoryTypeCount; i++)
        if (bits & (1u << i)) return i;
    return UINT32_MAX;
}

static void barrier(ctx *c, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT,
                              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to, VK_QUEUE_FAMILY_IGNORED,
                              VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    D(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static int submit(ctx *c, VkCommandBuffer cb)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    return D(vkQueueSubmit)(c->queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS && D(vkQueueWaitIdle)(c->queue) == VK_SUCCESS;
}

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    int fd;
    uint32_t w, h;
    uint64_t mod;
    VkSubresourceLayout plane;
} xport;

enum { ZINK_LIST, LINEAR_LIST, NO_LINEAR_LIST };

/* Zink's shareable image: DRM-modifier tiling from a modifier list (Zink's whole one, LINEAR alone, or the list without
 * LINEAR), DMA_BUF, dedicated exportable memory, cleared to red, exported. want: 0 the export must be LINEAR, 1 at a
 * modifier other than LINEAR, -1 either (reported). */
static int export_image(ctx *c, xport *x, uint32_t w, uint32_t h, int kind, int want, VkCommandBuffer cb)
{
    char d[200], what[160];
    memset(x, 0, sizeof(*x));
    x->fd = -1;
    x->w = w;
    x->h = h;
    uint64_t lin = 0;
    uint32_t n = kind == LINEAR_LIST ? 1 : kind == NO_LINEAR_LIST ? c->nnolin : c->nmods;
    VkImageDrmFormatModifierListCreateInfoEXT list = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, NULL, n,
                                                      kind == LINEAR_LIST ? &lin : kind == NO_LINEAR_LIST ? c->nolin : c->mods};
    VkExternalMemoryImageCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &list, DMABUF};
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext, 0, VK_IMAGE_TYPE_2D, FMT, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                             VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkResult r = D(vkCreateImage)(c->dev, &ici, NULL, &x->img);
    VkImageDrmFormatModifierPropertiesEXT mp = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
    if (r == VK_SUCCESS) r = D(vkGetImageDrmFormatModifierPropertiesEXT)(c->dev, x->img, &mp);
    x->mod = mp.drmFormatModifier;
    VkImageSubresource sub = {VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    if (r == VK_SUCCESS) D(vkGetImageSubresourceLayout)(c->dev, x->img, &sub, &x->plane);
    snprintf(d, sizeof(d), "%d, modifier 0x%llx of %u offered, plane 0 offset %llu row pitch %llu", r, (unsigned long long)x->mod, n,
             (unsigned long long)x->plane.offset, (unsigned long long)x->plane.rowPitch);
    snprintf(what, sizeof(what), "%ux%u exporter: made from %s, at %s", w, h,
             kind == LINEAR_LIST ? "a LINEAR list" : kind == NO_LINEAR_LIST ? "the list without LINEAR" : "Zink's list (LINEAR too)",
             want == 0 ? "LINEAR" : want == 1 ? "a modifier other than LINEAR" : "the modifier it got");
    check(r == VK_SUCCESS && (want < 0 || (want == 0) == (x->mod == 0)), what, d);
    if (r != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    D(vkGetImageMemoryRequirements)(c->dev, x->img, &req);
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, x->img, VK_NULL_HANDLE};
    VkExportMemoryAllocateInfo exp = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded, DMABUF};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exp, req.size, pick_type(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    r = D(vkAllocateMemory)(c->dev, &ai, NULL, &x->mem);
    if (r == VK_SUCCESS) r = D(vkBindImageMemory)(c->dev, x->img, x->mem, 0);
    snprintf(d, sizeof(d), "%d (%llu bytes)", r, (unsigned long long)req.size);
    snprintf(what, sizeof(what), "%ux%u exporter: dedicated exportable memory bound", w, h);
    check(r == VK_SUCCESS, what, d);
    if (r != VK_SUCCESS) return 0;
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    D(vkResetCommandBuffer)(cb, 0);
    D(vkBeginCommandBuffer)(cb, &cbi);
    barrier(c, cb, x->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue red = {.float32 = {1.0f, 0.0f, 0.0f, 1.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    D(vkCmdClearColorImage)(cb, x->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &range);
    barrier(c, cb, x->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    D(vkEndCommandBuffer)(cb);
    int ok = submit(c, cb);
    VkMemoryGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, NULL, x->mem, DMABUF};
    r = D(vkGetMemoryFdKHR)(c->dev, &gi, &x->fd);
    snprintf(d, sizeof(d), "%d (fd %d), cleared %s", r, x->fd, ok ? "ok" : "failed");
    snprintf(what, sizeof(what), "%ux%u exporter: red image exported as a dma-buf", w, h);
    check(r == VK_SUCCESS && x->fd >= 0 && ok, what, d);
    return r == VK_SUCCESS && x->fd >= 0 && ok;
}

static void release(ctx *c, xport *x)
{
    if (x->fd >= 0) close(x->fd);
    if (x->img) D(vkDestroyImage)(c->dev, x->img, NULL);
    if (x->mem) D(vkFreeMemory)(c->dev, x->mem, NULL);
    memset(x, 0, sizeof(*x));
    x->fd = -1;
}

/* The importer: DRM-modifier tiling with the explicit modifier mod (LINEAR: Zink's import of a buffer that came without one)
 * and the export's plane-0 layout, DMA_BUF, dedicated memory from the dma-buf; red read out of it. */
static void import_image(ctx *c, const xport *x, uint64_t mod, const char *label, int compositor, VkCommandBuffer cb)
{
    char d[200], what[160];
    uint32_t w = x->w, h = x->h;
    VkSubresourceLayout plane = x->plane;
    VkImageDrmFormatModifierExplicitCreateInfoEXT ex = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, NULL, mod, 1, &plane};
    VkExternalMemoryImageCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &ex, DMABUF};
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext, 0, VK_IMAGE_TYPE_2D, FMT, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                             VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img = VK_NULL_HANDLE;
    VkResult r = D(vkCreateImage)(c->dev, &ici, NULL, &img);
    snprintf(d, sizeof(d), "%d", r);
    snprintf(what, sizeof(what), "%ux%u %s: importer at modifier 0x%llx with the export's layout made", w, h, label, (unsigned long long)mod);
    check(r == VK_SUCCESS, what, d);
    if (r != VK_SUCCESS) return;
    VkMemoryRequirements req;
    D(vkGetImageMemoryRequirements)(c->dev, img, &req);
    off_t len = lseek(x->fd, 0, SEEK_END);
    lseek(x->fd, 0, SEEK_SET);
    snprintf(d, sizeof(d), "the image asks %llu bytes, the dma-buf has %lld", (unsigned long long)req.size, (long long)len);
    snprintf(what, sizeof(what), "%ux%u %s: the importer's memory requirement fits in the dma-buf", w, h, label);
    check(len > 0 && req.size <= (VkDeviceSize)len, what, d);
    if (compositor) {
        /* KWin, linuxdmabufv1clientbuffer.cpp: 'offset[i] + pitch[i] * height > size' -> error 6 'invalid buffer stride of height
         * for plane 0', for any modifier; the description is the one the importer was given (Xwayland forwards it as is) */
        unsigned long long need = (unsigned long long)x->plane.offset + (unsigned long long)x->plane.rowPitch * h;
        snprintf(d, sizeof(d), "offset %llu + row pitch %llu x %u rows = %llu, the dma-buf has %lld", (unsigned long long)x->plane.offset,
                 (unsigned long long)x->plane.rowPitch, h, need, (long long)len);
        snprintf(what, sizeof(what), "%ux%u %s: the importer's description passes the compositor's linux-dmabuf check", w, h, label);
        check(len > 0 && need <= (unsigned long long)len, what, d);
    }
    if (len <= 0 || req.size > (VkDeviceSize)len) {
        /* Mali refuses such an import (VK_ERROR_INVALID_EXTERNAL_HANDLE); a desktop driver may take it and then read past the
         * dma-buf's end: on RADV that hung the GPU ring (amdgpu ring reset, 2026-11-18). Never imported here. */
        snprintf(what, sizeof(what), "%ux%u %s: dedicated dma-buf import bound", w, h, label);
        check(0, what, "not imported: the dma-buf is smaller than the image (Mali answers VK_ERROR_INVALID_EXTERNAL_HANDLE)");
        D(vkDestroyImage)(c->dev, img, NULL);
        return;
    }
    VkMemoryFdPropertiesKHR fp = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    D(vkGetMemoryFdPropertiesKHR)(c->dev, DMABUF, x->fd, &fp);
    int ifd = dup(x->fd);
    VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, NULL, DMABUF, ifd};
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &imp, img, VK_NULL_HANDLE};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded, req.size,
                               pick_type(c, req.memoryTypeBits & (fp.memoryTypeBits ? fp.memoryTypeBits : ~0u), 0)};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = D(vkAllocateMemory)(c->dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) close(ifd); /* a failed import leaves the fd with the app */
    if (r == VK_SUCCESS) r = D(vkBindImageMemory)(c->dev, img, mem, 0);
    snprintf(d, sizeof(d), "%d (%llu bytes, type %u)", r, (unsigned long long)req.size, ai.memoryTypeIndex);
    snprintf(what, sizeof(what), "%ux%u %s: dedicated dma-buf import bound", w, h, label);
    check(r == VK_SUCCESS, what, d);
    if (r == VK_SUCCESS) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer hb;
        D(vkCreateBuffer)(c->dev, &bci, NULL, &hb);
        VkMemoryRequirements hreq;
        D(vkGetBufferMemoryRequirements)(c->dev, hb, &hreq);
        VkMemoryAllocateInfo hai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, hreq.size,
                                    pick_type(c, hreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        VkDeviceMemory hmem;
        D(vkAllocateMemory)(c->dev, &hai, NULL, &hmem);
        D(vkBindBufferMemory)(c->dev, hb, hmem, 0);
        VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
        D(vkResetCommandBuffer)(cb, 0);
        D(vkBeginCommandBuffer)(cb, &cbi);
        /* the exporter's texels are already there: not from UNDEFINED */
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                  {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        D(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
        D(vkCmdCopyImageToBuffer)(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hb, 1, &bic);
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        D(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        D(vkEndCommandBuffer)(cb);
        int ok = submit(c, cb);
        const uint32_t *p;
        D(vkMapMemory)(c->dev, hmem, 0, VK_WHOLE_SIZE, 0, (void **)&p);
        uint32_t bad = 0, first = 0;
        for (uint32_t i = 0; ok && i < w * h; i++)
            if (p[i] != 0xffff0000u) {
                if (!bad) first = p[i];
                bad++;
            }
        snprintf(d, sizeof(d), "submit %s, %u of %u texels not red", ok ? "ok" : "failed", bad, w * h);
        if (bad) snprintf(d + strlen(d), sizeof(d) - strlen(d), ", first 0x%08x", first);
        snprintf(what, sizeof(what), "%ux%u %s: red read out of the imported image", w, h, label);
        check(ok && !bad, what, d);
        D(vkUnmapMemory)(c->dev, hmem);
        D(vkDestroyBuffer)(c->dev, hb, NULL);
        D(vkFreeMemory)(c->dev, hmem, NULL);
    }
    D(vkDestroyImage)(c->dev, img, NULL);
    if (mem) D(vkFreeMemory)(c->dev, mem, NULL);
}

int main(void)
{
    ctx cc, *c = &cc;
    if (!setup(c)) {
        check(0, "Vulkan setup (VK_EXT_image_drm_format_modifier, VK_EXT_external_memory_dma_buf)", NULL);
        return 1;
    }
    char d[64];
    snprintf(d, sizeof(d), "%u", c->nmods);
    check(c->nmods > 1, "the driver lists one-plane modifiers besides LINEAR for B8G8R8A8", d);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, c->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    D(vkAllocateCommandBuffers)(c->dev, &cai, &cb);
    xport x;
    /* A: Xwayland's 88x88 pixmaps and Steam's browser window of the player log, imported at the LINEAR modifier */
    if (export_image(c, &x, 88, 88, ZINK_LIST, -1, cb)) import_image(c, &x, 0, "LINEAR import of a Zink-list export", 1, cb);
    release(c, &x);
    if (export_image(c, &x, 1575, 990, ZINK_LIST, -1, cb)) import_image(c, &x, 0, "LINEAR import of a Zink-list export", 1, cb);
    release(c, &x);
    /* B: a list without LINEAR is left as it is; an importer that names the exporter's modifier works */
    if (export_image(c, &x, 88, 88, NO_LINEAR_LIST, 1, cb)) import_image(c, &x, x.mod, "import at the export's own modifier", 0, cb);
    release(c, &x);
    /* C: a LINEAR export imported LINEAR: works as it is */
    if (export_image(c, &x, 88, 88, LINEAR_LIST, 0, cb)) import_image(c, &x, 0, "LINEAR import of a LINEAR export", 1, cb);
    release(c, &x);
    D(vkDestroyCommandPool)(c->dev, c->pool, NULL);
    D(vkDestroyDevice)(c->dev, NULL);
    I(vkDestroyInstance)(c->inst, NULL);
    printf("%s %d/%d checks\n", failures ? "FAILED:" : "OK:", checks - failures, checks);
    return failures ? 1 : 0;
}
