/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * gsexport_check: gamescope's export images, asked and made as its nested (Wayland) backend does
 * (rendervulkan.cpp, CVulkanTexture::BInit and getModifierProps). For each flippable image it asks
 * vkGetPhysicalDeviceImageFormatProperties2 at DRM-modifier tiling, the LINEAR modifier (the only one
 * DroidDeck's compositor advertises), DMA_BUF external memory, the image's usage and MUTABLE_FORMAT
 * with its UNORM / SRGB view list, and keeps the modifier only when the answer is VK_SUCCESS with
 * EXPORTABLE; with none kept it aborts on "modifiers.size() > 0" (MaliBridge#10, Mali-G77 r32p1,
 * where the export emulation was on). Then it creates the image with that modifier list, gives it
 * dedicated memory that exports a dma-buf, reads the modifier and plane 0's layout, and exports.
 *
 * Here: the two image shapes' queries (the output image: BGRA8, SAMPLED | STORAGE | TRANSFER_SRC;
 * the flat texture: BGRA8, SAMPLED | TRANSFER_DST), then one image made as gamescope makes it,
 * cleared to red, exported, and the dma-buf imported into a buffer and read at the layout it
 * reported (what the compositor would see), and the dma-buf imported as gamescope imports a client's
 * (an image at the explicit LINEAR modifier, its memory requirement within the dma-buf, red read
 * out of it). Host imitation of r32p1: VKBRIDGE_FAKE_MISSING=dmabufmod
 * with the export emulation on (dmabufexport, VKBRIDGE_TEST_EXPORT_PAGES=driver). Also the format's
 * modifier list, as Zink and gamescope read it (LINEAR listed). host/drmmod_test.sh runs it where the
 * driver has no VK_EXT_image_drm_format_modifier at all (Mali-G720 r49p1; lavapipe). Exit status 0
 * only if all pass.
 *
 * "gsexport_check composite": also gamescope's first composite into each made image (its compute
 * composite writes the output image as a storage image): a storage view of the image (B8G8R8A8_UNORM,
 * in the view list), one compute dispatch writing green over it after the red clear, submitted on the
 * queue, then everything read back expects green (through the dma-buf at the reported layout, and
 * through the explicit LINEAR import). Row 227 (Mali-G76 r18p0, two players' logs): gamescope's first
 * submit after its compute pipelines were built came back VK_ERROR_DEVICE_LOST, after the bridge made
 * its LINEAR BGRA8 images without the storage usage it asked for (usage 0xd -> 0x5). host/capcheck_test.sh
 * runs it with that refusal imitated (VKBRIDGE_FAKE_MISSING=linearstorage) on the r18-r19 profile.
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
#define MOD_LINEAR 0ull

static int failures, checks;
static int composite_mode;           /* argv[1] == "composite" */
static int composite_blue;           /* argv[2] == "blue" */
static uint32_t want = 0xffff0000u;  /* the texel every read back expects: red, green after the composite */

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
    /* the composite (composite_mode) */
    int wwf; /* shaderStorageImageWriteWithoutFormat */
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkDescriptorPool dpool;
} ctx;

#define I(name) ((PFN_##name)c->gipa(c->inst, #name))
#define D(name) ((PFN_##name)c->gdpa(c->dev, #name))

static int setup(ctx *c)
{
    memset(c, 0, sizeof(*c));
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return 0;
    c->gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "gsexport_check", 1, NULL, 0, VK_API_VERSION_1_2};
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
    float prio = 1.0f;
    const char *exts[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier"};
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, c->qf, 1, &prio};
    VkPhysicalDeviceFeatures have = {0}, en = {0};
    I(vkGetPhysicalDeviceFeatures)(c->pd, &have);
    c->wwf = en.shaderStorageImageWriteWithoutFormat = composite_mode && have.shaderStorageImageWriteWithoutFormat;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 3, exts, &en};
    if (I(vkCreateDevice)(c->pd, &dci, NULL, &c->dev) != VK_SUCCESS) return 0;
    c->gdpa = (PFN_vkGetDeviceProcAddr)c->gipa(c->inst, "vkGetDeviceProcAddr");
    D(vkGetDeviceQueue)(c->dev, c->qf, 0, &c->queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, c->qf};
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

static const VkFormat views[2] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};

/* getModifierProps, as gamescope asks it. */
static VkResult modifier_props(ctx *c, VkImageUsageFlags usage, VkExternalImageFormatProperties *xp)
{
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT mi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, NULL, MOD_LINEAR,
                                                        VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkPhysicalDeviceExternalImageFormatInfo ei = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, &mi, DMABUF};
    VkImageFormatListCreateInfo fl = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, &ei, 2, views};
    VkPhysicalDeviceImageFormatInfo2 ii = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &fl, VK_FORMAT_B8G8R8A8_UNORM,
                                           VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage,
                                           VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT};
    memset(xp, 0, sizeof(*xp));
    xp->sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    VkImageFormatProperties2 ip = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, xp};
    return I(vkGetPhysicalDeviceImageFormatProperties2)(c->pd, &ii, &ip);
}

static int query(ctx *c, const char *name, VkImageUsageFlags usage)
{
    VkExternalImageFormatProperties xp;
    VkResult r = modifier_props(c, usage, &xp);
    char d[160], what[160];
    snprintf(d, sizeof(d), "result %d, external features 0x%x, compatible 0x%x", r, xp.externalMemoryProperties.externalMemoryFeatures,
             xp.externalMemoryProperties.compatibleHandleTypes);
    snprintf(what, sizeof(what), "%s (usage 0x%x, MUTABLE_FORMAT): LINEAR modifier exportable as a dma-buf", name, usage);
    int ok = r == VK_SUCCESS && (xp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT);
    check(ok, what, d);
    return ok;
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

/* gamescope's import of a client's LINEAR dma-buf (BInit with a wlr_dmabuf_attributes): its query
 * at the LINEAR modifier (sampled, MUTABLE_FORMAT with the view list) must be IMPORTABLE, or it makes
 * an OPTIMAL image with an implicit layout (MaliBridge#10 on the S10+ under dmabufmod: 3993600 bytes
 * asked of a 3719168-byte dma-buf, VK_ERROR_INVALID_EXTERNAL_HANDLE). Then the image at the explicit
 * LINEAR modifier with the exporter's plane layout: its memory requirement must fit in the dma-buf,
 * the import must bind, and a copy out of it must read red at the exporter's layout. */
static void imported(ctx *c, uint32_t w, uint32_t h, int fd, const VkSubresourceLayout *lay, VkCommandBuffer cb)
{
    char d[200], what[160];
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkExternalImageFormatProperties xp;
    VkResult r = modifier_props(c, usage, &xp);
    snprintf(d, sizeof(d), "result %d, external features 0x%x", r, xp.externalMemoryProperties.externalMemoryFeatures);
    snprintf(what, sizeof(what), "%ux%u import: LINEAR modifier importable as a dma-buf (usage 0x%x, MUTABLE_FORMAT)", w, h, usage);
    check(r == VK_SUCCESS && (xp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT), what, d);
    if (r != VK_SUCCESS) return;
    VkSubresourceLayout plane = *lay;
    VkImageDrmFormatModifierExplicitCreateInfoEXT xi = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, NULL, MOD_LINEAR,
                                                        1, &plane};
    plane.size = 0; /* as gamescope passes it */
    VkImageFormatListCreateInfo fl = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, &xi, 2, views};
    VkExternalMemoryImageCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &fl, DMABUF};
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, VK_IMAGE_TYPE_2D,
                             VK_FORMAT_B8G8R8A8_UNORM, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage,
                             VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img = VK_NULL_HANDLE;
    r = D(vkCreateImage)(c->dev, &ici, NULL, &img);
    snprintf(d, sizeof(d), "%d (row pitch %llu)", r, (unsigned long long)plane.rowPitch);
    snprintf(what, sizeof(what), "%ux%u import: create at the explicit LINEAR modifier with the exporter's layout", w, h);
    check(r == VK_SUCCESS, what, d);
    if (r != VK_SUCCESS) return;
    VkMemoryRequirements req;
    D(vkGetImageMemoryRequirements)(c->dev, img, &req);
    off_t len = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    snprintf(d, sizeof(d), "the image asks %llu bytes, the dma-buf has %lld", (unsigned long long)req.size, (long long)len);
    snprintf(what, sizeof(what), "%ux%u import: the image's memory requirement fits in the dma-buf", w, h);
    check(len > 0 && req.size <= (VkDeviceSize)len, what, d);
    VkMemoryFdPropertiesKHR fp = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    D(vkGetMemoryFdPropertiesKHR)(c->dev, DMABUF, fd, &fp);
    int ifd = dup(fd);
    VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, NULL, DMABUF, ifd};
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &imp, img, VK_NULL_HANDLE};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded, req.size,
                               pick_type(c, req.memoryTypeBits & (fp.memoryTypeBits ? fp.memoryTypeBits : ~0u), 0)};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = D(vkAllocateMemory)(c->dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) close(ifd);
    if (r == VK_SUCCESS) r = D(vkBindImageMemory)(c->dev, img, mem, 0);
    snprintf(d, sizeof(d), "%d (%llu bytes, type %u)", r, (unsigned long long)req.size, ai.memoryTypeIndex);
    snprintf(what, sizeof(what), "%ux%u import: dedicated dma-buf import bound", w, h);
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
        /* The exporter's texels are already there: a foreign-queue acquire, not UNDEFINED. */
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
            if (p[i] != want) {
                if (!bad) first = p[i];
                bad++;
            }
        snprintf(d, sizeof(d), "submit %s, %u of %u texels not %s", ok ? "ok" : "failed", bad, w * h, composite_mode ? (composite_blue ? "blue" : "green") : "red");
        if (bad) snprintf(d + strlen(d), sizeof(d) - strlen(d), ", first 0x%08x", first);
        snprintf(what, sizeof(what), "%ux%u import: %s read out of the imported image", w, h, composite_mode ? (composite_blue ? "the composite's blue" : "the composite's green") : "red");
        check(ok && !bad, what, d);
        D(vkUnmapMemory)(c->dev, hmem);
        D(vkDestroyBuffer)(c->dev, hb, NULL);
        D(vkFreeMemory)(c->dev, hmem, NULL);
    }
    D(vkDestroyImage)(c->dev, img, NULL);
    if (mem) D(vkFreeMemory)(c->dev, mem, NULL);
}

/* Written by hand (SPIR-V 1.0), the same as:
 *   layout(local_size_x = 1) in;
 *   layout(set = 0, binding = 0) writeonly uniform image2D dst;   (no format: StorageImageWriteWithoutFormat)
 *   void main() { imageStore(dst, ivec2(gl_GlobalInvocationID.xy), vec4(0, 1, 0, 1)); }
 * gamescope's composite writes its output image the same way (a storage image, one texel per invocation). */
static uint32_t spv_green[] = { /* not const: "composite blue" changes the colour (main) */
    0x07230203, 0x00010000, 0x00000000, 24, 0,
    0x00020011, 1,                                   /* OpCapability Shader */
    0x00020011, 56,                                  /* OpCapability StorageImageWriteWithoutFormat */
    0x0003000e, 0, 1,                                /* OpMemoryModel Logical GLSL450 */
    0x0006000f, 5, 1, 0x6e69616d, 0x00000000, 20,    /* OpEntryPoint GLCompute %1 "main" %20 */
    0x00060010, 1, 17, 1, 1, 1,                      /* OpExecutionMode %1 LocalSize 1 1 1 */
    0x00040047, 2, 34, 0,                            /* OpDecorate %2 DescriptorSet 0 */
    0x00040047, 2, 33, 0,                            /* OpDecorate %2 Binding 0 */
    0x00030047, 2, 25,                               /* OpDecorate %2 NonReadable */
    0x00040047, 20, 11, 28,                          /* OpDecorate %20 BuiltIn GlobalInvocationId */
    0x00020013, 3,                                   /* %3 = OpTypeVoid */
    0x00030021, 4, 3,                                /* %4 = OpTypeFunction %3 */
    0x00040015, 5, 32, 0,                            /* %5 = OpTypeInt 32 0 */
    0x00040015, 6, 32, 1,                            /* %6 = OpTypeInt 32 1 */
    0x00040017, 7, 6, 2,                             /* %7 = OpTypeVector %6 2 */
    0x00030016, 8, 32,                               /* %8 = OpTypeFloat 32 */
    0x00040017, 9, 8, 4,                             /* %9 = OpTypeVector %8 4 */
    0x00090019, 10, 8, 1, 0, 0, 0, 2, 0,             /* %10 = OpTypeImage %8 2D 0 0 0 2 Unknown */
    0x00040020, 11, 0, 10,                           /* %11 = OpTypePointer UniformConstant %10 */
    0x0004003b, 11, 2, 0,                            /* %2 = OpVariable %11 UniformConstant */
    0x00040017, 12, 5, 3,                            /* %12 = OpTypeVector %5 3 */
    0x00040020, 13, 1, 12,                           /* %13 = OpTypePointer Input %12 */
    0x0004003b, 13, 20, 1,                           /* %20 = OpVariable %13 Input */
    0x00040017, 14, 5, 2,                            /* %14 = OpTypeVector %5 2 */
    0x0004002b, 8, 15, 0,                            /* %15 = OpConstant %8 0.0 */
    0x0004002b, 8, 16, 0x3f800000,                   /* %16 = OpConstant %8 1.0 */
    0x0007002c, 9, 17, 15, 16, 15, 16,               /* %17 = OpConstantComposite %9 0 1 0 1 (blue: 0 0 1 1) */
    0x00050036, 3, 1, 0, 4,                          /* %1 = OpFunction %3 None %4 */
    0x000200f8, 18,                                  /* %18 = OpLabel */
    0x0004003d, 12, 19, 20,                          /* %19 = OpLoad %12 %20 */
    0x0007004f, 14, 21, 19, 19, 0, 1,                /* %21 = OpVectorShuffle %14 %19 %19 0 1 */
    0x0004007c, 7, 22, 21,                           /* %22 = OpBitcast %7 %21 */
    0x0004003d, 10, 23, 2,                           /* %23 = OpLoad %10 %2 */
    0x00040063, 23, 22, 17,                          /* OpImageWrite %23 %22 %17 */
    0x000100fd,                                      /* OpReturn */
    0x00010038,                                      /* OpFunctionEnd */
};

/* The composite's pipeline, made once. */
static int composite_pipeline(ctx *c)
{
    if (c->pipe) return 1;
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b};
    if (D(vkCreateDescriptorSetLayout)(c->dev, &dli, NULL, &c->dsl) != VK_SUCCESS) return 0;
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &c->dsl, 0, NULL};
    if (D(vkCreatePipelineLayout)(c->dev, &pli, NULL, &c->pl) != VK_SUCCESS) return 0;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_green), spv_green};
    VkShaderModule sm;
    if (D(vkCreateShaderModule)(c->dev, &smi, NULL, &sm) != VK_SUCCESS) return 0;
    VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                       {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL},
                                       c->pl, VK_NULL_HANDLE, 0};
    VkResult r = D(vkCreateComputePipelines)(c->dev, VK_NULL_HANDLE, 1, &cpi, NULL, &c->pipe);
    D(vkDestroyShaderModule)(c->dev, sm, NULL);
    if (r != VK_SUCCESS) return 0;
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 8, 1, &ps};
    return D(vkCreateDescriptorPool)(c->dev, &dpi, NULL, &c->dpool) == VK_SUCCESS;
}

/* gamescope's composite into img (in GENERAL after the clear): a storage view, the set, one dispatch over
 * w x h, recorded into cb. *view and *set are the caller's to free. Returns 1 when recorded. */
static int composite(ctx *c, VkCommandBuffer cb, VkImage img, uint32_t w, uint32_t h, VkImageView *view, VkDescriptorSet *set)
{
    char d[160], what[160];
    snprintf(what, sizeof(what), "%ux%u composite: the storage pipeline, a storage view of the image and its descriptor", w, h);
    if (!c->wwf) {
        check(0, what, "the device has no shaderStorageImageWriteWithoutFormat");
        return 0;
    }
    if (!composite_pipeline(c)) {
        check(0, what, "the compute pipeline was not made");
        return 0;
    }
    /* gamescope's linear view: the image's own format, the image's usage (no VkImageViewUsageCreateInfo) */
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM,
                                {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkResult r = D(vkCreateImageView)(c->dev, &vi, NULL, view);
    VkDescriptorSetAllocateInfo sai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, c->dpool, 1, &c->dsl};
    VkResult r2 = r == VK_SUCCESS ? D(vkAllocateDescriptorSets)(c->dev, &sai, set) : r;
    snprintf(d, sizeof(d), "view %d, set %d", r, r2);
    check(r == VK_SUCCESS && r2 == VK_SUCCESS, what, d);
    if (r != VK_SUCCESS || r2 != VK_SUCCESS) return 0;
    VkDescriptorImageInfo dii = {VK_NULL_HANDLE, *view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, *set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii, NULL, NULL};
    D(vkUpdateDescriptorSets)(c->dev, 1, &wr, 0, NULL);
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                              VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
                              VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    D(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    D(vkCmdBindPipeline)(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pipe);
    D(vkCmdBindDescriptorSets)(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, 1, set, 0, NULL);
    D(vkCmdDispatch)(cb, w, h, 1);
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    D(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    return 1;
}

/* An image as BInit makes a flippable one, cleared to red, exported and read through the dma-buf. */
static void made(ctx *c, uint32_t w, uint32_t h)
{
    char d[200], what[160];
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!query(c, "the image made below", usage)) return;
    uint64_t mods[1] = {MOD_LINEAR};
    VkImageFormatListCreateInfo fl = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, 2, views};
    VkImageDrmFormatModifierListCreateInfoEXT ml = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, &fl, 1, mods};
    VkExternalMemoryImageCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &ml, DMABUF};
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, VK_IMAGE_TYPE_2D,
                             VK_FORMAT_B8G8R8A8_UNORM, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, usage,
                             VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img = VK_NULL_HANDLE;
    VkResult r = D(vkCreateImage)(c->dev, &ici, NULL, &img);
    snprintf(d, sizeof(d), "%d", r);
    snprintf(what, sizeof(what), "%ux%u: create with the modifier list {LINEAR} and DMA_BUF", w, h);
    check(r == VK_SUCCESS, what, d);
    if (r != VK_SUCCESS) return;

    VkImageDrmFormatModifierPropertiesEXT mp = {VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
    r = D(vkGetImageDrmFormatModifierPropertiesEXT)(c->dev, img, &mp);
    snprintf(d, sizeof(d), "%d, modifier 0x%llx", r, (unsigned long long)mp.drmFormatModifier);
    snprintf(what, sizeof(what), "%ux%u: the image's modifier is LINEAR", w, h);
    check(r == VK_SUCCESS && mp.drmFormatModifier == MOD_LINEAR, what, d);

    VkMemoryRequirements req;
    D(vkGetImageMemoryRequirements)(c->dev, img, &req);
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, img, VK_NULL_HANDLE};
    VkExportMemoryAllocateInfo exp = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded, DMABUF};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exp, req.size,
                               pick_type(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = D(vkAllocateMemory)(c->dev, &ai, NULL, &mem);
    if (r == VK_SUCCESS) r = D(vkBindImageMemory)(c->dev, img, mem, 0);
    snprintf(d, sizeof(d), "%d (%llu bytes, type %u)", r, (unsigned long long)req.size, ai.memoryTypeIndex);
    snprintf(what, sizeof(what), "%ux%u: dedicated exportable memory bound", w, h);
    check(r == VK_SUCCESS, what, d);
    if (r != VK_SUCCESS) {
        D(vkDestroyImage)(c->dev, img, NULL);
        return;
    }

    VkImageSubresource sub = {VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    VkSubresourceLayout lay = {0};
    D(vkGetImageSubresourceLayout)(c->dev, img, &sub, &lay);
    snprintf(d, sizeof(d), "offset %llu size %llu rowPitch %llu", (unsigned long long)lay.offset, (unsigned long long)lay.size,
             (unsigned long long)lay.rowPitch);
    snprintf(what, sizeof(what), "%ux%u: memory plane 0's layout", w, h);
    int lay_ok = lay.rowPitch >= (VkDeviceSize)w * 4 && lay.offset + lay.rowPitch * (h - 1) + (VkDeviceSize)w * 4 <= req.size;
    check(lay_ok, what, d);

    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, c->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    D(vkAllocateCommandBuffers)(c->dev, &cai, &cb);
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    D(vkBeginCommandBuffer)(cb, &cbi);
    barrier(c, cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue red = {.float32 = {1.0f, 0.0f, 0.0f, 1.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    D(vkCmdClearColorImage)(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &range);
    barrier(c, cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    VkImageView cview = VK_NULL_HANDLE;
    VkDescriptorSet cset = VK_NULL_HANDLE;
    int comp = composite_mode && composite(c, cb, img, w, h, &cview, &cset);
    D(vkEndCommandBuffer)(cb);
    VkSubmitInfo csi = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    VkResult sr = D(vkQueueSubmit)(c->queue, 1, &csi, VK_NULL_HANDLE);
    VkResult wr = sr == VK_SUCCESS ? D(vkQueueWaitIdle)(c->queue) : sr;
    int ok = sr == VK_SUCCESS && wr == VK_SUCCESS;
    if (composite_mode) {
        /* row 227's failing call: gamescope's first submit after its compute pipelines (VK_ERROR_DEVICE_LOST on r18p0) */
        snprintf(d, sizeof(d), "vkQueueSubmit %d, vkQueueWaitIdle %d%s", sr, wr, comp ? "" : " (the composite was not recorded)");
        snprintf(what, sizeof(what), "%ux%u composite: the clear + storage write submitted and finished", w, h);
        check(comp && ok, what, d);
        ok = ok && comp;
    }

    VkMemoryGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, NULL, mem, DMABUF};
    int fd = -1;
    r = D(vkGetMemoryFdKHR)(c->dev, &gi, &fd);
    snprintf(d, sizeof(d), "%d (fd %d)", r, fd);
    snprintf(what, sizeof(what), "%ux%u: vkGetMemoryFdKHR(DMA_BUF)", w, h);
    check(r == VK_SUCCESS && fd >= 0, what, d);

    /* The compositor's side, as gamescope imports it: an image at the explicit LINEAR modifier. */
    if (fd >= 0 && lay_ok && ok) imported(c, w, h, fd, &lay, cb);
    /* The dma-buf imported into a buffer and read at the layout. */
    if (fd >= 0 && lay_ok) {
        VkExternalMemoryBufferCreateInfo xb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, DMABUF};
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &xb, 0, req.size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                  VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer ib, hb;
        D(vkCreateBuffer)(c->dev, &bci, NULL, &ib);
        VkMemoryRequirements ireq;
        D(vkGetBufferMemoryRequirements)(c->dev, ib, &ireq);
        VkMemoryFdPropertiesKHR fp = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        D(vkGetMemoryFdPropertiesKHR)(c->dev, DMABUF, fd, &fp);
        VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, NULL, DMABUF, fd};
        VkMemoryAllocateInfo iai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, ireq.size,
                                    pick_type(c, ireq.memoryTypeBits & (fp.memoryTypeBits ? fp.memoryTypeBits : ~0u), 0)};
        VkDeviceMemory imem = VK_NULL_HANDLE;
        r = D(vkAllocateMemory)(c->dev, &iai, NULL, &imem);
        if (r == VK_SUCCESS) {
            fd = -1; /* the import owns it */
            r = D(vkBindBufferMemory)(c->dev, ib, imem, 0);
        }
        snprintf(d, sizeof(d), "%d (type %u, the fd's types 0x%x)", r, iai.memoryTypeIndex, fp.memoryTypeBits);
        snprintf(what, sizeof(what), "%ux%u: the exported dma-buf imported", w, h);
        check(r == VK_SUCCESS, what, d);
        if (r == VK_SUCCESS) {
            bci.pNext = NULL;
            bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            D(vkCreateBuffer)(c->dev, &bci, NULL, &hb);
            VkMemoryRequirements hreq;
            D(vkGetBufferMemoryRequirements)(c->dev, hb, &hreq);
            VkMemoryAllocateInfo hai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, hreq.size,
                                        pick_type(c, hreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
            VkDeviceMemory hmem;
            D(vkAllocateMemory)(c->dev, &hai, NULL, &hmem);
            D(vkBindBufferMemory)(c->dev, hb, hmem, 0);
            D(vkResetCommandBuffer)(cb, 0);
            D(vkBeginCommandBuffer)(cb, &cbi);
            VkBufferCopy bc = {0, 0, req.size};
            D(vkCmdCopyBuffer)(cb, ib, hb, 1, &bc);
            VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
            D(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            D(vkEndCommandBuffer)(cb);
            ok = ok && submit(c, cb);
            const unsigned char *p;
            D(vkMapMemory)(c->dev, hmem, 0, VK_WHOLE_SIZE, 0, (void **)&p);
            uint32_t bad = 0, first = UINT32_MAX;
            for (uint32_t y = 0; ok && y < h; y++)
                for (uint32_t x = 0; x < w; x++) {
                    const unsigned char *t = p + lay.offset + y * lay.rowPitch + x * 4;
                    uint32_t v = (uint32_t)t[0] | (uint32_t)t[1] << 8 | (uint32_t)t[2] << 16 | (uint32_t)t[3] << 24;
                    if (v != want) {
                        if (!bad) first = v;
                        bad++;
                    }
                }
            snprintf(d, sizeof(d), "submits %s, %u of %u texels not %s", ok ? "ok" : "failed", bad, w * h,
                     composite_mode ? (composite_blue ? "blue (BGRA ff 00 00 ff)" : "green (BGRA 00 ff 00 ff)") : "red (BGRA 00 00 ff ff)");
            if (bad) snprintf(d + strlen(d), sizeof(d) - strlen(d), ", first 0x%08x", first);
            snprintf(what, sizeof(what), "%ux%u: %s through the dma-buf at the reported layout", w, h, composite_mode ? (composite_blue ? "the composite's blue" : "the composite's green") : "red");
            check(ok && !bad, what, d);
            D(vkUnmapMemory)(c->dev, hmem);
            D(vkDestroyBuffer)(c->dev, hb, NULL);
            D(vkFreeMemory)(c->dev, hmem, NULL);
        }
        D(vkDestroyBuffer)(c->dev, ib, NULL);
        if (imem) D(vkFreeMemory)(c->dev, imem, NULL);
    }
    if (fd >= 0) close(fd);
    D(vkFreeCommandBuffers)(c->dev, c->pool, 1, &cb);
    if (cset) D(vkFreeDescriptorSets)(c->dev, c->dpool, 1, &cset);
    if (cview) D(vkDestroyImageView)(c->dev, cview, NULL);
    D(vkDestroyImage)(c->dev, img, NULL);
    D(vkFreeMemory)(c->dev, mem, NULL);
}

int main(int argc, char **argv)
{
    ctx cc, *c = &cc;
    composite_mode = argc > 1 && !strcmp(argv[1], "composite");
    if (composite_mode) want = 0xff00ff00u; /* BGRA 00 ff 00 ff */
    /* "composite blue": the composite writes (0, 0, 1, 1), BGRA bytes ff 00 00 ff. Green reads the same in either byte
     * order; blue read back as red is an image that holds R8G8B8A8 where the client made B8G8R8A8 (GitHub #95: the
     * Maleoon 910's output image made over a storage-capable R8G8B8A8 twin must reach the dma-buf in B8G8R8A8 order). */
    if (composite_mode && argc > 2 && !strcmp(argv[2], "blue")) {
        for (size_t i = 0; i + 6 < sizeof(spv_green) / sizeof(spv_green[0]); i++)
            if (spv_green[i] == 0x0007002cu && spv_green[i + 2] == 17) {
                spv_green[i + 4] = 15; /* g 0 */
                spv_green[i + 5] = 16; /* b 1 */
                break;
            }
        want = 0xff0000ffu;
        composite_blue = 1;
    }
    if (!setup(c)) {
        check(0, "Vulkan setup (VK_EXT_external_memory_dma_buf, VK_EXT_image_drm_format_modifier)", NULL);
        return 1;
    }
    /* the format's modifiers, as Zink (zink_get_modifier_props) and gamescope ask them: LINEAR among them,
     * one plane, sampled */
    {
        VkDrmFormatModifierPropertiesListEXT ml = {VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 fp = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &ml};
        I(vkGetPhysicalDeviceFormatProperties2)(c->pd, VK_FORMAT_B8G8R8A8_UNORM, &fp);
        VkDrmFormatModifierPropertiesEXT mp[16];
        ml.drmFormatModifierCount = ml.drmFormatModifierCount > 16 ? 16 : ml.drmFormatModifierCount;
        ml.pDrmFormatModifierProperties = mp;
        if (ml.drmFormatModifierCount) I(vkGetPhysicalDeviceFormatProperties2)(c->pd, VK_FORMAT_B8G8R8A8_UNORM, &fp);
        int lin = 0;
        for (uint32_t i = 0; i < ml.drmFormatModifierCount; i++)
            lin |= mp[i].drmFormatModifier == MOD_LINEAR && mp[i].drmFormatModifierPlaneCount == 1 &&
                   (mp[i].drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
        char d[80];
        snprintf(d, sizeof(d), "%u modifier(s)", ml.drmFormatModifierCount);
        check(lin, "B8G8R8A8: the LINEAR modifier listed (one plane, sampled)", d);
    }
    /* gamescope's two kinds of flippable image (XR24 / AR24 -> B8G8R8A8) */
    query(c, "output image", VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    query(c, "flat texture", VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    made(c, 64, 48);
    made(c, 333, 1); /* one row: the driver's single-row pitch (Mali answers 0) */
    made(c, 1280, 720); /* Steam's windows on the S10+ (MaliBridge#10 under dmabufmod) */
    made(c, 1279, 721); /* odd sizes: the row pitch and size alignment */
    if (c->dpool) D(vkDestroyDescriptorPool)(c->dev, c->dpool, NULL);
    if (c->pipe) D(vkDestroyPipeline)(c->dev, c->pipe, NULL);
    if (c->pl) D(vkDestroyPipelineLayout)(c->dev, c->pl, NULL);
    if (c->dsl) D(vkDestroyDescriptorSetLayout)(c->dev, c->dsl, NULL);
    D(vkDestroyCommandPool)(c->dev, c->pool, NULL);
    D(vkDestroyDevice)(c->dev, NULL);
    I(vkDestroyInstance)(c->inst, NULL);
    printf("%s %d/%d checks\n", failures ? "FAILED:" : "OK:", checks - failures, checks);
    return failures ? 1 : 0;
}
