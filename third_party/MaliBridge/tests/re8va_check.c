/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * re8va_check: one compute dispatch (one invocation) that writes through raw device addresses taken from push
 * constants, as vkd3d-proton's root UAVs are (tests/lowva/lowva.comp): a store and an atomic through "good" (a
 * real buffer), the atomic's result into a plain storage buffer, and a store through "bad".
 *   re8va_check good    bad = good + 64 (a real address: safe on any driver)
 *   re8va_check near    bad = 0x4280 (an address no buffer has: a GPU fault on Mali, a crash of the process on
 *                       lavapipe; host/re8va_test.sh runs it on lavapipe ONLY)
 *   re8va_check unbound probe B's cases, spec-INVALID (lavapipe ONLY): a storage image's view made before its memory
 *                       is bound; a storage-buffer descriptor written for a buffer with no memory; the image's memory
 *                       freed while its view lives. Prints "UNBOUND done" and "OK" (no dispatch)
 *   re8va_check <good|near> <ms>   waits <ms> after the dispatch, before the device goes (the periodic line)
 * Prints "RESULT v0=<good[0]> v1=<good[1]> r=<atomic result> bad0=<good[16]>" and "OK" last.
 * Sentinels before the dispatch: good[0] = 7, good[1] = 1000, good[16] = 9, out = 0xdead; value = 42.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const uint32_t comp_spv[] = {
#include "lowva_comp.inc"
};

int main(int argc, char **argv)
{
    int near = argc > 1 && !strcmp(argv[1], "near");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL: no libvulkan.so.1\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    VkInstance inst = VK_NULL_HANDLE;
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "re8va_check", 1, NULL, 0, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkGetPhysicalDeviceFeatures2);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAIL: no physical device\n");
        return 1;
    }
    VkPhysicalDeviceVulkan12Features h12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 h = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &h12};
    vkGetPhysicalDeviceFeatures2(pd, &h);
    if (!h12.bufferDeviceAddress) {
        printf("SKIP: no bufferDeviceAddress\n");
        return 0;
    }
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.bufferDeviceAddress = VK_TRUE;
    VkPhysicalDeviceFeatures feat = {0};
    feat.shaderInt64 = h.features.shaderInt64; /* the probe adds Int64 to a module only where the device has it */
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12, 0, 1, &qci};
    dci.pEnabledFeatures = &feat;
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAIL: device\n");
        return 1;
    }
#define GD(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkDestroyDevice); GD(vkGetDeviceQueue); GD(vkCreateShaderModule); GD(vkDestroyShaderModule);
    GD(vkCreateDescriptorSetLayout); GD(vkDestroyDescriptorSetLayout); GD(vkCreatePipelineLayout); GD(vkDestroyPipelineLayout);
    GD(vkCreateComputePipelines); GD(vkDestroyPipeline); GD(vkCreateBuffer); GD(vkDestroyBuffer); GD(vkGetBufferMemoryRequirements);
    GD(vkAllocateMemory); GD(vkFreeMemory); GD(vkBindBufferMemory); GD(vkMapMemory); GD(vkCreateDescriptorPool);
    GD(vkDestroyDescriptorPool); GD(vkAllocateDescriptorSets); GD(vkUpdateDescriptorSets); GD(vkCreateCommandPool);
    GD(vkDestroyCommandPool); GD(vkAllocateCommandBuffers); GD(vkBeginCommandBuffer); GD(vkEndCommandBuffer);
    GD(vkCmdBindPipeline); GD(vkCmdBindDescriptorSets); GD(vkCmdPushConstants); GD(vkCmdDispatch); GD(vkQueueSubmit);
    GD(vkQueueWaitIdle); GD(vkGetBufferDeviceAddress); GD(vkInvalidateMappedMemoryRanges);
    GD(vkCreateImage); GD(vkDestroyImage); GD(vkGetImageMemoryRequirements); GD(vkBindImageMemory); GD(vkCreateImageView);
    GD(vkDestroyImageView);
    if (argc > 1 && !strcmp(argv[1], "unbound")) {
        VkPhysicalDeviceMemoryProperties ump;
        vkGetPhysicalDeviceMemoryProperties(pd, &ump);
        VkImageCreateInfo ici2 = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {8, 8, 1}, 1, 1,
                                  VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VkImage img;
        if (vkCreateImage(dev, &ici2, NULL, &img)) {
            printf("FAIL: image\n");
            return 1;
        }
        /* the view first, the memory after: what the probe names */
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                     {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkImageView iv;
        if (vkCreateImageView(dev, &vci, NULL, &iv)) {
            printf("FAIL: view\n");
            return 1;
        }
        VkMemoryRequirements ir;
        vkGetImageMemoryRequirements(dev, img, &ir);
        uint32_t it = 0;
        while (it < ump.memoryTypeCount && !(ir.memoryTypeBits & (1u << it))) it++;
        VkMemoryAllocateInfo iai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, ir.size, it};
        VkDeviceMemory imem;
        if (vkAllocateMemory(dev, &iai, NULL, &imem) || vkBindImageMemory(dev, img, imem, 0)) {
            printf("FAIL: image memory\n");
            return 1;
        }
        /* a storage-buffer descriptor of a buffer with no memory */
        VkBufferCreateInfo ubci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer ub;
        VkDescriptorSetLayoutBinding ub0 = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo udci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &ub0};
        VkDescriptorSetLayout udsl;
        VkDescriptorPoolSize ups = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
        VkDescriptorPoolCreateInfo udpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ups};
        VkDescriptorPool udp;
        VkDescriptorSet uds;
        VkDescriptorSetAllocateInfo udsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 1, &udsl};
        if (vkCreateBuffer(dev, &ubci, NULL, &ub) || vkCreateDescriptorSetLayout(dev, &udci, NULL, &udsl) ||
            vkCreateDescriptorPool(dev, &udpci, NULL, &udp) || (udsai.descriptorPool = udp, vkAllocateDescriptorSets(dev, &udsai, &uds))) {
            printf("FAIL: buffer or set\n");
            return 1;
        }
        VkDescriptorBufferInfo udbi = {ub, 0, 256};
        VkWriteDescriptorSet uw = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, uds, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &udbi};
        vkUpdateDescriptorSets(dev, 1, &uw, 0, NULL);
        /* the image's memory freed under its live view */
        vkFreeMemory(dev, imem, NULL);
        vkDestroyImageView(dev, iv, NULL);
        vkDestroyImage(dev, img, NULL);
        vkDestroyDescriptorPool(dev, udp, NULL);
        vkDestroyDescriptorSetLayout(dev, udsl, NULL);
        vkDestroyBuffer(dev, ub, NULL);
        vkDestroyDevice(dev, NULL);
        printf("UNBOUND done\nOK\n");
        return 0;
    }

    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 256,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buf;
    if (vkCreateBuffer(dev, &bci, NULL, &buf)) {
        printf("FAIL: buffer\n");
        return 1;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                                                    (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            type = i;
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, req.size, type};
    VkDeviceMemory mem;
    uint32_t *p = NULL;
    if (type == UINT32_MAX || vkAllocateMemory(dev, &mai, NULL, &mem) || vkBindBufferMemory(dev, buf, mem, 0) ||
        vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p)) {
        printf("FAIL: memory\n");
        return 1;
    }
    memset(p, 0, 256);
    p[0] = 7, p[1] = 1000, p[16] = 9, p[32] = 0xdead;
    VkBufferDeviceAddressInfo dai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf};
    VkDeviceAddress good = vkGetBufferDeviceAddress(dev, &dai);
    struct {
        uint64_t good, bad;
        uint32_t value;
    } pc = {good, near ? 0x4280ull : good + 64, 42};

    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(comp_spv), comp_spv};
    VkShaderModule sm;
    VkDescriptorSetLayoutBinding b0 = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b0};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 24};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
    VkPipelineLayout pl;
    if (vkCreateShaderModule(dev, &smci, NULL, &sm) || vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl) ||
        vkCreatePipelineLayout(dev, &plci, NULL, &pl)) {
        printf("FAIL: module or layouts\n");
        return 1;
    }
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main"},
                                        pl};
    VkPipeline pipe;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe)) {
        printf("FAIL: pipeline\n");
        return 1;
    }
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    VkDescriptorSet ds;
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 1, &dsl};
    if (vkCreateDescriptorPool(dev, &dpci, NULL, &dp) || (dsai.descriptorPool = dp, vkAllocateDescriptorSets(dev, &dsai, &ds))) {
        printf("FAIL: descriptors\n");
        return 1;
    }
    VkDescriptorBufferInfo dbi = {buf, 0, 256};
    VkWriteDescriptorSet wds = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi};
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool cp;
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (vkCreateCommandPool(dev, &cpi, NULL, &cp) || (cbai.commandPool = cp, vkAllocateCommandBuffers(dev, &cbai, &cb))) {
        printf("FAIL: command buffer\n");
        return 1;
    }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 20, &pc);
    vkCmdDispatch(cb, 1, 1, 1);
    vkEndCommandBuffer(cb);
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
    VkResult r = vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    if (!r) r = vkQueueWaitIdle(q);
    if (r) {
        printf("FAIL: submit or wait %d\n", r);
        return 1;
    }
    VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, mem, 0, VK_WHOLE_SIZE};
    vkInvalidateMappedMemoryRanges(dev, 1, &mr);
    printf("RESULT v0=%u v1=%u r=%u bad0=%u\n", p[0], p[1], p[32], p[16]);
    fflush(stdout);
    if (argc > 2) {
        long ms = atol(argv[2]);
        struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    }
    vkDestroyCommandPool(dev, cp, NULL);
    vkDestroyDescriptorPool(dev, dp, NULL);
    vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroyShaderModule(dev, sm, NULL);
    vkDestroyBuffer(dev, buf, NULL);
    vkFreeMemory(dev, mem, NULL);
    vkDestroyDevice(dev, NULL);
    printf("OK\n");
    return 0;
}
