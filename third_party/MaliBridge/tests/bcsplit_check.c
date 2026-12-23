/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * bcsplit_check: a BC upload command buffer (A: vkCmdCopyBufferToImage into a BC1 image, which the server converts with
 * compute dispatches of its own recorded into A) and a command buffer reading the converted image (B: blit into RGBA8, copy
 * to a host buffer) submitted together, A then B, in ONE batch with a timeline signal and a fence (host/bcsplit_test.sh;
 * VKBRIDGE_BC_SPLIT_SUBMIT in server/server_qlock.c). Three frames, each with new blocks:
 *   frame 0: one batch {A, B}, signal tl = 1, the fence;
 *   frame 1: three batches {F0} {A, B -> tl 3} {F1 -> tl 4}, no waits, the fence;
 *   frame 2: the same, the middle batch waiting on a second timeline semaphore the host signalled before the submit.
 * vkQueueSubmit2 by default; "v1": vkQueueSubmit with VkTimelineSemaphoreSubmitInfo instead.
 * After each frame: the fence must signal within 10 s and the timeline reach its value. Prints
 *   "texels=<FNV-1a of every frame's read-back> nonzero=<read-back bytes not 0> timeline=<last value> fence_ok=<frames> frames=3"
 * and exits 1 on a fence or timeline failure, 2 on setup failures.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SETUP(...)                                                                                                     \
    do {                                                                                                               \
        printf("FAILED: setup: " __VA_ARGS__);                                                                         \
        printf("\n");                                                                                                  \
        return 2;                                                                                                      \
    } while (0)

#define W 64
#define H 64
#define FRAMES 3

static VkPhysicalDeviceMemoryProperties mp;

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
        if ((bits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & want) == want) return t;
    return UINT32_MAX;
}

static VkImageMemoryBarrier img_barrier(VkImage img, VkAccessFlags sa, VkAccessFlags da, VkImageLayout from, VkImageLayout to)
{
    return (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, sa, da, from, to, VK_QUEUE_FAMILY_IGNORED,
                                  VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
}

int main(int argc, char **argv)
{
    int v1 = argc > 1 && !strcmp(argv[1], "v1");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) SETUP("loader: %s", dlerror());
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-bcsplit-check", 1, "vkd3d", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (create_instance(&ici, NULL, &inst)) SETUP("vkCreateInstance");
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceQueueFamilyProperties);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkGetPhysicalDeviceFormatProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
#undef GI
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) SETUP("no physical device");
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) SETUP("BC1 not offered as a blit source (features 0x%x)", fp.optimalTilingFeatures);
    uint32_t nq = 16, qfam;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq && !(qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT); qfam++) {}
    if (qfam == nq) SETUP("no graphics queue");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceFeatures f10 = {0};
    f10.textureCompressionBC = VK_TRUE;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12, 0, 1, &qci, 0, NULL, 0, NULL, &f10};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) SETUP("vkCreateDevice (timeline semaphores, synchronization2, BC)");
#define G(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue);
    G(vkCreateImage);
    G(vkGetImageMemoryRequirements);
    G(vkAllocateMemory);
    G(vkBindImageMemory);
    G(vkCreateBuffer);
    G(vkGetBufferMemoryRequirements);
    G(vkBindBufferMemory);
    G(vkMapMemory);
    G(vkCreateCommandPool);
    G(vkAllocateCommandBuffers);
    G(vkBeginCommandBuffer);
    G(vkEndCommandBuffer);
    G(vkCmdPipelineBarrier);
    G(vkCmdCopyBufferToImage);
    G(vkCmdBlitImage);
    G(vkCmdCopyImageToBuffer);
    G(vkCmdFillBuffer);
    G(vkCreateSemaphore);
    G(vkSignalSemaphore);
    G(vkGetSemaphoreCounterValue);
    G(vkCreateFence);
    G(vkWaitForFences);
    G(vkResetFences);
    G(vkQueueSubmit);
    G(vkQueueSubmit2);
    G(vkDeviceWaitIdle);
#undef G
    if (!vkQueueSubmit2 || !vkSignalSemaphore || !vkGetSemaphoreCounterValue) SETUP("no vkQueueSubmit2 / timeline semaphore calls");
    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);

    /* the BC1 image, the RGBA8 one it is blitted into, the block source, the read-back, a buffer the other batches fill */
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, {W, H, 1}, 1, 1,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage bc, atlas;
    VkMemoryRequirements mr;
    VkDeviceMemory m;
    if (vkCreateImage(dev, &ic, NULL, &bc)) SETUP("vkCreateImage BC1");
    vkGetImageMemoryRequirements(dev, bc, &mr);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mem_type(mr.memoryTypeBits, 0)};
    if (vkAllocateMemory(dev, &mai, NULL, &m) || vkBindImageMemory(dev, bc, m, 0)) SETUP("BC1 image memory");
    ic.format = VK_FORMAT_R8G8B8A8_UNORM;
    ic.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateImage(dev, &ic, NULL, &atlas)) SETUP("vkCreateImage RGBA8");
    vkGetImageMemoryRequirements(dev, atlas, &mr);
    mai = (VkMemoryAllocateInfo){VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mem_type(mr.memoryTypeBits, 0)};
    if (vkAllocateMemory(dev, &mai, NULL, &m) || vkBindImageMemory(dev, atlas, m, 0)) SETUP("RGBA8 image memory");
    VkBuffer bufs[3];
    void *maps[3];
    VkDeviceSize sizes[3] = {(W / 4) * (H / 4) * 8 * FRAMES, W * H * 4, 4096};
    VkBufferUsageFlags usages[3] = {VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    for (int i = 0; i < 3; i++) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, sizes[i], usages[i], VK_SHARING_MODE_EXCLUSIVE};
        if (vkCreateBuffer(dev, &bci, NULL, &bufs[i])) SETUP("vkCreateBuffer %d", i);
        vkGetBufferMemoryRequirements(dev, bufs[i], &mr);
        uint32_t t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        mai = (VkMemoryAllocateInfo){VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
        if (t == UINT32_MAX || vkAllocateMemory(dev, &mai, NULL, &m) || vkBindBufferMemory(dev, bufs[i], m, 0) ||
            vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, &maps[i]))
            SETUP("buffer memory %d", i);
    }
    /* every frame's blocks (any 8 bytes are a BC1 block): a fixed pseudo-random sequence */
    uint32_t s = 12345;
    for (VkDeviceSize i = 0; i < sizes[0]; i++) {
        s = s * 1103515245u + 12345u;
        ((uint8_t *)maps[0])[i] = (uint8_t)(s >> 16);
    }

    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    VkCommandPool pool;
    if (vkCreateCommandPool(dev, &pci, NULL, &pool)) SETUP("pool");
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 4};
    VkCommandBuffer cbs[4]; /* A, B, F0, F1 */
    if (vkAllocateCommandBuffers(dev, &cai, cbs)) SETUP("cb");
    VkSemaphoreTypeCreateInfo sti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &sti, 0};
    VkSemaphore tl, gate;
    if (vkCreateSemaphore(dev, &sci, NULL, &tl) || vkCreateSemaphore(dev, &sci, NULL, &gate)) SETUP("timeline semaphores");
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0};
    VkFence fence;
    if (vkCreateFence(dev, &fci, NULL, &fence)) SETUP("fence");

    uint64_t hash = 0xcbf29ce484222325ull, last = 0, nonzero = 0;
    int fence_ok = 0, fails = 0;
    for (int f = 0; f < FRAMES; f++) {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        /* A: the upload */
        vkBeginCommandBuffer(cbs[0], &bi);
        VkImageMemoryBarrier b = img_barrier(bc, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdPipelineBarrier(cbs[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        VkBufferImageCopy up = {(VkDeviceSize)f * (W / 4) * (H / 4) * 8, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
        vkCmdCopyBufferToImage(cbs[0], bufs[0], bc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
        if (vkEndCommandBuffer(cbs[0])) SETUP("end A");
        /* B: the converted image blitted into RGBA8 and read back */
        vkBeginCommandBuffer(cbs[1], &bi);
        VkImageMemoryBarrier bb[2] = {img_barrier(bc, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
                                      img_barrier(atlas, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)};
        vkCmdPipelineBarrier(cbs[1], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, bb);
        VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {W, H, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {W, H, 1}}};
        vkCmdBlitImage(cbs[1], bc, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, atlas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
        b = img_barrier(atlas, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vkCmdPipelineBarrier(cbs[1], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        VkBufferImageCopy rc = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
        vkCmdCopyImageToBuffer(cbs[1], atlas, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bufs[1], 1, &rc);
        VkMemoryBarrier hb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cbs[1], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL);
        if (vkEndCommandBuffer(cbs[1])) SETUP("end B");
        /* F0, F1: work of other batches around the upload's */
        for (int k = 2; k < 4; k++) {
            vkBeginCommandBuffer(cbs[k], &bi);
            vkCmdFillBuffer(cbs[k], bufs[2], (VkDeviceSize)(k - 2) * 2048, 2048, 0x01010101u * (uint32_t)(f * 2 + k));
            if (vkEndCommandBuffer(cbs[k])) SETUP("end F%d", k - 2);
        }
        int multi = f > 0, waits = f == 2;
        uint64_t v_mid = multi ? 2 * (uint64_t)f + 1 : 1, v_end = multi ? v_mid + 1 : 1; /* frame 0: 1; frame 1: 3, 4; frame 2: 5, 6 */
        if (waits) {
            VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, gate, 1};
            if (vkSignalSemaphore(dev, &si)) SETUP("vkSignalSemaphore");
        }
        VkResult r;
        if (!v1) {
            VkCommandBufferSubmitInfo ci[4];
            for (int k = 0; k < 4; k++) ci[k] = (VkCommandBufferSubmitInfo){VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, NULL, cbs[k], 0};
            VkSemaphoreSubmitInfo sig_mid = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, NULL, tl, v_mid, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
            VkSemaphoreSubmitInfo sig_end = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, NULL, tl, v_end, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
            VkSemaphoreSubmitInfo wt = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, NULL, gate, 1, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0};
            VkSubmitInfo2 s2[3] = {
                {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, NULL, 0, 0, NULL, 1, &ci[2], 0, NULL},
                {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, NULL, 0, waits ? 1u : 0u, waits ? &wt : NULL, 2, &ci[0], 1, &sig_mid},
                {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, NULL, 0, 0, NULL, 1, &ci[3], 1, &sig_end},
            };
            r = multi ? vkQueueSubmit2(q, 3, s2, fence) : vkQueueSubmit2(q, 1, &s2[1], fence);
        } else {
            VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
            uint64_t wv = 1;
            VkTimelineSemaphoreSubmitInfo tmid = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, waits ? 1u : 0u, &wv, 1, &v_mid};
            VkTimelineSemaphoreSubmitInfo tend = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &v_end};
            VkSubmitInfo s1[3] = {
                {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cbs[2], 0, NULL},
                {VK_STRUCTURE_TYPE_SUBMIT_INFO, &tmid, waits ? 1u : 0u, waits ? &gate : NULL, waits ? &ws : NULL, 2, &cbs[0], 1, &tl},
                {VK_STRUCTURE_TYPE_SUBMIT_INFO, &tend, 0, NULL, NULL, 1, &cbs[3], 1, &tl},
            };
            r = multi ? vkQueueSubmit(q, 3, s1, fence) : vkQueueSubmit(q, 1, &s1[1], fence);
        }
        if (r) {
            printf("FAILED: frame %d: submit %d\n", f, r);
            return 1;
        }
        r = vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull);
        uint64_t got = 0;
        vkGetSemaphoreCounterValue(dev, tl, &got);
        printf("frame %d: %s, %u batch(es)%s, fence %d, timeline %llu (want %llu)\n", f, v1 ? "vkQueueSubmit" : "vkQueueSubmit2", multi ? 3 : 1,
               waits ? ", the upload's batch waits" : "", r, (unsigned long long)got, (unsigned long long)v_end);
        if (r == VK_SUCCESS) fence_ok++;
        else fails++;
        if (got != v_end) fails++;
        last = got;
        vkResetFences(dev, 1, &fence);
        if (r != VK_SUCCESS) break;
        for (size_t i = 0; i < (size_t)W * H * 4; i++) {
            uint8_t v = ((const uint8_t *)maps[1])[i];
            hash = (hash ^ v) * 0x100000001b3ull;
            nonzero += v != 0;
        }
        memset(maps[1], 0, (size_t)W * H * 4); /* the next frame's read-back must be its own */
    }
    vkDeviceWaitIdle(dev);
    printf("texels=%016llx nonzero=%llu timeline=%llu fence_ok=%d frames=%d\n", (unsigned long long)hash, (unsigned long long)nonzero,
           (unsigned long long)last, fence_ok, FRAMES);
    if (fails) printf("FAILED: %d fence/timeline check(s)\n", fails);
    return fails ? 1 : 0;
}
