/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * inline_picture: two compute modules (the original and the inlined one) run on the host's own Vulkan driver (lavapipe: VK_DRIVER_FILES) with
 * four 4x4 textures of different texels bound as a sampler2D[4], and their SSBO outputs (8x8 vec4) compared bit for bit.
 *   inline_picture <a.spv> <b.spv> [dump]   (dump: the first module's 64 vec4 written there, for a run through the bridge to be compared with)
 * Prints "OK: ..." / "FAILED: ..." last; exit 0 / 1.
 */
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CK(x) do { VkResult r_ = (x); if (r_ < 0) { printf("FAILED: %s = %d (line %d)\n", #x, r_, __LINE__); exit(1); } } while (0)
static PFN_vkGetInstanceProcAddr gipa;
#define GD(name) PFN_##name name = (PFN_##name)gdpa(dev, #name)

static uint32_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *b = malloc((size_t)sz);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

int main(int argc, char **argv)
{
    if (argc < 3) return 1;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAILED: loader\n"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "inline_picture", 1, "x", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    CK(((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst));
    uint32_t n = 1;
    VkPhysicalDevice pd;
    VkResult er = ((PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices"))(inst, &n, &pd);
    if (er < 0 || !n) { printf("FAILED: no device\n"); return 1; }
    VkPhysicalDeviceProperties pp;
    ((PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties"))(pd, &pp);
    VkPhysicalDeviceMemoryProperties mp;
    ((PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties"))(pd, &mp);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    VkDevice dev;
    CK(((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))(pd, &dci, NULL, &dev));
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    GD(vkGetDeviceQueue); GD(vkCreateBuffer); GD(vkGetBufferMemoryRequirements); GD(vkAllocateMemory); GD(vkBindBufferMemory); GD(vkMapMemory);
    GD(vkCreateImage); GD(vkGetImageMemoryRequirements); GD(vkBindImageMemory); GD(vkCreateImageView); GD(vkCreateSampler);
    GD(vkCreateDescriptorSetLayout); GD(vkCreatePipelineLayout); GD(vkCreateShaderModule); GD(vkCreateComputePipelines);
    GD(vkCreateDescriptorPool); GD(vkAllocateDescriptorSets); GD(vkUpdateDescriptorSets); GD(vkCreateCommandPool);
    GD(vkAllocateCommandBuffers); GD(vkBeginCommandBuffer); GD(vkEndCommandBuffer); GD(vkCmdPipelineBarrier); GD(vkCmdCopyBufferToImage);
    GD(vkCmdBindPipeline); GD(vkCmdBindDescriptorSets); GD(vkCmdDispatch); GD(vkQueueSubmit); GD(vkQueueWaitIdle);
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);

#define MEMTYPE(bits, props, out) do { out = 99; for (uint32_t i_ = 0; i_ < mp.memoryTypeCount; i_++) if ((bits) & (1u << i_) && (mp.memoryTypes[i_].propertyFlags & (props)) == (props)) { out = i_; break; } } while (0)
    VkBuffer stage, outb;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4 * 64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    CK(vkCreateBuffer(dev, &bi, NULL, &stage));
    bi.size = 64 * 16;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    CK(vkCreateBuffer(dev, &bi, NULL, &outb));
    VkMemoryRequirements mr, mr2;
    vkGetBufferMemoryRequirements(dev, stage, &mr);
    vkGetBufferMemoryRequirements(dev, outb, &mr2);
    uint32_t mt, mt2;
    MEMTYPE(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, mt);
    MEMTYPE(mr2.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, mt2);
    VkDeviceMemory sm, om;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt};
    CK(vkAllocateMemory(dev, &ai, NULL, &sm));
    ai.allocationSize = mr2.size, ai.memoryTypeIndex = mt2;
    CK(vkAllocateMemory(dev, &ai, NULL, &om));
    CK(vkBindBufferMemory(dev, stage, sm, 0));
    CK(vkBindBufferMemory(dev, outb, om, 0));
    uint8_t *sp, *op;
    CK(vkMapMemory(dev, sm, 0, VK_WHOLE_SIZE, 0, (void **)&sp));
    CK(vkMapMemory(dev, om, 0, VK_WHOLE_SIZE, 0, (void **)&op));

    VkImage img[4];
    VkImageView view[4];
    VkSampler smp;
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, NULL, 0, VK_FILTER_NEAREST, VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST,
                               VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               0, VK_FALSE, 1, VK_FALSE, VK_COMPARE_OP_NEVER, 0, 0, VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_FALSE};
    CK(vkCreateSampler(dev, &sci, NULL, &smp));
    VkDeviceMemory imem[4];
    for (int i = 0; i < 4; i++) {
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {4, 4, 1}, 1, 1,
                                VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        CK(vkCreateImage(dev, &ii, NULL, &img[i]));
        VkMemoryRequirements ir;
        vkGetImageMemoryRequirements(dev, img[i], &ir);
        uint32_t it;
        MEMTYPE(ir.memoryTypeBits, 0, it);
        VkMemoryAllocateInfo ia = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, ir.size, it};
        CK(vkAllocateMemory(dev, &ia, NULL, &imem[i]));
        CK(vkBindImageMemory(dev, img[i], imem[i], 0));
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img[i], VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                    {0, 0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        CK(vkCreateImageView(dev, &vi, NULL, &view[i]));
    }
    VkDescriptorSetLayoutBinding bnd[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                           {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, bnd};
    VkDescriptorSetLayout dsl;
    CK(vkCreateDescriptorSetLayout(dev, &dli, NULL, &dsl));
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 0, NULL};
    VkPipelineLayout pl;
    CK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 2, ps};
    VkDescriptorPool dp;
    CK(vkCreateDescriptorPool(dev, &dpi, NULL, &dp));
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl};
    VkDescriptorSet ds;
    CK(vkAllocateDescriptorSets(dev, &dai, &ds));
    VkDescriptorImageInfo dii[4];
    for (int i = 0; i < 4; i++) dii[i] = (VkDescriptorImageInfo){smp, view[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo dbi = {outb, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wr[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 0, 0, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, dii, NULL, NULL},
                                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi, NULL}};
    vkUpdateDescriptorSets(dev, 2, wr, 0, NULL);
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool cp;
    CK(vkCreateCommandPool(dev, &cpi, NULL, &cp));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    CK(vkAllocateCommandBuffers(dev, &cai, &cb));
    VkCommandBufferBeginInfo bgi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    /* textures: each texel different, no two images alike (upload one at a time through the staging buffer) */
    for (int i = 0; i < 4; i++) {
        for (int t = 0; t < 16; t++)
            for (int c = 0; c < 4; c++) sp[t * 4 + c] = (uint8_t)((t * 37 + c * 91 + i * 53 + (c == 3 ? 128 : 0)) * 7 % 251);
        CK(vkBeginCommandBuffer(cb, &bgi));
        VkImageMemoryBarrier b1 = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, img[i], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
        VkBufferImageCopy bc = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {4, 4, 1}};
        vkCmdCopyBufferToImage(cb, stage, img[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
        VkImageMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b2);
        CK(vkEndCommandBuffer(cb));
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        CK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE));
        CK(vkQueueWaitIdle(q));
    }
    float res[2][64 * 4];
    for (int k = 0; k < 2; k++) {
        size_t sz;
        uint32_t *code = slurp(argv[1 + k], &sz);
        if (!code) { printf("FAILED: cannot read %s\n", argv[1 + k]); return 1; }
        VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sz, code};
        VkShaderModule sm2;
        CK(vkCreateShaderModule(dev, &smi, NULL, &sm2));
        VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm2, "main", NULL}, pl, VK_NULL_HANDLE, 0};
        VkPipeline pipe;
        CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe));
        memset(op, 0xAB, 64 * 16);
        CK(vkBeginCommandBuffer(cb, &bgi));
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
        vkCmdDispatch(cb, 1, 1, 1);
        CK(vkEndCommandBuffer(cb));
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        CK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE));
        CK(vkQueueWaitIdle(q));
        memcpy(res[k], op, 64 * 16);
        free(code);
    }
    if (argc > 3) {
        FILE *df = fopen(argv[3], "wb");
        if (df) fwrite(res[0], 1, sizeof(res[0]), df), fclose(df);
    }
    int diff = 0, nz = 0, distinct = 0;
    for (int i = 0; i < 64 * 4; i++) {
        if (memcmp(&res[0][i], &res[1][i], 4)) diff++;
        if (res[0][i] != 0.0f) nz++;
        if (i && res[0][i] != res[0][i - 1]) distinct++;
    }
    printf("%s (%s): %d of 256 floats differ, %d non-zero, %d changes along the picture\n", pp.deviceName, diff ? "FAIL" : "same", diff, nz, distinct);
    if (diff || nz < 128 || distinct < 64) { printf("FAILED: the pictures differ or the original drew nothing\n"); return 1; }
    printf("OK: the inlined module draws the same picture as the original (256 floats, bit for bit)\n");
    return 0;
}
