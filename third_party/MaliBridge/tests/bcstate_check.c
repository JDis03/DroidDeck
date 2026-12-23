/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * bcstate_check: the app's compute state across a BC upload the bridge converts (server_emu_bcn.c records its own
 * dispatch, set 0 and push constants into the app's command buffer, then vkb_emu_restore_compute puts the app's back).
 * One command buffer: the app binds its compute pipeline (tests/shaders/smoke.comp: dst[i] = src[i] * mul + add), its
 * set 0 (src = 1..256, dst = a zeroed buffer) and push constants {mul 3, add 0xC0DE}, then uploads a 64x64 BC1 image
 * (vkCmdCopyBufferToImage) and dispatches. Every dst[i] must be (i + 1) * 3 + 0xC0DE: the dispatch ran with the app's
 * set and push constants, not the converter's.
 *   bcstate_check v1   binds with vkCmdBindDescriptorSets / vkCmdPushConstants
 *   bcstate_check v2   binds with vkCmdBindDescriptorSets2 / vkCmdPushConstants2 (VK_KHR_maintenance6), as DXVK 3.x
 *                      does on its legacy path (dxvk_cmdlist.h)
 *   add "image" to upload into a plain RGBA8 image instead (nothing converted: the control)
 * Prints "RESULT good=<words right>/256 first_bad=<i>:<value>" then "OK" or "FAIL".
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "smoke_spv.h"

static uint32_t mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

int main(int argc, char **argv)
{
    int v2 = 0, plain = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "v2")) v2 = 1;
        if (!strcmp(argv[i], "image")) plain = 1;
    }
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL: no libvulkan.so.1\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    VkInstance inst = VK_NULL_HANDLE;
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "bcstate_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkEnumerateDeviceExtensionProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAIL: no physical device\n");
        return 1;
    }
    if (v2) {
        uint32_t ne = 0;
        vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
        VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof(*ep));
        vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
        int has = 0;
        for (uint32_t i = 0; i < ne; i++) has |= !strcmp(ep[i].extensionName, "VK_KHR_maintenance6");
        free(ep);
        if (!has) {
            printf("SKIP: no VK_KHR_maintenance6\nOK\n");
            return 0;
        }
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    const char *ext = "VK_KHR_maintenance6";
    VkPhysicalDeviceMaintenance6Features m6 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES, NULL, VK_TRUE};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, v2 ? &m6 : NULL, 0, 1, &qci, 0, NULL, v2 ? 1u : 0u, v2 ? &ext : NULL};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAIL: device\n");
        return 1;
    }
#define GD(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkGetDeviceQueue); GD(vkCreateBuffer); GD(vkGetBufferMemoryRequirements); GD(vkAllocateMemory); GD(vkBindBufferMemory);
    GD(vkMapMemory); GD(vkCreateImage); GD(vkGetImageMemoryRequirements); GD(vkBindImageMemory); GD(vkCreateShaderModule);
    GD(vkCreateDescriptorSetLayout); GD(vkCreatePipelineLayout); GD(vkCreateComputePipelines); GD(vkCreateDescriptorPool);
    GD(vkAllocateDescriptorSets); GD(vkUpdateDescriptorSets); GD(vkCreateCommandPool); GD(vkAllocateCommandBuffers);
    GD(vkBeginCommandBuffer); GD(vkEndCommandBuffer); GD(vkCmdBindPipeline); GD(vkCmdBindDescriptorSets); GD(vkCmdPushConstants);
    GD(vkCmdPipelineBarrier); GD(vkCmdCopyBufferToImage); GD(vkCmdDispatch); GD(vkQueueSubmit); GD(vkQueueWaitIdle);
    GD(vkDestroyDevice);
    PFN_vkCmdBindDescriptorSets2KHR bind2 = (PFN_vkCmdBindDescriptorSets2KHR)vkGetDeviceProcAddr(dev, "vkCmdBindDescriptorSets2KHR");
    PFN_vkCmdPushConstants2KHR push2 = (PFN_vkCmdPushConstants2KHR)vkGetDeviceProcAddr(dev, "vkCmdPushConstants2KHR");
    if (v2 && (!bind2 || !push2)) {
        printf("FAIL: no vkCmdBindDescriptorSets2KHR / vkCmdPushConstants2KHR\n");
        return 1;
    }
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);

    /* host-visible buffers: src (1..256), dst (zeroed), the BC upload's source */
    enum { N = 256 };
    VkBuffer buf[3];
    void *map[3];
    VkDeviceSize sizes[3] = {N * 4, N * 4, 64 * 64 / 2 * 8};
    VkBufferUsageFlags use[3] = {VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    for (int i = 0; i < 3; i++) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, sizes[i], use[i], VK_SHARING_MODE_EXCLUSIVE};
        VkMemoryRequirements mr;
        VkDeviceMemory m;
        if (vkCreateBuffer(dev, &bci, NULL, &buf[i])) return printf("FAIL: buffer\n"), 1;
        vkGetBufferMemoryRequirements(dev, buf[i], &mr);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                    mem_type(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        if (vkAllocateMemory(dev, &mai, NULL, &m) || vkBindBufferMemory(dev, buf[i], m, 0) || vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, &map[i]))
            return printf("FAIL: buffer memory\n"), 1;
    }
    for (uint32_t i = 0; i < N; i++) ((uint32_t *)map[0])[i] = i + 1;
    memset(map[1], 0, N * 4);
    /* BC1 blocks: endpoints red / blue, all indices 0 (a solid red the converter must decode) */
    uint8_t *bc = map[2];
    for (uint32_t i = 0; i < 64 * 64 / 16; i++) {
        uint8_t blk[8] = {0x00, 0xf8, 0x1f, 0x00, 0, 0, 0, 0};
        memcpy(bc + i * 8, blk, 8);
    }

    VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D,
                              plain ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_BC1_RGBA_UNORM_BLOCK, {64, 64, 1}, 1, 1,
                              VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    VkMemoryRequirements imr;
    VkDeviceMemory imem;
    if (vkCreateImage(dev, &imci, NULL, &img)) return printf("FAIL: image\n"), 1;
    vkGetImageMemoryRequirements(dev, img, &imr);
    VkMemoryAllocateInfo imai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, imr.size, mem_type(&mp, imr.memoryTypeBits, 0)};
    if (vkAllocateMemory(dev, &imai, NULL, &imem) || vkBindImageMemory(dev, img, imem, 0)) return printf("FAIL: image memory\n"), 1;

    /* the app's pipeline: smoke.comp, set 0 = {src, dst}, push {mul, add} */
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pr};
    VkPipelineLayout layout;
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_smoke_comp), spv_smoke_comp};
    VkShaderModule sm;
    if (vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl) || vkCreatePipelineLayout(dev, &plci, NULL, &layout) ||
        vkCreateShaderModule(dev, &smci, NULL, &sm))
        return printf("FAIL: layout\n"), 1;
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL},
                                        layout, VK_NULL_HANDLE, 0};
    VkPipeline pipe;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe)) return printf("FAIL: pipeline\n"), 1;
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dpool;
    VkDescriptorSet set;
    if (vkCreateDescriptorPool(dev, &dpci, NULL, &dpool)) return printf("FAIL: pool\n"), 1;
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1, &dsl};
    if (vkAllocateDescriptorSets(dev, &dai, &set)) return printf("FAIL: set\n"), 1;
    VkDescriptorBufferInfo bi[2] = {{buf[0], 0, VK_WHOLE_SIZE}, {buf[1], 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet wr[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL}};
    vkUpdateDescriptorSets(dev, 2, wr, 0, NULL);

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool cpool;
    VkCommandBuffer cb;
    if (vkCreateCommandPool(dev, &cpi, NULL, &cpool)) return printf("FAIL: command pool\n"), 1;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (vkAllocateCommandBuffers(dev, &cai, &cb)) return printf("FAIL: command buffer\n"), 1;
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &cbi);
    uint32_t pc[2] = {3, 0xC0DE};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    if (v2) {
        VkBindDescriptorSetsInfoKHR bdi = {VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO_KHR, NULL, VK_SHADER_STAGE_COMPUTE_BIT, layout, 0, 1, &set, 0, NULL};
        VkPushConstantsInfoKHR pci = {VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO_KHR, NULL, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc};
        bind2(cb, &bdi);
        push2(cb, &pci);
    } else {
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
    }
    VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                               {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    VkBufferImageCopy cr = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {64, 64, 1}};
    vkCmdCopyBufferToImage(cb, buf[2], img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cr);
    vkCmdDispatch(cb, N / 64, 1, 1);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    if (vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) || vkQueueWaitIdle(q)) return printf("FAIL: submit\n"), 1;
    const uint32_t *d = map[1];
    int good = 0, first = -1;
    for (uint32_t i = 0; i < N; i++) {
        if (d[i] == (i + 1) * 3 + 0xC0DE) good++;
        else if (first < 0) first = (int)i;
    }
    printf("RESULT good=%d/%d first_bad=%d:%u (%s binds, %s upload)\n", good, N, first, first < 0 ? 0 : d[first], v2 ? "2-form" : "1.0",
           plain ? "RGBA8" : "BC1");
    vkDestroyDevice(dev, NULL);
    printf(good == N ? "OK\n" : "FAIL\n");
    return good == N ? 0 : 1;
}
