/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * fmt4444_check: A4R4G4B4 textures as DXVK's D3D9 makes them (D3DFMT_A4R4G4B4 / X4R4G4B4 -> VK_FORMAT_A4R4G4B4_UNORM_PACK16,
 * core in Vulkan 1.3, a device of apiVersion 1.3 without VK_EXT_4444_formats; optimal tiling, usage SAMPLED | TRANSFER_SRC |
 * TRANSFER_DST, uploaded with vkCmdCopyBufferToImage). A 2x2 texture, texel (1,1) the word 0x7842 (A 7, R 8, G 4, B 2: every
 * channel its own value), the other texels other words. Read every way a game reads it:
 *   sampled  texel (1,1) through a plain view (pvbgra_sample.comp, texelFetch): want 136,68,34,119
 *   x4       through the view DXVK gives X4R4G4B4 (alpha swizzled ONE): want 136,68,34,255
 *   swz      through the swizzle {B, ONE, R, G} (an app's own swizzle on top): want 34,255,136,68
 *   raw      vkCmdCopyImageToBuffer of the texture: the four words as uploaded
 *   clear    vkCmdClearColorImage of a second such texture with (8,4,2,7)/15, copied back: 7842, and sampled 136,68,34,119
 *   blit     vkCmdBlitImage of the first texture into a third (same format, NEAREST, 1:1), copied back: the four words
 * Prints "RESULT sampled=R,G,B,A x4=... swz=... raw=w0.w1.w2.w3 clear=W/R,G,B,A blit=w0.w1.w2.w3" and then OK when every reading
 * is what A4R4G4B4 means, FAILED otherwise (rc 2: readings wrong; rc 1: could not run). SKIP (rc 0) without a sampled A4R4G4B4.
 * host/fmt4444_test.sh judges it together with the server's log.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAIL(...) (printf("FAIL: " __VA_ARGS__), printf("\n"), 1)
#define A4 VK_FORMAT_A4R4G4B4_UNORM_PACK16

static VkDevice dev;
#define D(n) static PFN_##n n
D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkAllocateMemory); D(vkBindImageMemory); D(vkCreateImageView);
D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkBindBufferMemory); D(vkMapMemory); D(vkCreateShaderModule);
D(vkCreateDescriptorSetLayout); D(vkCreatePipelineLayout); D(vkCreateComputePipelines); D(vkCreateDescriptorPool);
D(vkAllocateDescriptorSets); D(vkUpdateDescriptorSets); D(vkCreateCommandPool); D(vkAllocateCommandBuffers);
D(vkBeginCommandBuffer); D(vkEndCommandBuffer); D(vkCmdBindPipeline); D(vkCmdBindDescriptorSets); D(vkCmdDispatch);
D(vkCmdPipelineBarrier); D(vkCmdCopyImageToBuffer); D(vkCmdCopyBufferToImage); D(vkCmdClearColorImage); D(vkCmdBlitImage);
D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkGetDeviceQueue); D(vkCreateSampler); D(vkDestroyDevice);

static const uint32_t sample_spv[] = {
#include "pvbgra_sample_comp.inc"
};

static VkPhysicalDeviceMemoryProperties mp;
static VkQueue q;
static VkCommandPool cpool;
static VkDescriptorPool dpool;
static VkDescriptorSetLayout dsl;
static VkPipelineLayout pl;
static VkPipeline pipe;
static VkSampler smp;

static uint32_t mtype(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if (bits & (1u << i)) return i;
    return 0;
}

static VkBuffer hostbuf(VkDeviceSize size, VkBufferUsageFlags usage, void **map)
{
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b;
    if (vkCreateBuffer(dev, &bi, NULL, &b)) return VK_NULL_HANDLE;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                               mtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory m;
    if (vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b, m, 0) || vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map)) return VK_NULL_HANDLE;
    memset(*map, 0, (size_t)size);
    return b;
}

/* a 2x2 A4R4G4B4 texture as DXVK's D3D9 makes one */
static VkImage texture(void)
{
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, A4, {2, 2, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ci, NULL, &img)) return VK_NULL_HANDLE;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory m;
    if (vkAllocateMemory(dev, &ai, NULL, &m) || vkBindImageMemory(dev, img, m, 0)) return VK_NULL_HANDLE;
    return img;
}

static void barrier(VkCommandBuffer cb, VkImage i, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT,
                              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                              i, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkCommandBuffer begin(void)
{
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    if (vkAllocateCommandBuffers(dev, &ai, &cb)) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

static int finish(VkCommandBuffer cb)
{
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    return vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) || vkQueueWaitIdle(q);
}

static const VkBufferImageCopy whole = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {2, 2, 1}};

/* the texture's four words (it is in TRANSFER_SRC_OPTIMAL) */
static int read_raw(VkImage img, uint16_t out[4])
{
    void *map;
    VkBuffer b = hostbuf(64, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &map);
    VkCommandBuffer cb = b ? begin() : VK_NULL_HANDLE;
    if (!cb) return 1;
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &whole);
    if (finish(cb)) return 1;
    memcpy(out, map, 8);
    return 0;
}

/* texel (1,1) through a view of the texture with these components (the texture is in SHADER_READ_ONLY_OPTIMAL) */
static int sample(VkImage img, VkComponentMapping cm, uint32_t out[4])
{
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, A4, cm, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView v;
    if (vkCreateImageView(dev, &vi, NULL, &v)) return 1;
    void *map;
    VkBuffer ob = hostbuf(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &map);
    VkDescriptorSetAllocateInfo sai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1, &dsl};
    VkDescriptorSet set;
    if (!ob || vkAllocateDescriptorSets(dev, &sai, &set)) return 1;
    VkDescriptorImageInfo ii = {smp, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo bi = {ob, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, NULL, NULL},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi, NULL}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    VkCommandBuffer cb = begin();
    if (!cb) return 1;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cb, 1, 1, 1);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    if (finish(cb)) return 1;
    memcpy(out, map, 16);
    return 0;
}

static int near4(const uint32_t a[4], uint32_t r, uint32_t g, uint32_t b, uint32_t al)
{
    const uint32_t w[4] = {r, g, b, al};
    for (int k = 0; k < 4; k++)
        if (a[k] + 1 < w[k] || a[k] > w[k] + 1) return 0;
    return 1;
}

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return FAIL("no libvulkan.so.1");
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    VkInstance inst = VK_NULL_HANDLE;
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "fmt4444_check", 1, "DXVK", 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) return FAIL("instance");
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkGetPhysicalDeviceProperties);
    GI(vkGetPhysicalDeviceFormatProperties);
    GI(vkGetPhysicalDeviceQueueFamilyProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) return FAIL("no physical device");
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    if (props.apiVersion < VK_API_VERSION_1_3) return printf("SKIP: Vulkan %u.%u (A4R4G4B4 is core from 1.3)\n", VK_API_VERSION_MAJOR(props.apiVersion),
                                                            VK_API_VERSION_MINOR(props.apiVersion)), 0;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(pd, A4, &fp);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((fp.optimalTilingFeatures & need) != need) return printf("SKIP: A4R4G4B4 optimal features 0x%x\n", fp.optimalTilingFeatures), 0;
    int can_blit = (fp.optimalTilingFeatures & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) ==
                   (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t qfam = 0;
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT)) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return FAIL("device");
#undef D
#define D(x) x = (PFN_##x)vkGetDeviceProcAddr(dev, #x)
    D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkAllocateMemory); D(vkBindImageMemory); D(vkCreateImageView);
    D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkBindBufferMemory); D(vkMapMemory); D(vkCreateShaderModule);
    D(vkCreateDescriptorSetLayout); D(vkCreatePipelineLayout); D(vkCreateComputePipelines); D(vkCreateDescriptorPool);
    D(vkAllocateDescriptorSets); D(vkUpdateDescriptorSets); D(vkCreateCommandPool); D(vkAllocateCommandBuffers);
    D(vkBeginCommandBuffer); D(vkEndCommandBuffer); D(vkCmdBindPipeline); D(vkCmdBindDescriptorSets); D(vkCmdDispatch);
    D(vkCmdPipelineBarrier); D(vkCmdCopyImageToBuffer); D(vkCmdCopyBufferToImage); D(vkCmdClearColorImage); D(vkCmdBlitImage);
    D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkGetDeviceQueue); D(vkCreateSampler); D(vkDestroyDevice);
    vkGetDeviceQueue(dev, qfam, 0, &q);

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 8, 2, ps};
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b};
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    if (vkCreateCommandPool(dev, &cpi, NULL, &cpool) || vkCreateDescriptorPool(dev, &dpi, NULL, &dpool) ||
        vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl) || vkCreateSampler(dev, &sci, NULL, &smp))
        return FAIL("pools/layout/sampler");
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 0, NULL};
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(sample_spv), sample_spv};
    VkShaderModule sm;
    if (vkCreatePipelineLayout(dev, &pli, NULL, &pl) || vkCreateShaderModule(dev, &smi, NULL, &sm)) return FAIL("pipeline layout/module");
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL},
                                        pl, VK_NULL_HANDLE, -1};
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe)) return FAIL("pipeline");

    /* the texture, uploaded; a second one cleared; a third blitted into */
    VkImage t1 = texture(), t2 = texture(), t3 = texture();
    void *up;
    VkBuffer ub = hostbuf(64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &up);
    if (!t1 || !t2 || !t3 || !ub) return FAIL("textures");
    const uint16_t words[4] = {0xF00F, 0x0FF0, 0x1234, 0x7842}; /* texel (1,1) last */
    memcpy(up, words, sizeof(words));
    VkCommandBuffer cb = begin();
    if (!cb) return FAIL("command buffer");
    for (int k = 0; k < 3; k++) barrier(cb, k == 0 ? t1 : k == 1 ? t2 : t3, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cb, ub, t1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
    VkClearColorValue cc = {.float32 = {8 / 15.0f, 4 / 15.0f, 2 / 15.0f, 7 / 15.0f}};
    VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, t2, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
    barrier(cb, t1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (can_blit) {
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {2, 2, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {2, 2, 1}}};
        vkCmdBlitImage(cb, t1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t3, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
    }
    barrier(cb, t2, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(cb, t3, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (finish(cb)) return FAIL("upload/clear/blit submit");

    uint16_t raw[4], craw[4], braw[4] = {0};
    if (read_raw(t1, raw) || read_raw(t2, craw) || (can_blit && read_raw(t3, braw))) return FAIL("read back");
    cb = begin();
    if (!cb) return FAIL("command buffer");
    barrier(cb, t1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(cb, t2, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (finish(cb)) return FAIL("layout submit");
    const VkComponentMapping plain = {0, 0, 0, 0}, x4 = {0, 0, 0, VK_COMPONENT_SWIZZLE_ONE},
                             swz = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G};
    uint32_t s1[4], s2[4], s3[4], s4[4];
    if (sample(t1, plain, s1) || sample(t1, x4, s2) || sample(t1, swz, s3) || sample(t2, plain, s4)) return FAIL("sample");

    printf("RESULT sampled=%u,%u,%u,%u x4=%u,%u,%u,%u swz=%u,%u,%u,%u raw=%04X.%04X.%04X.%04X clear=%04X/%u,%u,%u,%u blit=", s1[0], s1[1], s1[2], s1[3],
           s2[0], s2[1], s2[2], s2[3], s3[0], s3[1], s3[2], s3[3], raw[0], raw[1], raw[2], raw[3], craw[3], s4[0], s4[1], s4[2], s4[3]);
    if (can_blit) printf("%04X.%04X.%04X.%04X\n", braw[0], braw[1], braw[2], braw[3]);
    else printf("none\n");
    int ok = near4(s1, 136, 68, 34, 119) && near4(s2, 136, 68, 34, 255) && near4(s3, 34, 255, 136, 68) && !memcmp(raw, words, sizeof(words)) &&
             craw[0] == 0x7842 && craw[3] == 0x7842 && near4(s4, 136, 68, 34, 119) && (!can_blit || !memcmp(braw, words, sizeof(words)));
    vkQueueWaitIdle(q);
    vkDestroyDevice(dev, NULL);
    if (!ok) return printf("FAILED: readings are not what A4R4G4B4 means (want sampled=136,68,34,119 x4=136,68,34,255 swz=34,255,136,68 "
                           "raw=F00F.0FF0.1234.7842 clear=7842/136,68,34,119 blit=F00F.0FF0.1234.7842)\n"), 2;
    printf("OK: A4R4G4B4 sampled, swizzled, copied, cleared and blitted right\n");
    return 0;
}
