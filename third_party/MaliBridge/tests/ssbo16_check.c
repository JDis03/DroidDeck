/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * ssbo16_check: storage buffers bound at offsets the driver's minStorageBufferOffsetAlignment may not
 * allow, the way DXVK binds raw and structured buffers once the limit says 16 (VKBRIDGE_SSBO_ALIGN,
 * server_ssbo.c; host/ssbo16_test.sh). Prints:
 *   limit: p1=<vkGetPhysicalDeviceProperties> p2=<vkGetPhysicalDeviceProperties2>
 * then, for an offset given as the first argument (default 16; the bytes past a 256-byte boundary),
 * one compute dispatch per way a storage buffer reaches the driver - a descriptor set write ("set"),
 * an update template ("tmpl"), a push descriptor ("push", where VK_KHR_push_descriptor is offered)
 * and a dynamic offset ("dyn") - each reading 16 words at 256 + offset of a patterned buffer and
 * writing them (xor a key) at <1024 * k> + offset of another, plus an atomic add of the read range's
 * length after them:
 *   data: set ok tmpl ok push ok dyn ok
 * A word wrong, written outside the range, or a wrong length prints "BAD" and the words.
 * Last line OK: ... or FAILED: ...; exit status 0 on OK.
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t comp_spv[] = {
#include "ssbo16_comp.inc"
};

#define WORDS 16u
#define KEY 0x5a5a0000u
#define FILL 0x55555555u
#define SRC_BASE 256u
#define BUF_BYTES 8192u

static uint32_t pattern(uint32_t word) { return 0xa5000000u | word; }

int main(int argc, char **argv)
{
    uint32_t off = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 16u;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return printf("FAILED: no libvulkan.so.1\n"), 1;
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define GI(name) PFN_##name name = (PFN_##name)gipa(inst, #name)
    GI(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "ssbo16_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app};
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) return printf("FAILED: vkCreateInstance\n"), 1;
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceProperties);
    GI(vkGetPhysicalDeviceProperties2);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkEnumerateDeviceExtensionProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n || !pd) return printf("FAILED: no GPU\n"), 1;
    VkPhysicalDeviceProperties p1;
    vkGetPhysicalDeviceProperties(pd, &p1);
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    vkGetPhysicalDeviceProperties2(pd, &p2);
    printf("limit: p1=%u p2=%u\n", (unsigned)p1.limits.minStorageBufferOffsetAlignment,
           (unsigned)p2.properties.limits.minStorageBufferOffsetAlignment);
    fflush(stdout);

    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ext = calloc(ne + 1, sizeof(*ext));
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ext);
    int push = 0;
    for (uint32_t i = 0; i < ne; i++) push |= !strcmp(ext[i].extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    free(ext);
    float prio = 1;
    VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    const char *exts[] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &q, 0, NULL, push ? 1u : 0u, exts};
    VkDevice dev = VK_NULL_HANDLE;
    if (vkCreateDevice(pd, &dci, NULL, &dev) != VK_SUCCESS) return printf("FAILED: vkCreateDevice\n"), 1;
#define GD(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    GD(vkGetDeviceQueue);
    GD(vkCreateBuffer);
    GD(vkGetBufferMemoryRequirements);
    GD(vkAllocateMemory);
    GD(vkBindBufferMemory);
    GD(vkMapMemory);
    GD(vkCreateShaderModule);
    GD(vkCreateDescriptorSetLayout);
    GD(vkCreatePipelineLayout);
    GD(vkCreateComputePipelines);
    GD(vkCreateDescriptorPool);
    GD(vkAllocateDescriptorSets);
    GD(vkUpdateDescriptorSets);
    GD(vkCreateDescriptorUpdateTemplate);
    GD(vkUpdateDescriptorSetWithTemplate);
    GD(vkCreateCommandPool);
    GD(vkAllocateCommandBuffers);
    GD(vkBeginCommandBuffer);
    GD(vkEndCommandBuffer);
    GD(vkCmdBindPipeline);
    GD(vkCmdBindDescriptorSets);
    GD(vkCmdPushConstants);
    GD(vkCmdDispatch);
    GD(vkCmdPipelineBarrier);
    GD(vkQueueSubmit);
    GD(vkQueueWaitIdle);
    GD(vkDestroyDevice);
    PFN_vkCmdPushDescriptorSetKHR vkCmdPushDescriptorSetKHR =
        push ? (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR") : NULL;
    if (!vkCmdPushDescriptorSetKHR) push = 0;
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    /* two host-visible coherent buffers: src patterned, dst filled */
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkBuffer b[2];
    uint32_t *map[2];
    for (int i = 0; i < 2; i++) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, BUF_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                  VK_SHARING_MODE_EXCLUSIVE};
        if (vkCreateBuffer(dev, &bci, NULL, &b[i]) != VK_SUCCESS) return printf("FAILED: vkCreateBuffer\n"), 1;
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, b[i], &mr);
        uint32_t t = 0;
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        while (t < mp.memoryTypeCount && (!(mr.memoryTypeBits & (1u << t)) || (mp.memoryTypes[t].propertyFlags & want) != want)) t++;
        if (t == mp.memoryTypeCount) return printf("FAILED: no host-visible coherent memory\n"), 1;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
        VkDeviceMemory m;
        if (vkAllocateMemory(dev, &ai, NULL, &m) != VK_SUCCESS || vkBindBufferMemory(dev, b[i], m, 0) != VK_SUCCESS ||
            vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&map[i]) != VK_SUCCESS)
            return printf("FAILED: buffer memory\n"), 1;
        for (uint32_t w = 0; w < BUF_BYTES / 4; w++) map[i][w] = i ? FILL : pattern(w);
    }

    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(comp_spv), comp_spv};
    VkShaderModule sm;
    if (vkCreateShaderModule(dev, &smci, NULL, &sm) != VK_SUCCESS) return printf("FAILED: vkCreateShaderModule\n"), 1;
    /* layouts: plain, dynamic, push */
    VkDescriptorSetLayout dsl[3];
    VkPipelineLayout pl[3];
    VkPipeline pipe[3];
    const VkDescriptorType types[3] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
                                       VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    for (int k = 0; k < 3; k++) {
        if (k == 2 && !push) {
            dsl[k] = VK_NULL_HANDLE, pl[k] = VK_NULL_HANDLE, pipe[k] = VK_NULL_HANDLE;
            continue;
        }
        VkDescriptorSetLayoutBinding lb[2] = {{0, types[k], 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, types[k], 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL,
                                               k == 2 ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u, 2, lb};
        VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl[k], 1, &pcr};
        if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl[k]) != VK_SUCCESS || vkCreatePipelineLayout(dev, &plci, NULL, &pl[k]) != VK_SUCCESS)
            return printf("FAILED: layouts\n"), 1;
        VkComputePipelineCreateInfo cci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                           {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL},
                                           pl[k], VK_NULL_HANDLE, -1};
        if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cci, NULL, &pipe[k]) != VK_SUCCESS) return printf("FAILED: pipeline\n"), 1;
    }
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 4}};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 4, 2, ps};
    VkDescriptorPool pool;
    if (vkCreateDescriptorPool(dev, &dpci, NULL, &pool) != VK_SUCCESS) return printf("FAILED: pool\n"), 1;
    VkDescriptorSet set[3]; /* set, tmpl, dyn */
    VkDescriptorSetLayout sl[3] = {dsl[0], dsl[0], dsl[1]};
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 3, sl};
    if (vkAllocateDescriptorSets(dev, &dsai, set) != VK_SUCCESS) return printf("FAILED: sets\n"), 1;
    VkDescriptorUpdateTemplateEntry te[2] = {{0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, sizeof(VkDescriptorBufferInfo)},
                                             {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sizeof(VkDescriptorBufferInfo), sizeof(VkDescriptorBufferInfo)}};
    VkDescriptorUpdateTemplateCreateInfo tci = {VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO, NULL, 0, 2, te,
                                                VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, dsl[0], 0, VK_NULL_HANDLE, 0};
    VkDescriptorUpdateTemplate tmpl;
    if (vkCreateDescriptorUpdateTemplate(dev, &tci, NULL, &tmpl) != VK_SUCCESS) return printf("FAILED: template\n"), 1;
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool cpool;
    if (vkCreateCommandPool(dev, &cpci, NULL, &cpool) != VK_SUCCESS) return printf("FAILED: command pool\n"), 1;

    static const char *const name[4] = {"set", "tmpl", "push", "dyn"};
    int bad = 0, ran = 0;
    printf("data:");
    for (int k = 0; k < 4; k++) {
        if (k == 2 && !push) {
            printf(" push skip");
            continue;
        }
        uint32_t so = SRC_BASE + off, dof = 1024u * (uint32_t)(k + 1) + off;
        VkDescriptorBufferInfo bi[2] = {{b[0], so, WORDS * 4}, {b[1], dof, (WORDS + 1) * 4}};
        uint32_t dyn[2] = {0, 0};
        VkCommandBuffer cb;
        VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (vkAllocateCommandBuffers(dev, &cbai, &cb) != VK_SUCCESS) return printf("FAILED: command buffer\n"), 1;
        VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &cbbi);
        int pk = k == 3 ? 1 : k == 2 ? 2 : 0;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe[pk]);
        if (k == 0) {
            VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set[0], 0, 0, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, bi, NULL};
            vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl[0], 0, 1, &set[0], 0, NULL);
        } else if (k == 1) {
            vkUpdateDescriptorSetWithTemplate(dev, set[1], tmpl, bi);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl[0], 0, 1, &set[1], 0, NULL);
        } else if (k == 2) {
            VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, VK_NULL_HANDLE, 0, 0, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, bi, NULL};
            vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl[2], 0, 1, &w);
        } else {
            /* the descriptors at offset 0, the offsets given at the bind */
            VkDescriptorBufferInfo bz[2] = {{b[0], 0, WORDS * 4}, {b[1], 0, (WORDS + 1) * 4}};
            VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set[2], 0, 0, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, NULL, bz, NULL};
            vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
            dyn[0] = so, dyn[1] = dof;
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl[1], 0, 1, &set[2], 2, dyn);
        }
        uint32_t pc[2] = {WORDS, KEY};
        vkCmdPushConstants(cb, pl[pk], VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
        vkCmdDispatch(cb, 1, 1, 1);
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
        if (vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || vkQueueWaitIdle(queue) != VK_SUCCESS)
            return printf("\nFAILED: submit (%s)\n", name[k]), 1;
        ran++;
        /* the words written, the length after them, and 4 words on each side untouched */
        const uint32_t *d = map[1] + dof / 4;
        int ok = d[WORDS] == FILL + WORDS;
        for (uint32_t i = 0; i < WORDS; i++) ok &= d[i] == (pattern(so / 4 + i) ^ KEY);
        for (int i = 1; i <= 4; i++) ok &= d[-i] == FILL && d[WORDS + i] == FILL;
        printf(" %s %s", name[k], ok ? "ok" : "BAD");
        if (!ok) {
            bad++;
            printf(" [");
            for (int i = -1; i <= (int)WORDS + 1; i++) printf("%s%08x", i > -1 ? " " : "", d[i]);
            printf("; want word0 %08x len %08x]", pattern(so / 4) ^ KEY, FILL + WORDS);
        }
    }
    printf("\n");
    vkDestroyDevice(dev, NULL); /* the server's per-device totals are logged here */
    PFN_vkDestroyInstance vkDestroyInstance = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    vkDestroyInstance(inst, NULL);
    if (bad) return printf("FAILED: %d of %d ways read or wrote wrong words at offset %u\n", bad, ran, off), 1;
    printf("OK: %d ways right at offset %u (limit %u)\n", ran, off, (unsigned)p2.properties.limits.minStorageBufferOffsetAlignment);
    return 0;
}
