/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * descgrow_check (low-memory step 3): vkd3d-proton's descriptor heaps as it makes them on Mali (no mutable
 * descriptors): per heap one update-after-bind set per descriptor kind, variable count 1,000,000, each
 * zero-filled by one null write over its whole count; CPU-only heaps from layouts no pipeline layout names
 * (vkd3d's host layouts), shader-visible ones from layouts its root signatures name. Descriptors are written
 * into the CPU heap at 5, 70,000 and 300,000 and copied to the shader-visible heap; a never-written CPU
 * descriptor (900,000) is copied too (null); a second shader-visible heap is made BEFORE its pipeline layout
 * exists, written at 7, bound, and written at 600,000 after the bind. Dispatches read every one back.
 * With VKBRIDGE_DESC_GROW=1 the server makes the CPU heap's sets small and grows them as written
 * (server_descgrow.c); the reads must be the same either way.
 * DESCGROW_SV=1 (SVSIZE T1/T4, 2026-11-23) adds a vkd3d-style shader-visible heap of five type sets (its layouts named by a
 * pipeline layout first, variable count 400,000; types 2/3/7/4/5 as vkd3d's), zero-filled, written / copied to the ends
 * 300,000 (sampled image: one write, a CPU-heap copy below it, one in a write call of several), 120,000 (storage image: a
 * copy from the CPU heap's null rest, the slow path), 5,000 (storage buffer, in the write call of several), 0 (uniform texel
 * buffer: zero-fill only) and 70,000 (storage texel buffer: one null write), and bound. DESCGROW_SV=half: the ends halved.
 *
 *   cc -O2 -Wall -Ithird_party/Vulkan-Headers-1.4.341/include -Icommon -Icommon/gen -Itests \
 *      -o host/out/descgrow_check tests/descgrow_check.c -ldl          (from the repository root)
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT 1000000u       /* vkd3d's VKD3D_MIN_VIEW_DESCRIPTOR_COUNT */
#define MALI_LIMIT 500000u   /* Mali-G720 r44 */

/* glslc -O --target-env=vulkan1.2 of:
 *   #extension GL_EXT_nonuniform_qualifier : require
 *   #extension GL_EXT_samplerless_texture_functions : require
 *   layout(local_size_x = 1) in;
 *   layout(set = 0, binding = 0) uniform utexture2D tex[];
 *   layout(set = 1, binding = 0, r32ui) uniform readonly uimage2D img[];
 *   layout(set = 2, binding = 1, std430) readonly buffer B { uint v; } buf[];
 *   layout(set = 3, binding = 0, std430) writeonly buffer O { uint o[3]; } outp;
 *   layout(push_constant) uniform P { uint i; } pc;
 *   void main() { uint i = pc.i; outp.o[0] = texelFetch(tex[i], ivec2(0), 0).x;
 *                 outp.o[1] = imageLoad(img[i], ivec2(0)).x; outp.o[2] = buf[i].v; } */
static const uint32_t spv_dl_comp[] = {
    0x07230203,0x00010500,0x000d000a,0x0000003e,0x00000000,0x00020011,
    0x00000001,0x00020011,0x000014b6,0x0006000b,0x00000001,0x4c534c47,
    0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x000a000f,0x00000005,0x00000004,0x6e69616d,0x00000000,0x0000000b,
    0x00000015,0x00000019,0x0000002a,0x00000036,0x00060010,0x00000004,
    0x00000011,0x00000001,0x00000001,0x00000001,0x00050048,0x00000009,
    0x00000000,0x00000023,0x00000000,0x00030047,0x00000009,0x00000002,
    0x00040047,0x00000012,0x00000006,0x00000004,0x00040048,0x00000013,
    0x00000000,0x00000019,0x00050048,0x00000013,0x00000000,0x00000023,
    0x00000000,0x00030047,0x00000013,0x00000002,0x00040047,0x00000015,
    0x00000022,0x00000003,0x00040047,0x00000015,0x00000021,0x00000000,
    0x00040047,0x00000019,0x00000022,0x00000000,0x00040047,0x00000019,
    0x00000021,0x00000000,0x00040047,0x0000002a,0x00000022,0x00000001,
    0x00040047,0x0000002a,0x00000021,0x00000000,0x00030047,0x0000002a,
    0x00000018,0x00040048,0x00000033,0x00000000,0x00000018,0x00050048,
    0x00000033,0x00000000,0x00000023,0x00000000,0x00030047,0x00000033,
    0x00000002,0x00040047,0x00000036,0x00000022,0x00000002,0x00040047,
    0x00000036,0x00000021,0x00000001,0x00040047,0x0000003d,0x0000000b,
    0x00000019,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,
    0x00040015,0x00000006,0x00000020,0x00000000,0x0003001e,0x00000009,
    0x00000006,0x00040020,0x0000000a,0x00000009,0x00000009,0x0004003b,
    0x0000000a,0x0000000b,0x00000009,0x00040015,0x0000000c,0x00000020,
    0x00000001,0x0004002b,0x0000000c,0x0000000d,0x00000000,0x00040020,
    0x0000000e,0x00000009,0x00000006,0x0004002b,0x00000006,0x00000011,
    0x00000003,0x0004001c,0x00000012,0x00000006,0x00000011,0x0003001e,
    0x00000013,0x00000012,0x00040020,0x00000014,0x0000000c,0x00000013,
    0x0004003b,0x00000014,0x00000015,0x0000000c,0x00090019,0x00000016,
    0x00000006,0x00000001,0x00000000,0x00000000,0x00000000,0x00000001,
    0x00000000,0x0003001d,0x00000017,0x00000016,0x00040020,0x00000018,
    0x00000000,0x00000017,0x0004003b,0x00000018,0x00000019,0x00000000,
    0x00040020,0x0000001b,0x00000000,0x00000016,0x00040017,0x0000001e,
    0x0000000c,0x00000002,0x0005002c,0x0000001e,0x0000001f,0x0000000d,
    0x0000000d,0x00040017,0x00000020,0x00000006,0x00000004,0x00040020,
    0x00000024,0x0000000c,0x00000006,0x0004002b,0x0000000c,0x00000026,
    0x00000001,0x00090019,0x00000027,0x00000006,0x00000001,0x00000000,
    0x00000000,0x00000000,0x00000002,0x00000021,0x0003001d,0x00000028,
    0x00000027,0x00040020,0x00000029,0x00000000,0x00000028,0x0004003b,
    0x00000029,0x0000002a,0x00000000,0x00040020,0x0000002c,0x00000000,
    0x00000027,0x0004002b,0x0000000c,0x00000032,0x00000002,0x0003001e,
    0x00000033,0x00000006,0x0003001d,0x00000034,0x00000033,0x00040020,
    0x00000035,0x0000000c,0x00000034,0x0004003b,0x00000035,0x00000036,
    0x0000000c,0x00040017,0x0000003b,0x00000006,0x00000003,0x0004002b,
    0x00000006,0x0000003c,0x00000001,0x0006002c,0x0000003b,0x0000003d,
    0x0000003c,0x0000003c,0x0000003c,0x00050036,0x00000002,0x00000004,
    0x00000000,0x00000003,0x000200f8,0x00000005,0x00050041,0x0000000e,
    0x0000000f,0x0000000b,0x0000000d,0x0004003d,0x00000006,0x00000010,
    0x0000000f,0x00050041,0x0000001b,0x0000001c,0x00000019,0x00000010,
    0x0004003d,0x00000016,0x0000001d,0x0000001c,0x0007005f,0x00000020,
    0x00000021,0x0000001d,0x0000001f,0x00002002,0x0000000d,0x00050051,
    0x00000006,0x00000023,0x00000021,0x00000000,0x00060041,0x00000024,
    0x00000025,0x00000015,0x0000000d,0x0000000d,0x0003003e,0x00000025,
    0x00000023,0x00050041,0x0000002c,0x0000002d,0x0000002a,0x00000010,
    0x0004003d,0x00000027,0x0000002e,0x0000002d,0x00060062,0x00000020,
    0x0000002f,0x0000002e,0x0000001f,0x00002000,0x00050051,0x00000006,
    0x00000030,0x0000002f,0x00000000,0x00060041,0x00000024,0x00000031,
    0x00000015,0x0000000d,0x00000026,0x0003003e,0x00000031,0x00000030,
    0x00060041,0x00000024,0x00000038,0x00000036,0x00000010,0x0000000d,
    0x0004003d,0x00000006,0x00000039,0x00000038,0x00060041,0x00000024,
    0x0000003a,0x00000015,0x0000000d,0x00000032,0x0003003e,0x0000003a,
    0x00000039,0x000100fd,0x00010038
};

static VkDevice dev;
static VkQueue queue;
static VkCommandPool cpool;
static VkPhysicalDeviceMemoryProperties mp;
static int failures, checks;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties2); I(vkGetPhysicalDeviceFeatures2);
I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
I(vkDestroyInstance); I(vkDestroyDevice); I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers);
I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkQueueSubmit); I(vkQueueWaitIdle); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements);
I(vkAllocateMemory); I(vkBindBufferMemory); I(vkMapMemory); I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkBindImageMemory);
I(vkCreateImageView); I(vkCmdPipelineBarrier); I(vkCmdClearColorImage); I(vkCreateShaderModule); I(vkCreateDescriptorSetLayout);
I(vkGetDescriptorSetLayoutSupport); I(vkCreatePipelineLayout); I(vkCreateComputePipelines); I(vkCreateDescriptorPool);
I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets); I(vkCreateDescriptorUpdateTemplate); I(vkUpdateDescriptorSetWithTemplate);
I(vkCmdBindPipeline); I(vkCmdBindDescriptorSets); I(vkCmdPushConstants); I(vkCmdDispatch); I(vkDestroyDescriptorPool);
#undef I

static void check(int ok, const char *what, const char *detail)
{
    checks++;
    if (!ok) failures++;
    printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail && *detail ? ": " : "", detail ? detail : "");
    fflush(stdout);
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

/* A host-visible, coherent buffer holding one value (or the dispatch's output). */
static VkBuffer make_buffer(uint32_t value, uint32_t **map)
{
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b;
    if (vkCreateBuffer(dev, &ci, NULL, &b)) return VK_NULL_HANDLE;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, b, &r);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size,
                               mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory m;
    uint32_t *p;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b, m, 0) ||
        vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p))
        return VK_NULL_HANDLE;
    memset(p, 0, 256);
    p[0] = value;
    if (map) *map = p;
    return b;
}

/* A 1x1 R32_UINT image cleared to value, left in GENERAL; its view. */
static VkImageView make_image(VkCommandBuffer cb, uint32_t value)
{
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R32_UINT, {1, 1, 1}, 1, 1,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ci, NULL, &img)) return VK_NULL_HANDLE;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(dev, img, &r);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, mem_type(r.memoryTypeBits, 0)};
    VkDeviceMemory m;
    if (vkAllocateMemory(dev, &ai, NULL, &m) || vkBindImageMemory(dev, img, m, 0)) return VK_NULL_HANDLE;
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, range};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkClearColorValue c = {.uint32 = {value, 0, 0, 0}};
    vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &range);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32_UINT,
                                 {0}, range};
    VkImageView v;
    return vkCreateImageView(dev, &vci, NULL, &v) ? VK_NULL_HANDLE : v;
}

/* One of vkd3d's bindless layouts: the big binding last (after `extra` single storage buffers). */
static VkDescriptorSetLayout make_layout(VkDescriptorType type, int extra, int host, VkDescriptorSetLayoutSupport *support)
{
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL},
                                         {extra, type, COUNT, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorBindingFlags f[2] = {0, host ? VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT
                                            : VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT |
                                                  VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT};
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL,
                                                      (uint32_t)extra + 1, f + 1 - extra};
    VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &fi,
                                          host ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, (uint32_t)extra + 1,
                                          b + 1 - extra};
    if (support) vkGetDescriptorSetLayoutSupport(dev, &ci, support);
    VkDescriptorSetLayout l;
    return vkCreateDescriptorSetLayout(dev, &ci, NULL, &l) ? VK_NULL_HANDLE : l;
}

static VkDescriptorPool make_pool(int host)
{
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, COUNT}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, COUNT},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, COUNT + 1}};
    VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
                                     host ? 0 : VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 3, 3, ps};
    VkDescriptorPool p;
    return vkCreateDescriptorPool(dev, &ci, NULL, &p) ? VK_NULL_HANDLE : p;
}

static int alloc_sets(VkDescriptorPool pool, const VkDescriptorSetLayout *layouts, VkDescriptorSet *sets)
{
    uint32_t counts[3] = {COUNT, COUNT, COUNT};
    VkDescriptorSetVariableDescriptorCountAllocateInfo vi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
                                                             NULL, 3, counts};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, &vi, pool, 3, layouts};
    return vkAllocateDescriptorSets(dev, &ai, sets) == VK_SUCCESS;
}

/* Writes one descriptor of each kind at elem (n copies of it for the sampled image). */
static void write3(const VkDescriptorSet *sets, uint32_t elem, uint32_t n, VkImageView tex, VkImageView img, VkBuffer buf)
{
    VkDescriptorImageInfo ti[8], si = {VK_NULL_HANDLE, img, VK_IMAGE_LAYOUT_GENERAL};
    for (uint32_t i = 0; i < n && i < 8; i++) ti[i] = (VkDescriptorImageInfo){VK_NULL_HANDLE, tex, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi = {buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[3] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[0], 0, elem, n, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ti, NULL, NULL},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[1], 0, elem, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &si, NULL, NULL},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[2], 1, elem, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi, NULL},
    };
    vkUpdateDescriptorSets(dev, 3, w, 0, NULL);
}

static void copy3(const VkDescriptorSet *src, const VkDescriptorSet *dst, uint32_t elem)
{
    VkCopyDescriptorSet c[3];
    for (int i = 0; i < 3; i++)
        c[i] = (VkCopyDescriptorSet){VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, src[i], i == 2, elem, dst[i], i == 2, elem, 1};
    vkUpdateDescriptorSets(dev, 0, NULL, 3, c);
}


static void null_fill(VkDescriptorSet s, uint32_t binding, VkDescriptorType t)
{
    /* vkd3d's d3d12_descriptor_heap_zero_initialize: one write over the whole count */
    VkDescriptorImageInfo *ii = calloc(COUNT, sizeof(*ii));
    VkDescriptorBufferInfo *bi = calloc(COUNT, sizeof(*bi));
    for (uint32_t i = 0; i < COUNT; i++) bi[i].range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, s, binding, 0, COUNT, t,
                              t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ? NULL : ii, t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ? bi : NULL, NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    free(ii);
    free(bi);
}

/* the same zero-fill for any count and kind (texel buffers: null views) */
static void null_fill_n(VkDescriptorSet s, uint32_t binding, VkDescriptorType t, uint32_t count)
{
    VkDescriptorImageInfo *ii = calloc(count, sizeof(*ii));
    VkDescriptorBufferInfo *bi = calloc(count, sizeof(*bi));
    VkBufferView *tv = calloc(count, sizeof(*tv));
    for (uint32_t i = 0; i < count; i++) bi[i].range = VK_WHOLE_SIZE;
    int texel = t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, s, binding, 0, count, t,
                              t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || texel ? NULL : ii, t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ? bi : NULL,
                              texel ? tv : NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    free(ii);
    free(bi);
    free(tv);
}

#define SVN 400000u /* the SV heap's variable count */
#define SVB 3u      /* its variable binding (other layouts' signatures differ) */

static VkDescriptorSetLayout make_sv_layout(VkDescriptorType type)
{
    VkDescriptorSetLayoutBinding b = {SVB, type, SVN, VK_SHADER_STAGE_ALL, NULL};
    VkDescriptorBindingFlags f = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT |
                                 VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, 1, &f};
    VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &fi,
                                          VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, 1, &b};
    VkDescriptorSetLayout l;
    return vkCreateDescriptorSetLayout(dev, &ci, NULL, &l) ? VK_NULL_HANDLE : l;
}

static void null_fill3(const VkDescriptorSet *s)
{
    null_fill(s[0], 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    null_fill(s[1], 0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    null_fill(s[2], 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
}

static VkPipeline make_pipe(VkPipelineLayout pl)
{
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_dl_comp), spv_dl_comp};
    VkShaderModule sm;
    if (vkCreateShaderModule(dev, &smci, NULL, &sm)) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm,
                                                   "main", NULL};
    cpci.layout = pl;
    VkPipeline p;
    return vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &p) ? VK_NULL_HANDLE : p;
}

static VkCommandBuffer record(VkPipeline pipe, VkPipelineLayout pl, const VkDescriptorSet *sets, uint32_t idx)
{
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, 0, NULL};
    vkAllocateCommandBuffers(dev, &cai, &cb);
    vkBeginCommandBuffer(cb, &bi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 4, sets, 0, NULL);
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &idx);
    vkCmdDispatch(cb, 1, 1, 1);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vkEndCommandBuffer(cb);
    return cb;
}

static uint32_t *res;

static void run_read(VkCommandBuffer cb, const uint32_t want[3], const char *what)
{
    char d[160];
    res[0] = res[1] = res[2] = 0xdeadbeef;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    VkResult r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    if (r == VK_SUCCESS) r = vkQueueWaitIdle(queue);
    snprintf(d, sizeof(d), "%d, got %x %x %x, want %x %x %x", r, res[0], res[1], res[2], want[0], want[1], want[2]);
    check(r == VK_SUCCESS && !memcmp(res, want, 3 * sizeof(uint32_t)), what, d);
}

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL loader: %s\n", dlerror());
        return 2;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-descgrow", 1, "vkd3d", 1, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        check(0, "instance", NULL);
        return 1;
    }
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceProperties2); G(vkGetPhysicalDeviceFeatures2);
    G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkGetPhysicalDeviceMemoryProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr);
    G(vkDestroyInstance);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) {
        check(0, "physical device", "none");
        return 1;
    }
    VkPhysicalDeviceRobustness2FeaturesEXT r2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &r2};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    VkPhysicalDeviceRobustness2FeaturesEXT e2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    e2.nullDescriptor = r2.nullDescriptor;
    VkPhysicalDeviceVulkan12Features e12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, r2.nullDescriptor ? &e2 : NULL};
    e12.descriptorIndexing = e12.runtimeDescriptorArray = e12.descriptorBindingPartiallyBound = VK_TRUE;
    e12.descriptorBindingVariableDescriptorCount = e12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    e12.descriptorBindingStorageImageUpdateAfterBind = e12.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
    e12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
    e12.descriptorBindingUniformTexelBufferUpdateAfterBind = f12.descriptorBindingUniformTexelBufferUpdateAfterBind;
    e12.descriptorBindingStorageTexelBufferUpdateAfterBind = f12.descriptorBindingStorageTexelBufferUpdateAfterBind;
    e12.shaderSampledImageArrayNonUniformIndexing = f12.shaderSampledImageArrayNonUniformIndexing;
    e12.shaderStorageImageArrayNonUniformIndexing = f12.shaderStorageImageArrayNonUniformIndexing;
    e12.shaderStorageBufferArrayNonUniformIndexing = f12.shaderStorageBufferArrayNonUniformIndexing;
    VkPhysicalDeviceFeatures2 ef = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &e12};
    ef.features.shaderSampledImageArrayDynamicIndexing = ef.features.shaderStorageImageArrayDynamicIndexing = VK_TRUE;
    ef.features.shaderStorageBufferArrayDynamicIndexing = VK_TRUE;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 16, qfam;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT) break;
    float prio = 1.0f;
    const char *ext[1] = {"VK_EXT_robustness2"};
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &ef, 0, 1, &qci, 0, NULL, r2.nullDescriptor ? 1 : 0, ext, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        check(0, "device", NULL);
        return 1;
    }
    printf("INFO nullDescriptor %u\n", r2.nullDescriptor);
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkDestroyDevice); G(vkGetDeviceQueue); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer);
    G(vkEndCommandBuffer); G(vkQueueSubmit); G(vkQueueWaitIdle); G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory);
    G(vkBindBufferMemory); G(vkMapMemory); G(vkCreateImage); G(vkGetImageMemoryRequirements); G(vkBindImageMemory); G(vkCreateImageView);
    G(vkCmdPipelineBarrier); G(vkCmdClearColorImage); G(vkCreateShaderModule); G(vkCreateDescriptorSetLayout);
    G(vkGetDescriptorSetLayoutSupport); G(vkCreatePipelineLayout); G(vkCreateComputePipelines); G(vkCreateDescriptorPool);
    G(vkAllocateDescriptorSets); G(vkUpdateDescriptorSets); G(vkCreateDescriptorUpdateTemplate); G(vkUpdateDescriptorSetWithTemplate);
    G(vkCmdBindPipeline); G(vkCmdBindDescriptorSets); G(vkCmdPushConstants); G(vkCmdDispatch); G(vkDestroyDescriptorPool);
#undef G
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    vkCreateCommandPool(dev, &pci, NULL, &cpool);

    /* Shader-visible layouts L (named by a pipeline layout at once), host layouts H (named by none), late
     * shader-visible layouts V (named only after their heap is made). All as vkd3d makes them on Mali. */
    VkDescriptorSetLayout L[4], H[3], V[4];
    for (int k = 0; k < 3; k++) {
        VkDescriptorType t = k == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : k == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        L[k] = make_layout(t, k == 2, 0, NULL);
        H[k] = make_layout(t, k == 2, 0, NULL);
        V[k] = make_layout(t, k == 2, 0, NULL);
    }
    VkDescriptorSetLayoutBinding ob = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo oci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &ob};
    if (vkCreateDescriptorSetLayout(dev, &oci, NULL, &L[3])) L[3] = VK_NULL_HANDLE;
    V[3] = L[3];
    check(L[0] && L[1] && L[2] && L[3] && H[0] && H[1] && H[2] && V[0] && V[1] && V[2], "set layouts at 1,000,000", NULL);
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 4, L, 1, &pcr};
    VkPipelineLayout pl, pl2;
    if (vkCreatePipelineLayout(dev, &plci, NULL, &pl)) {
        check(0, "pipeline layout", NULL);
        return 1;
    }

    VkDescriptorPool up = make_pool(0), hp = make_pool(0), vp = make_pool(0);
    VkDescriptorSet S[4], HS[3], VS[4];
    int ok = up && hp && vp && alloc_sets(up, L, S) && alloc_sets(hp, H, HS) && alloc_sets(vp, V, VS);
    check(ok, "three heaps of three sets at a variable count of 1,000,000", NULL);
    VkDescriptorPoolSize ops = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo opci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 2, 1, &ops};
    VkDescriptorPool opool;
    VkDescriptorSetAllocateInfo oai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 1, &L[3]};
    ok = ok && !vkCreateDescriptorPool(dev, &opci, NULL, &opool) && (oai.descriptorPool = opool) && !vkAllocateDescriptorSets(dev, &oai, &S[3]);
    if (!ok) {
        check(0, "setup", NULL);
        return 1;
    }
    VS[3] = S[3];
    null_fill3(S);
    null_fill3(HS);
    null_fill3(VS);

    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkAllocateCommandBuffers(dev, &cai, &cb);
    vkBeginCommandBuffer(cb, &bi);
    VkImageView t2 = make_image(cb, 0x1002), i2 = make_image(cb, 0x2002), t5 = make_image(cb, 0x1005), i5 = make_image(cb, 0x2005);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    VkBuffer b2 = make_buffer(0x3002, NULL), b5 = make_buffer(0x3005, NULL), bo = make_buffer(0, &res);
    check(t2 && i2 && t5 && i5 && b2 && b5 && bo, "images and buffers", NULL);
    VkDescriptorBufferInfo ob_info = {bo, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet ow = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, S[3], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &ob_info, NULL};
    vkUpdateDescriptorSets(dev, 1, &ow, 0, NULL);

    /* CPU heap -> shader-visible heap, as vkd3d's CopyDescriptors */
    const uint32_t at[3] = {5, 70000, 300000};
    write3(S, 2, 1, t2, i2, b2);
    for (int k = 0; k < 3; k++) {
        write3(HS, at[k], 1, t5, i5, b5);
        copy3(HS, S, at[k]);
    }
    {   /* a never-written CPU descriptor (null-filled) copied over index 9 */
        write3(S, 9, 1, t2, i2, b2);
        VkCopyDescriptorSet c[3];
        for (int i = 0; i < 3; i++)
            c[i] = (VkCopyDescriptorSet){VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, HS[i], i == 2, 900000, S[i], i == 2, 9, 1};
        vkUpdateDescriptorSets(dev, 0, NULL, 3, c);
    }
    VkPipeline pipe = make_pipe(pl);
    check(pipe != VK_NULL_HANDLE, "compute pipeline over the bindless sets", NULL);
    if (!pipe) return 1;
    const uint32_t w2[3] = {0x1002, 0x2002, 0x3002}, w5[3] = {0x1005, 0x2005, 0x3005}, w0[3] = {0, 0, 0};
    run_read(record(pipe, pl, S, 2), w2, "index 2 written into the shader-visible heap");
    run_read(record(pipe, pl, S, 5), w5, "index 5 copied from the CPU heap");
    run_read(record(pipe, pl, S, 70000), w5, "index 70,000 copied from the CPU heap");
    run_read(record(pipe, pl, S, 300000), w5, "index 300,000 copied from the CPU heap");
    if (r2.nullDescriptor) run_read(record(pipe, pl, S, 9), w0, "index 9: a never-written CPU descriptor copied (null)");

    /* a shader-visible heap made before its pipeline layout: written, bound, written after the bind */
    write3(VS, 7, 1, t5, i5, b5);
    plci.pSetLayouts = V;
    VkPipeline pipe2 = VK_NULL_HANDLE;
    if (!vkCreatePipelineLayout(dev, &plci, NULL, &pl2)) pipe2 = make_pipe(pl2);
    check(pipe2 != VK_NULL_HANDLE, "second pipeline (late heap)", NULL);
    if (!pipe2) return 1;
    VkCommandBuffer c7 = record(pipe2, pl2, VS, 7), c6 = record(pipe2, pl2, VS, 600000);
    write3(VS, 600000, 1, t2, i2, b2);
    run_read(c7, w5, "late heap index 7 (written before its bind)");
    run_read(c6, w2, "late heap index 600,000 (written after its bind)");

    /* SVSIZE (DESCGROW_SV): a shader-visible heap of vkd3d's five type sets, named by a pipeline layout before it is made */
    const char *svenv = getenv("DESCGROW_SV");
    if (svenv && *svenv && strcmp(svenv, "0")) {
        uint32_t div = !strcmp(svenv, "half") ? 2 : 1;
        const VkDescriptorType ty[5] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER};
        VkDescriptorSetLayout SL[5];
        int sok = 1;
        for (int k = 0; k < 5; k++) sok &= (SL[k] = make_sv_layout(ty[k])) != VK_NULL_HANDLE;
        VkPipelineLayoutCreateInfo svci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 5, SL, 0, NULL};
        VkPipelineLayout plsv = VK_NULL_HANDLE;
        sok = sok && !vkCreatePipelineLayout(dev, &svci, NULL, &plsv);
        VkDescriptorPoolSize sps[5];
        for (int k = 0; k < 5; k++) sps[k] = (VkDescriptorPoolSize){ty[k], SVN};
        VkDescriptorPoolCreateInfo spci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 5, 5, sps};
        VkDescriptorPool svp = VK_NULL_HANDLE;
        VkDescriptorSet SV[5];
        uint32_t svc[5] = {SVN, SVN, SVN, SVN, SVN};
        VkDescriptorSetVariableDescriptorCountAllocateInfo svi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO, NULL, 5, svc};
        VkDescriptorSetAllocateInfo sai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, &svi, VK_NULL_HANDLE, 5, SL};
        sok = sok && !vkCreateDescriptorPool(dev, &spci, NULL, &svp) && (sai.descriptorPool = svp) && !vkAllocateDescriptorSets(dev, &sai, SV);
        check(sok, "SV heap: five type sets of 400,000 from layouts a pipeline layout names", NULL);
        if (sok) {
            for (int k = 0; k < 5; k++) null_fill_n(SV[k], SVB, ty[k], SVN); /* zero-fill: not a reach */
            VkDescriptorImageInfo ti = {VK_NULL_HANDLE, t5, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo bi5 = {b5, 0, VK_WHOLE_SIZE};
            VkBufferView nv = VK_NULL_HANDLE;
            /* sampled image: one write at the end */
            VkWriteDescriptorSet w0 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, SV[0], SVB, 300000 / div - 1, 1, ty[0], &ti, NULL, NULL};
            vkUpdateDescriptorSets(dev, 1, &w0, 0, NULL);
            /* a copy from the CPU heap below it */
            VkCopyDescriptorSet c0 = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, HS[0], 0, 70000, SV[0], SVB, 1000, 1};
            vkUpdateDescriptorSets(dev, 0, NULL, 1, &c0);
            /* storage image: a copy from past the CPU set's size (its null rest: the slow path) */
            VkCopyDescriptorSet c1 = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, HS[1], 0, 900000, SV[1], SVB, 120000 / div - 1, 1};
            vkUpdateDescriptorSets(dev, 0, NULL, 1, &c1);
            /* storage buffer + sampled image in one call of several */
            VkWriteDescriptorSet w2[2] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, SV[2], SVB, 5000 / div - 1, 1, ty[2], NULL, &bi5, NULL},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, SV[0], SVB, 100, 1, ty[0], &ti, NULL, NULL},
            };
            vkUpdateDescriptorSets(dev, 2, w2, 0, NULL);
            /* storage texel buffer: one null write (not a zero-fill) */
            VkWriteDescriptorSet w4 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, SV[4], SVB, 70000 / div - 1, 1, ty[4], NULL, NULL, &nv};
            if (r2.nullDescriptor) vkUpdateDescriptorSets(dev, 1, &w4, 0, NULL);
            /* bound */
            VkCommandBuffer cbs;
            vkAllocateCommandBuffers(dev, &cai, &cbs);
            VkCommandBufferBeginInfo b0 = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, 0, NULL};
            vkBeginCommandBuffer(cbs, &b0);
            vkCmdBindDescriptorSets(cbs, VK_PIPELINE_BIND_POINT_COMPUTE, plsv, 0, 5, SV, 0, NULL);
            vkEndCommandBuffer(cbs);
            VkSubmitInfo ssi = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cbs, 0, NULL};
            VkResult sr = vkQueueSubmit(queue, 1, &ssi, VK_NULL_HANDLE);
            if (sr == VK_SUCCESS) sr = vkQueueWaitIdle(queue);
            check(sr == VK_SUCCESS, "SV heap written, copied into and bound", NULL);
        }
        printf("INFO SV ends %u %u %u 0 %u\n", 300000 / div, 120000 / div, 5000 / div, r2.nullDescriptor ? 70000 / div : 0);
    }

    /* another CPU heap freed with its pool while small */
    VkDescriptorPool hp2 = make_pool(0);
    VkDescriptorSet HS2[3];
    ok = hp2 && alloc_sets(hp2, H, HS2);
    if (ok) {
        null_fill3(HS2);
        write3(HS2, 3, 1, t5, i5, b5);
        vkDestroyDescriptorPool(dev, hp2, NULL);
    }
    check(ok, "a second CPU heap made, written and destroyed", NULL);

    vkDestroyDescriptorPool(dev, up, NULL);
    vkDestroyDescriptorPool(dev, hp, NULL);
    vkDestroyDescriptorPool(dev, vp, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    printf("%s: %d of %d checks passed\n", failures ? "FAILED" : "OK", checks - failures, checks);
    return failures ? 1 : 0;
}
