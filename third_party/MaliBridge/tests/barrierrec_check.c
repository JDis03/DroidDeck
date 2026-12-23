/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * barrierrec_check: one vkCmdPipelineBarrier2 with 1 memory, 2 buffer and 40 image barriers, replayed by the server at
 * vkEndCommandBuffer. A Mali-G925 tablet 11-21 (Silent Hill 2, test84): the server died with 'stack corruption detected' inside
 * Mali's vkCmdPipelineBarrier2 during a replay, and the crash line could not say how big the barrier was. With
 * VKBRIDGE_TEST_CRASH_CMD=vkCmdPipelineBarrier2 the server's driver call faults (server_crashctx.c); host/barrierrec_test.sh reads
 * what the crash line says about the barrier.
 *
 *   cc -O2 -Wall -Ithird_party/Vulkan-Headers-1.4.341/include -o host/out/barrierrec_check tests/barrierrec_check.c -ldl
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#define FAILED(...)                                                                                                    \
    do {                                                                                                               \
        printf("FAILED: " __VA_ARGS__);                                                                                \
        printf("\n");                                                                                                  \
        return 1;                                                                                                      \
    } while (0)

#define NIMG 40

static uint32_t mem_type(uint32_t bits)
{
    uint32_t t = 0;
    while (t < 32 && !(bits & (1u << t))) t++;
    return t;
}

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) FAILED("loader: %s", dlerror());
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-barrierrec-check", 1, "vkd3d", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (create_instance(&ici, NULL, &inst)) FAILED("vkCreateInstance");
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceQueueFamilyProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
#undef GI
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) FAILED("no physical device");
    uint32_t nq = 16, qfam;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq && !(qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT); qfam++) {}
    if (qfam == nq) FAILED("no graphics queue");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.synchronization2 = VK_TRUE;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) FAILED("vkCreateDevice");
#define G(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue);
    G(vkCreateImage);
    G(vkGetImageMemoryRequirements);
    G(vkAllocateMemory);
    G(vkBindImageMemory);
    G(vkCreateBuffer);
    G(vkGetBufferMemoryRequirements);
    G(vkBindBufferMemory);
    G(vkCreateCommandPool);
    G(vkAllocateCommandBuffers);
    G(vkBeginCommandBuffer);
    G(vkCmdPipelineBarrier2);
    if (!vkCmdPipelineBarrier2) {
        printf("SKIP: no vkCmdPipelineBarrier2 (Vulkan 1.3 / synchronization2 not offered)\n");
        return 0;
    }
    G(vkEndCommandBuffer);
    G(vkQueueSubmit);
    G(vkDeviceWaitIdle);
#undef G
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {16, 16, 1}, 1, NIMG,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ic, NULL, &img)) FAILED("vkCreateImage");
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mem_type(mr.memoryTypeBits)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(dev, &mai, NULL, &mem) || vkBindImageMemory(dev, img, mem, 0)) FAILED("image memory");
    VkBufferCreateInfo bc = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buf;
    if (vkCreateBuffer(dev, &bc, NULL, &buf)) FAILED("vkCreateBuffer");
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    VkMemoryAllocateInfo bai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mem_type(mr.memoryTypeBits)};
    VkDeviceMemory bmem;
    if (vkAllocateMemory(dev, &bai, NULL, &bmem) || vkBindBufferMemory(dev, buf, bmem, 0)) FAILED("buffer memory");
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    VkCommandPool pool;
    if (vkCreateCommandPool(dev, &pci, NULL, &pool)) FAILED("pool");
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    if (vkAllocateCommandBuffers(dev, &cai, &cb)) FAILED("cb");
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &bi);
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT};
    VkBufferMemoryBarrier2 bb[2];
    for (int i = 0; i < 2; i++)
        bb[i] = (VkBufferMemoryBarrier2){VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                         VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                                         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buf, (VkDeviceSize)i * 2048, 2048};
    VkImageMemoryBarrier2 ib[NIMG];
    for (int i = 0; i < NIMG; i++)
        ib[i] = (VkImageMemoryBarrier2){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, (uint32_t)i, 1}};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 1, &mb, 2, bb, NIMG, ib};
    vkCmdPipelineBarrier2(cb, &di);
    vkEndCommandBuffer(cb);
    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    VkResult r = vkDeviceWaitIdle(dev);
    printf("DONE vkDeviceWaitIdle %d\n", r);
    return 0;
}
