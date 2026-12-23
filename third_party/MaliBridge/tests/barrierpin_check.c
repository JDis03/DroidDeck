/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * barrierpin_check: two command buffers of barriers only (vkCmdPipelineBarrier2: memory, buffer and image barriers, different in
 * each), both recorded, then both submitted with vkQueueSubmit2, FRAMES times. Arm's r49p1 driver runs such a barrier inside the
 * submit through the arrays the server's replay gave it (server_barrierpin.c): with VKBRIDGE_TEST_DEFER_BARRIER2=1 the server reads
 * them again there and counts the ones that changed (host/barrierpin_test.sh). Prints "DONE frames N" at the end.
 * "barrierpin_check events": each command buffer records vkCmdSetEvent2 + vkCmdWaitEvents2 (memory and buffer barriers) instead,
 * which Arm's driver defers too (vkCmdSetEvent2 keeps the caller's VkDependencyInfo pointer, vkCmdWaitEvents2 a copy of the struct
 * whose arrays stay the caller's; EVENTPIN).
 * The command buffers are begun with VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT (the only ones Arm's driver defers in, as
 * vkd3d-proton's per-queue barrier command buffer); "nosimul" (after "events" or alone) begins them without it.
 * "barrierpin_check bench N R": one SIMULTANEOUS_USE command buffer of N vkCmdPipelineBarrier2 (one memory, one buffer and one image
 * barrier each) recorded R times; prints the median and the fastest vkEndCommandBuffer (the server's replay; run it with
 * VKBRIDGE_SYNC=1 so the call waits for the replay, and VKBRIDGE_TEST_NOOP_BARRIER2=1 so the driver's own barrier costs nothing):
 * "BENCH barriers N reps R end_us median M min F".
 *
 *   cc -O2 -Wall -Ithird_party/Vulkan-Headers-1.4.341/include -o host/out/barrierpin_check tests/barrierpin_check.c -ldl
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FAILED(...)                                                                                                    \
    do {                                                                                                               \
        printf("FAILED: " __VA_ARGS__);                                                                                \
        printf("\n");                                                                                                  \
        return 1;                                                                                                      \
    } while (0)

#define NIMG 16
#define FRAMES 20

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec * 1e-3;
}

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static uint32_t mem_type(uint32_t bits)
{
    uint32_t t = 0;
    while (t < 32 && !(bits & (1u << t))) t++;
    return t;
}

int main(int argc, char **argv)
{
    int events = 0, simul = 1, bench_n = 0, bench_r = 0;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "events")) events = 1;
        else if (!strcmp(argv[a], "nosimul")) simul = 0;
        else if (!strcmp(argv[a], "bench") && a + 2 < argc) bench_n = atoi(argv[a + 1]), bench_r = atoi(argv[a + 2]), a += 2;
    }
    VkCommandBufferUsageFlags bflags = simul ? VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT : 0;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) FAILED("loader: %s", dlerror());
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-barrierpin-check", 1, "vkd3d", 1, VK_API_VERSION_1_3};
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
    G(vkCreateEvent);
    G(vkCmdSetEvent2);
    G(vkCmdWaitEvents2);
    if (events && (!vkCmdSetEvent2 || !vkCmdWaitEvents2 || !vkCreateEvent)) {
        printf("SKIP: no vkCmdSetEvent2 / vkCmdWaitEvents2\n");
        return 0;
    }
    G(vkEndCommandBuffer);
    G(vkQueueSubmit2);
    G(vkQueueWaitIdle);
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
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
    VkCommandBuffer cbs[2];
    if (vkAllocateCommandBuffers(dev, &cai, cbs)) FAILED("cb");
    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);
    VkEvent ev[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkEventCreateInfo eci = {VK_STRUCTURE_TYPE_EVENT_CREATE_INFO, NULL, 0};
    for (int k = 0; events && k < 2; k++)
        if (vkCreateEvent(dev, &eci, NULL, &ev[k])) FAILED("vkCreateEvent");
    if (!vkQueueSubmit2) {
        printf("SKIP: no vkQueueSubmit2\n");
        return 0;
    }
    if (bench_n > 0 && bench_r > 0) {
        double *t = calloc((size_t)bench_r, sizeof(*t));
        if (!t) FAILED("calloc");
        for (int r = 0; r < bench_r; r++) {
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
            if (vkBeginCommandBuffer(cbs[0], &bi)) FAILED("begin");
            for (int i = 0; i < bench_n; i++) {
                VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT};
                VkBufferMemoryBarrier2 bb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                             VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                                             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buf, (VkDeviceSize)(i & 3) * 1024, 1024};
                VkImageMemoryBarrier2 ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                                            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, (uint32_t)(i % NIMG), 1}};
                VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 1, &mb, 1, &bb, 1, &ib};
                vkCmdPipelineBarrier2(cbs[0], &di);
            }
            double t0 = now_us();
            if (vkEndCommandBuffer(cbs[0])) FAILED("end");
            t[r] = now_us() - t0;
        }
        qsort(t, (size_t)bench_r, sizeof(*t), cmp_d);
        printf("BENCH barriers %d reps %d end_us median %.1f min %.1f\n", bench_n, bench_r, t[bench_r / 2], t[0]);
        free(t);
        return 0;
    }
    int f;
    for (f = 0; f < FRAMES; f++) {
        for (int k = 0; k < 2; k++) {
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, bflags};
            if (vkBeginCommandBuffer(cbs[k], &bi)) FAILED("begin");
            /* each command buffer's barrier differs from the other's: what one replay leaves in memory is not the other's */
            uint32_t nb = k ? 1 : 2, ni = k ? NIMG : NIMG / 2;
            VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, NULL, k ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                   VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT};
            VkBufferMemoryBarrier2 bb[2];
            for (uint32_t i = 0; i < nb; i++)
                bb[i] = (VkBufferMemoryBarrier2){VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buf, (VkDeviceSize)(i + k) * 1024, 1024};
            VkImageMemoryBarrier2 ib[NIMG];
            for (uint32_t i = 0; i < ni; i++)
                ib[i] = (VkImageMemoryBarrier2){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                                k ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                                                VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, (uint32_t)i, 1}};
            VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 1, &mb, nb, bb, ni, ib};
            if (events) {
                VkDependencyInfo de = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 1, &mb, nb, bb, 0, NULL};
                vkCmdSetEvent2(cbs[k], ev[k], &de);
                vkCmdWaitEvents2(cbs[k], 1, &ev[k], &de);
            } else
                vkCmdPipelineBarrier2(cbs[k], &di);
            if (vkEndCommandBuffer(cbs[k])) FAILED("end");
        }
        VkCommandBufferSubmitInfo ci[2] = {{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, NULL, cbs[0], 0},
                                           {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, NULL, cbs[1], 0}};
        for (int k = 0; k < 2; k++) {
            VkSubmitInfo2 s2 = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, NULL, 0, 0, NULL, 1, &ci[k], 0, NULL};
            if (vkQueueSubmit2(q, 1, &s2, VK_NULL_HANDLE)) FAILED("vkQueueSubmit2 (frame %d)", f);
        }
        if (vkQueueWaitIdle(q)) FAILED("vkQueueWaitIdle (frame %d)", f);
    }
    VkResult r = vkDeviceWaitIdle(dev);
    printf("DONE frames %d vkDeviceWaitIdle %d\n", f, r);
    return 0;
}
