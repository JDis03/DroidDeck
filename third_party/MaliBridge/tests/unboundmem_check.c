/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * unboundmem_check: the two cases VKBRIDGE_UNBOUNDMEM guards (server_unboundmem.c), driven through the bridge.
 *   unboundmem_check bound      an 8x8 R32UI storage image bound, then viewed (the valid order); a compute dispatch
 *                             stores 1000 + index into every texel, the image is copied to a host buffer and read back
 *   unboundmem_check viewfirst  the same with the view made BEFORE the image's memory is bound (spec-INVALID; on Mali
 *                             the view's base address is 0, so the stores fault near address 0; lavapipe ONLY)
 *   unboundmem_check freelate   a long dispatch writing a storage buffer is submitted, and the buffer is destroyed and
 *                             its memory freed before the queue is waited on (spec-INVALID: memory in use; lavapipe ONLY)
 * Prints "RESULT good=<texels right>/64" (bound, viewfirst) or "FREELATE done" (freelate), then "OK".
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t store_spv[] = {
#include "unboundmem_store_comp.inc"
};
static const uint32_t busy_spv[] = {
#include "unboundmem_busy_comp.inc"
};

static uint32_t mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "bound";
    int viewfirst = !strcmp(mode, "viewfirst"), freelate = !strcmp(mode, "freelate");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL: no libvulkan.so.1\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    VkInstance inst = VK_NULL_HANDLE;
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "unboundmem_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAIL: no physical device\n");
        return 1;
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci};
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
    GD(vkQueueWaitIdle); GD(vkInvalidateMappedMemoryRanges); GD(vkCmdPipelineBarrier); GD(vkCmdCopyImageToBuffer);
    GD(vkCreateImage); GD(vkDestroyImage); GD(vkGetImageMemoryRequirements); GD(vkBindImageMemory); GD(vkCreateImageView);
    GD(vkDestroyImageView);
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);

    const uint32_t *code = freelate ? busy_spv : store_spv;
    size_t code_size = freelate ? sizeof(busy_spv) : sizeof(store_spv);
    VkDescriptorType dty = freelate ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, code_size, code};
    VkShaderModule sm;
    VkDescriptorSetLayoutBinding b0 = {0, dty, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b0};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, freelate ? 1u : 0u, &pcr};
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
    VkDescriptorPoolSize ps = {dty, 1};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    VkDescriptorSet ds;
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 1, &dsl};
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool cp;
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (vkCreateDescriptorPool(dev, &dpci, NULL, &dp) || (dsai.descriptorPool = dp, vkAllocateDescriptorSets(dev, &dsai, &ds)) ||
        vkCreateCommandPool(dev, &cpi, NULL, &cp) || (cbai.commandPool = cp, vkAllocateCommandBuffers(dev, &cbai, &cb))) {
        printf("FAIL: descriptors or command buffer\n");
        return 1;
    }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};

    if (freelate) {
        const VkDeviceSize size = 64 * 1024 * 4;
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer buf;
        VkMemoryRequirements req;
        VkDeviceMemory mem;
        if (vkCreateBuffer(dev, &bci, NULL, &buf)) {
            printf("FAIL: buffer\n");
            return 1;
        }
        vkGetBufferMemoryRequirements(dev, buf, &req);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, mem_type(&mp, req.memoryTypeBits, 0)};
        if (vkAllocateMemory(dev, &mai, NULL, &mem) || vkBindBufferMemory(dev, buf, mem, 0)) {
            printf("FAIL: buffer memory\n");
            return 1;
        }
        VkDescriptorBufferInfo dbi = {buf, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 0, 0, 1, dty, NULL, &dbi};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
        uint32_t loops = argc > 2 ? (uint32_t)atoi(argv[2]) : 20000;
        vkBeginCommandBuffer(cb, &bi);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
        vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &loops);
        vkCmdDispatch(cb, 1024, 1, 1);
        vkEndCommandBuffer(cb);
        if (vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE)) {
            printf("FAIL: submit\n");
            return 1;
        }
        /* the app's mistake: its buffer and memory go while the GPU still writes them */
        vkDestroyBuffer(dev, buf, NULL);
        vkFreeMemory(dev, mem, NULL);
        VkResult r = vkQueueWaitIdle(q);
        /* a second, valid round on the same queue: memory held earlier goes once its work is done */
        VkResult r2 = vkQueueSubmit(q, 0, NULL, VK_NULL_HANDLE);
        if (!r2) r2 = vkQueueWaitIdle(q);
        printf("FREELATE done wait=%d again=%d\n", r, r2);
    } else {
        VkImageCreateInfo ici2 = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R32_UINT, {8, 8, 1}, 1, 1,
                                  VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                  VK_SHARING_MODE_EXCLUSIVE};
        VkImage img;
        VkImageView iv = VK_NULL_HANDLE;
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, VK_NULL_HANDLE, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32_UINT,
                                     {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImage(dev, &ici2, NULL, &img)) {
            printf("FAIL: image\n");
            return 1;
        }
        vci.image = img;
        if (viewfirst && vkCreateImageView(dev, &vci, NULL, &iv)) { /* the view first, the memory after */
            printf("FAIL: view\n");
            return 1;
        }
        VkMemoryRequirements ir;
        vkGetImageMemoryRequirements(dev, img, &ir);
        VkMemoryAllocateInfo iai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, ir.size, mem_type(&mp, ir.memoryTypeBits, 0)};
        VkDeviceMemory imem;
        if (vkAllocateMemory(dev, &iai, NULL, &imem) || vkBindImageMemory(dev, img, imem, 0)) {
            printf("FAIL: image memory\n");
            return 1;
        }
        if (!viewfirst && vkCreateImageView(dev, &vci, NULL, &iv)) {
            printf("FAIL: view\n");
            return 1;
        }
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 256, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer rb;
        VkMemoryRequirements rr;
        VkDeviceMemory rmem;
        uint32_t *p = NULL;
        if (vkCreateBuffer(dev, &bci, NULL, &rb)) {
            printf("FAIL: readback buffer\n");
            return 1;
        }
        vkGetBufferMemoryRequirements(dev, rb, &rr);
        VkMemoryAllocateInfo rai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rr.size,
                                    mem_type(&mp, rr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        if (rai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &rai, NULL, &rmem) || vkBindBufferMemory(dev, rb, rmem, 0) ||
            vkMapMemory(dev, rmem, 0, VK_WHOLE_SIZE, 0, (void **)&p)) {
            printf("FAIL: readback memory\n");
            return 1;
        }
        memset(p, 0, 256);
        VkDescriptorImageInfo dii = {VK_NULL_HANDLE, iv, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 0, 0, 1, dty, &dii};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
        vkBeginCommandBuffer(cb, &bi);
        VkImageMemoryBarrier to_general = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                           VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                           {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &to_general);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
        vkCmdDispatch(cb, 1, 1, 1);
        VkImageMemoryBarrier to_copy = to_general;
        to_copy.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        to_copy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        to_copy.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        to_copy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_copy);
        VkBufferImageCopy region = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {8, 8, 1}};
        vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &region);
        VkMemoryBarrier to_host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0, NULL);
        vkEndCommandBuffer(cb);
        VkResult r = vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
        if (!r) r = vkQueueWaitIdle(q);
        if (r) {
            printf("FAIL: submit or wait %d\n", r);
            return 1;
        }
        VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, rmem, 0, VK_WHOLE_SIZE};
        vkInvalidateMappedMemoryRanges(dev, 1, &mr);
        int good = 0;
        for (uint32_t i = 0; i < 64; i++) good += p[i] == 1000 + i;
        printf("RESULT good=%d/64 first=%u\n", good, p[0]);
        vkDestroyImageView(dev, iv, NULL);
        vkDestroyImage(dev, img, NULL);
        vkFreeMemory(dev, imem, NULL);
        vkDestroyBuffer(dev, rb, NULL);
        vkFreeMemory(dev, rmem, NULL);
    }
    fflush(stdout);
    vkDestroyCommandPool(dev, cp, NULL);
    vkDestroyDescriptorPool(dev, dp, NULL);
    vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroyShaderModule(dev, sm, NULL);
    vkDestroyDevice(dev, NULL);
    printf("OK\n");
    return 0;
}
