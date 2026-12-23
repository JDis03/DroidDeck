/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * a8font_check: a D3D11 A8_UNORM texture (font atlases, UI masks) as DXVK makes it on a driver without VK_FORMAT_A8_UNORM_KHR:
 * an R8_UNORM image sampled through a view with the components {ZERO, ZERO, ZERO, R} (kuro.exe, Trails through Daybreak, DXVK
 * 3.1.1 on a Mali-G925: 'DXGI: VK_FORMAT_A8_UNORM_KHR -> VK_FORMAT_R8_UNORM'; its menu text drew as dots, then not at all;
 * player logs). A 2x2 texture, texel (1,1) = 180, the others 0 / 255 / 77. Read:
 *   plain   through an identity view: want 180,0,0,255
 *   a8      through DXVK's A8 view {ZERO, ZERO, ZERO, R}: want 0,0,0,180
 *   ident   through {R, G, B, A} spelled out: want 180,0,0,255
 *   raw     vkCmdCopyImageToBuffer: the four bytes as uploaded
 * Prints "RESULT plain=... a8=... ident=... raw=..." then OK, or FAILED (rc 2: readings wrong; rc 1: could not run).
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAIL(...) (printf("FAIL: " __VA_ARGS__), printf("\n"), 1)
#define R8 VK_FORMAT_R8_UNORM

#define D(n) static PFN_##n n
D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkAllocateMemory); D(vkBindImageMemory); D(vkCreateImageView);
D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkBindBufferMemory); D(vkMapMemory); D(vkCreateShaderModule);
D(vkCreateDescriptorSetLayout); D(vkCreatePipelineLayout); D(vkCreateComputePipelines); D(vkCreateDescriptorPool);
D(vkAllocateDescriptorSets); D(vkUpdateDescriptorSets); D(vkCreateCommandPool); D(vkAllocateCommandBuffers);
D(vkBeginCommandBuffer); D(vkEndCommandBuffer); D(vkCmdBindPipeline); D(vkCmdBindDescriptorSets); D(vkCmdDispatch);
D(vkCmdPipelineBarrier); D(vkCmdCopyImageToBuffer); D(vkCmdCopyBufferToImage); D(vkCmdClearColorImage); D(vkCmdBlitImage);
D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkGetDeviceQueue); D(vkCreateSampler); D(vkDestroyDevice);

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

/* a 2x2 R8_UNORM texture as DXVK makes one for DXGI_FORMAT_A8_UNORM (no VK_FORMAT_A8_UNORM_KHR) */
static VkImage texture(void)
{
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, R8, {2, 2, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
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

/* the texture's four bytes (it is in TRANSFER_SRC_OPTIMAL) */
static int read_raw(VkImage img, uint8_t out[4])
{
    void *map;
    VkBuffer b = hostbuf(64, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &map);
    VkCommandBuffer cb = b ? begin() : VK_NULL_HANDLE;
    if (!cb) return 1;
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &whole);
    if (finish(cb)) return 1;
    memcpy(out, map, 4);
    return 0;
}

/* texel (1,1) through a view of the texture with these components (the texture is in SHADER_READ_ONLY_OPTIMAL) */
static int sample(VkImage img, VkComponentMapping cm, uint32_t out[4])
{
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, R8, cm, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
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
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "a8font_check", 1, "DXVK", 0, VK_API_VERSION_1_1};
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
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(pd, R8, &fp);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((fp.optimalTilingFeatures & need) != need) return FAIL("R8_UNORM optimal features 0x%x", fp.optimalTilingFeatures);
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

    VkImage t1 = texture();
    void *up;
    VkBuffer ub = hostbuf(64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &up);
    if (!t1 || !ub) return FAIL("texture");
    const uint8_t bytes[4] = {0, 255, 77, 180}; /* texel (1,1) last */
    memcpy(up, bytes, sizeof(bytes));
    VkCommandBuffer cb = begin();
    if (!cb) return FAIL("command buffer");
    barrier(cb, t1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cb, ub, t1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
    barrier(cb, t1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (finish(cb)) return FAIL("upload submit");
    uint8_t raw[4];
    if (read_raw(t1, raw)) return FAIL("read back");
    cb = begin();
    if (!cb) return FAIL("command buffer");
    barrier(cb, t1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (finish(cb)) return FAIL("layout submit");
    const VkComponentMapping plain = {0, 0, 0, 0},
                             a8 = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R},
                             ident = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    uint32_t s1[4], s2[4], s3[4];
    if (sample(t1, plain, s1) || sample(t1, a8, s2) || sample(t1, ident, s3)) return FAIL("sample");
    printf("RESULT plain=%u,%u,%u,%u a8=%u,%u,%u,%u ident=%u,%u,%u,%u raw=%u.%u.%u.%u\n", s1[0], s1[1], s1[2], s1[3], s2[0], s2[1], s2[2], s2[3],
           s3[0], s3[1], s3[2], s3[3], raw[0], raw[1], raw[2], raw[3]);
    int ok = near4(s1, 180, 0, 0, 255) && near4(s2, 0, 0, 0, 180) && near4(s3, 180, 0, 0, 255) && !memcmp(raw, bytes, sizeof(bytes));
    vkQueueWaitIdle(q);
    vkDestroyDevice(dev, NULL);
    if (!ok) return printf("FAILED: want plain=180,0,0,255 a8=0,0,0,180 ident=180,0,0,255 raw=0.255.77.180\n"), 2;
    printf("OK: A8 font texture (R8 + {ZERO,ZERO,ZERO,R}) sampled right\n");
    return 0;
}
