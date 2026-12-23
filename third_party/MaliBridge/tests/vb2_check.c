/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * vb2_check: Zink's vertex buffer bind through the bridge, without GL (host/maleoonvb_test.sh).
 * A Vulkan client named like Zink ("mesa zink", so the server gives it Zink's emulations) makes a
 * device with VK_EXT_extended_dynamic_state when it is listed, and records the way Zink binds its
 * vertex buffers with the vertex input dynamic: vkCmdBindVertexBuffers2(EXT) with pSizes NULL and
 * pStrides NULL, then with pSizes; one submit, one wait. A Huawei Maleoon player's server faulted in
 * the driver at that bind (address 0x0), every Steam start.
 * Prints "OK: ..." or "FAILED: ..." last; exit 0 / 1.
 */
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: loader: %s\n", dlerror());
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vb2_check", 1, "mesa zink", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst)) {
        printf("FAILED: vkCreateInstance\n");
        return 1;
    }
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (((PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices"))(inst, &n, &pd) < 0 || !n) {
        printf("FAILED: no physical device\n");
        return 1;
    }
    PFN_vkEnumerateDeviceExtensionProperties edp = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t ne = 0;
    edp(pd, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof(*ep));
    edp(pd, NULL, &ne, ep);
    int eds = 0;
    for (uint32_t i = 0; i < ne; i++) eds |= !strcmp(ep[i].extensionName, "VK_EXT_extended_dynamic_state");
    free(ep);
    VkPhysicalDeviceProperties pp;
    ((PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties"))(pd, &pp);
    printf("device %s, Vulkan 1.%u, VK_EXT_extended_dynamic_state %s\n", pp.deviceName, VK_API_VERSION_MINOR(pp.apiVersion), eds ? "listed" : "not listed");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    const char *ext = "VK_EXT_extended_dynamic_state";
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT ef = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, NULL, VK_TRUE};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, eds ? &ef : NULL, 0, 1, &qci, 0, NULL, eds ? 1 : 0, eds ? &ext : NULL, NULL};
    VkDevice dev;
    VkResult r = ((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))(pd, &dci, NULL, &dev);
    if (r) {
        printf("FAILED: vkCreateDevice %d\n", r);
        return 1;
    }
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
#define G(name) PFN_##name name = (PFN_##name)gdpa(dev, #name)
    G(vkGetDeviceQueue); G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkBindBufferMemory);
    G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer); G(vkQueueSubmit);
    G(vkQueueWaitIdle); G(vkDestroyDevice);
#undef G
    PFN_vkCmdBindVertexBuffers2 bind2 = (PFN_vkCmdBindVertexBuffers2)gdpa(dev, "vkCmdBindVertexBuffers2EXT");
    if (!bind2) bind2 = (PFN_vkCmdBindVertexBuffers2)gdpa(dev, "vkCmdBindVertexBuffers2");
    if (!bind2) {
        printf("FAILED: no vkCmdBindVertexBuffers2 for the client (extended dynamic state %s)\n", eds ? "listed" : "not listed");
        return 1;
    }
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer buf[2];
    VkDeviceMemory mem[2];
    for (int i = 0; i < 2; i++) {
        if ((r = vkCreateBuffer(dev, &bci, NULL, &buf[i]))) {
            printf("FAILED: vkCreateBuffer %d\n", r);
            return 1;
        }
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, buf[i], &mr);
        uint32_t type = 0;
        while (type < 32 && !(mr.memoryTypeBits & (1u << type))) type++;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, type};
        if ((r = vkAllocateMemory(dev, &ai, NULL, &mem[i])) || (r = vkBindBufferMemory(dev, buf[i], mem[i], 0))) {
            printf("FAILED: buffer memory %d\n", r);
            return 1;
        }
    }
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &bi);
    VkDeviceSize off[2] = {0, 64}, size[2] = {1024, VK_WHOLE_SIZE};
    bind2(cb, 0, 2, buf, off, NULL, NULL); /* Zink, vertex input dynamic: no sizes, no strides */
    bind2(cb, 0, 2, buf, off, size, NULL);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    VkResult sr = vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    VkResult wr = sr == VK_SUCCESS ? vkQueueWaitIdle(q) : sr;
    vkDestroyDevice(dev, NULL);
    if (sr || wr) {
        printf("FAILED: two vkCmdBindVertexBuffers2 binds submitted: vkQueueSubmit %d, vkQueueWaitIdle %d\n", sr, wr);
        return 1;
    }
    printf("OK: two vkCmdBindVertexBuffers2 binds (pSizes NULL, then set; pStrides NULL) submitted and finished\n");
    return 0;
}
