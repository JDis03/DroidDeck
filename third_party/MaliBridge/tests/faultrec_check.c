/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * faultrec_check: a submission still RUNNING when the driver logs a GPU fault it then hides (host/faultrec_test.sh).
 * Why: the same GPU write-fault family on three Mali drivers in RE8 (G925 r49p1 'GROUP_ERROR_FATAL' with a WRITE status, G720
 * r44p1 '[MTK_SUPPRESS_DEVICE_LOST] broadcast_queues_reinitialize ... needs_reinitialization' logged inside the bridge server,
 * G615 r44p1 a device loss): on the first two the driver hides the loss, so the loss record never fires and nothing names the job.
 * The server's fault record (server_lostlog.c) is written on the driver's own log line; the host has no such driver, so the
 * server imitates the line (VKBRIDGE_TEST_DRIVER_LOG=<n>[,<m>]:<text>: after the device's n-th (and m-th) submission).
 * The program (Vulkan 1.2, timeline semaphores): submission 1 signals timeline T to 1 and is waited for (finished); submission 2
 * WAITS for a gate timeline G that only the host signals later, and carries the job: a compute dispatch whose shader writes a
 * storage buffer, a render pass that clears a 64x64 colour image, and a copy into an 8x8 BC1 image (with the server's
 * VKBRIDGE_FAKE_MISSING=bc the bridge converts it with a dispatch of its own); it signals T to 2; submission 3 (a fill) signals
 * T to 3. With the imitated line after submission 2 (and 3), submission 2 is the one running (T at 1). The program then waits 700 ms,
 * signals G, waits for T to reach 3 and ends.
 * Prints what it made and "OK: ..." / "FAILED: ..." last.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "smoke_spv.h"

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkCreateDevice);
I(vkGetDeviceProcAddr); I(vkDestroyInstance); I(vkGetDeviceQueue); I(vkQueueSubmit); I(vkDeviceWaitIdle); I(vkDestroyDevice);
I(vkGetPhysicalDeviceMemoryProperties); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceFormatProperties);
I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory); I(vkBindBufferMemory);
I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkBindImageMemory); I(vkCreateImageView);
I(vkCreateRenderPass); I(vkCreateFramebuffer); I(vkCmdBeginRenderPass); I(vkCmdEndRenderPass);
I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkCmdFillBuffer);
I(vkCmdPipelineBarrier); I(vkCmdCopyBufferToImage);
I(vkCreateDescriptorSetLayout); I(vkCreatePipelineLayout); I(vkCreateShaderModule); I(vkCreateComputePipelines);
I(vkCreateDescriptorPool); I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets); I(vkCmdBindPipeline);
I(vkCmdBindDescriptorSets); I(vkCmdPushConstants); I(vkCmdDispatch);
I(vkCreateSemaphore); I(vkWaitSemaphores); I(vkSignalSemaphore); I(vkGetSemaphoreCounterValue);
#undef I

#define FAIL(...) do { printf("FAILED: " __VA_ARGS__); printf("\n"); return 1; } while (0)

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

static int bind_mem(VkMemoryRequirements req, VkDeviceMemory *out)
{
    uint32_t type = 0;
    while (type < mp.memoryTypeCount && !(req.memoryTypeBits & (1u << type))) type++;
    if (type == mp.memoryTypeCount) return -1;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, type};
    return vkAllocateMemory(dev, &mai, NULL, out) ? -1 : 0;
}

static VkSemaphore timeline(void)
{
    VkSemaphoreTypeCreateInfo tci = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci, 0};
    VkSemaphore s = VK_NULL_HANDLE;
    return vkCreateSemaphore(dev, &sci, NULL, &s) ? VK_NULL_HANDLE : s;
}

int main(int argc, char **argv)
{
    (void)argc, (void)argv;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) FAIL("loader: %s", dlerror());
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-faultrec-check", 1, "vkbridge", 1, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) FAIL("vkCreateInstance");
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr);
    G(vkDestroyInstance); G(vkGetPhysicalDeviceMemoryProperties); G(vkGetPhysicalDeviceProperties); G(vkGetPhysicalDeviceFormatProperties);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) FAIL("no physical device");
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(pd, &pp);
    if (pp.apiVersion < VK_API_VERSION_1_2) {
        printf("SKIP: the device is Vulkan 1.%u\n", VK_API_VERSION_MINOR(pp.apiVersion));
        return 0;
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 0, qfam;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if ((qp[qfam].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) break;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceTimelineSemaphoreFeatures tf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, NULL, VK_TRUE};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &tf, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (qfam == nq || vkCreateDevice(pd, &dci, NULL, &dev)) FAIL("vkCreateDevice (timelineSemaphore)");
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkQueueSubmit); G(vkDeviceWaitIdle); G(vkDestroyDevice);
    G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkBindBufferMemory);
    G(vkCreateImage); G(vkGetImageMemoryRequirements); G(vkBindImageMemory); G(vkCreateImageView);
    G(vkCreateRenderPass); G(vkCreateFramebuffer); G(vkCmdBeginRenderPass); G(vkCmdEndRenderPass);
    G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer); G(vkCmdFillBuffer);
    G(vkCmdPipelineBarrier); G(vkCmdCopyBufferToImage);
    G(vkCreateDescriptorSetLayout); G(vkCreatePipelineLayout); G(vkCreateShaderModule); G(vkCreateComputePipelines);
    G(vkCreateDescriptorPool); G(vkAllocateDescriptorSets); G(vkUpdateDescriptorSets); G(vkCmdBindPipeline);
    G(vkCmdBindDescriptorSets); G(vkCmdPushConstants); G(vkCmdDispatch);
    G(vkCreateSemaphore); G(vkWaitSemaphores); G(vkSignalSemaphore); G(vkGetSemaphoreCounterValue);
#undef G
    if (!vkWaitSemaphores || !vkSignalSemaphore || !vkGetSemaphoreCounterValue) FAIL("no timeline semaphore commands");
    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);

    /* the storage buffer (fill target, shader input and output, the BC1 copy's source) */
    VkBuffer buf;
    VkDeviceMemory bmem;
    VkMemoryRequirements req;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    if (vkCreateBuffer(dev, &bci, NULL, &buf)) FAIL("vkCreateBuffer");
    vkGetBufferMemoryRequirements(dev, buf, &req);
    if (bind_mem(req, &bmem) || vkBindBufferMemory(dev, buf, bmem, 0)) FAIL("the buffer's memory");

    /* the render target: 64x64 RGBA8, a render pass that clears it */
    VkImage rt, bc;
    VkDeviceMemory rmem, cmem;
    VkImageCreateInfo rci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {64, 64, 1}, 1, 1,
                             VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE,
                             0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    if (vkCreateImage(dev, &rci, NULL, &rt)) FAIL("vkCreateImage (render target)");
    vkGetImageMemoryRequirements(dev, rt, &req);
    if (bind_mem(req, &rmem) || vkBindImageMemory(dev, rt, rmem, 0)) FAIL("the render target's memory");
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, rt, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                 {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView rtv;
    if (vkCreateImageView(dev, &vci, NULL, &rtv)) FAIL("vkCreateImageView");
    VkAttachmentDescription ad = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sd = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar, NULL, NULL, 0, NULL};
    VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &ad, 1, &sd, 0, NULL};
    VkRenderPass rp;
    if (vkCreateRenderPass(dev, &rpci, NULL, &rp)) FAIL("vkCreateRenderPass");
    VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &rtv, 64, 64, 1};
    VkFramebuffer fb;
    if (vkCreateFramebuffer(dev, &fci, NULL, &fb)) FAIL("vkCreateFramebuffer");

    /* the BC1 image (8x8: four blocks); a copy into it is the bridge's conversion where the driver has no BC */
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, &fp);
    int with_bc = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    VkImageCreateInfo cci = rci;
    cci.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK, cci.extent = (VkExtent3D){8, 8, 1};
    cci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (with_bc) {
        if (vkCreateImage(dev, &cci, NULL, &bc)) FAIL("vkCreateImage (BC1)");
        vkGetImageMemoryRequirements(dev, bc, &req);
        if (bind_mem(req, &cmem) || vkBindImageMemory(dev, bc, cmem, 0)) FAIL("the BC1 image's memory");
    }

    /* the compute job that writes the storage buffer */
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayout cpl;
    VkShaderModule mod;
    VkDescriptorPool dp;
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_smoke_comp), spv_smoke_comp};
    VkDescriptorPoolSize dps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &dps};
    if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl)) FAIL("vkCreateDescriptorSetLayout");
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
    if (vkCreatePipelineLayout(dev, &plci, NULL, &cpl) || vkCreateShaderModule(dev, &smci, NULL, &mod) ||
        vkCreateDescriptorPool(dev, &dpci, NULL, &dp))
        FAIL("the compute setup");
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL},
                                        cpl, VK_NULL_HANDLE, -1};
    VkPipeline cpipe;
    VkDescriptorSet cset;
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl};
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &cpipe) || vkAllocateDescriptorSets(dev, &dsai, &cset))
        FAIL("the compute pipeline");
    VkDescriptorBufferInfo in = {buf, 0, 1024}, outb = {buf, 2048, 1024};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cset, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &in, NULL},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cset, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &outb, NULL}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);

    VkCommandPool pool;
    VkCommandBuffer cb[3];
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 3};
    if (vkCreateCommandPool(dev, &pci, NULL, &pool) || (cai.commandPool = pool, vkAllocateCommandBuffers(dev, &cai, cb))) FAIL("command buffers");
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT};
    /* 1: a fill */
    vkBeginCommandBuffer(cb[0], &bi);
    vkCmdFillBuffer(cb[0], buf, 0, 4096, 7);
    vkCmdPipelineBarrier(cb[0], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vkEndCommandBuffer(cb[0]);
    /* 2: the job: the writing dispatch, the cleared render target, the BC1 copy */
    vkBeginCommandBuffer(cb[1], &bi);
    uint32_t pc[2] = {3, 1};
    vkCmdBindPipeline(cb[1], VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
    vkCmdBindDescriptorSets(cb[1], VK_PIPELINE_BIND_POINT_COMPUTE, cpl, 0, 1, &cset, 0, NULL);
    vkCmdPushConstants(cb[1], cpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
    vkCmdDispatch(cb[1], 4, 1, 1);
    VkClearValue cv = {{{0.25f, 0.5f, 0.75f, 1.0f}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {64, 64}}, 1, &cv};
    vkCmdBeginRenderPass(cb[1], &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(cb[1]);
    if (with_bc) {
        VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, bc,
                                   {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb[1], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        VkBufferImageCopy r = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {8, 8, 1}};
        vkCmdCopyBufferToImage(cb[1], buf, bc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    }
    vkEndCommandBuffer(cb[1]);
    /* 3: a fill */
    vkBeginCommandBuffer(cb[2], &bi);
    vkCmdFillBuffer(cb[2], buf, 3072, 1024, 9);
    vkEndCommandBuffer(cb[2]);

    VkSemaphore T = timeline(), gate = timeline();
    if (!T || !gate) FAIL("timeline semaphores");
    printf("compute pipeline %#llx (writes a storage buffer), render target image %#llx (64x64), BC1 image %s, timeline %#llx, gate %#llx\n",
           (unsigned long long)(uintptr_t)cpipe, (unsigned long long)(uintptr_t)rt, with_bc ? "copied into" : "not offered",
           (unsigned long long)(uintptr_t)T, (unsigned long long)(uintptr_t)gate);
    uint64_t one = 1, two = 2, three = 3;
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo t1 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &one};
    VkSubmitInfo s1 = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &t1, 0, NULL, NULL, 1, &cb[0], 1, &T};
    if (vkQueueSubmit(q, 1, &s1, VK_NULL_HANDLE)) FAIL("submission 1");
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &T, &one};
    if (vkWaitSemaphores(dev, &wi, 5000000000ull)) FAIL("submission 1 did not finish");
    VkTimelineSemaphoreSubmitInfo t2 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 1, &one, 1, &two};
    VkSubmitInfo s2 = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &t2, 1, &gate, &ws, 1, &cb[1], 1, &T};
    if (vkQueueSubmit(q, 1, &s2, VK_NULL_HANDLE)) FAIL("submission 2");
    VkTimelineSemaphoreSubmitInfo t3 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &three};
    VkSubmitInfo s3 = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &t3, 0, NULL, NULL, 1, &cb[2], 1, &T};
    if (vkQueueSubmit(q, 1, &s3, VK_NULL_HANDLE)) FAIL("submission 3");
    struct timespec ts = {0, 700000000L};
    nanosleep(&ts, NULL);
    uint64_t mid = 0;
    vkGetSemaphoreCounterValue(dev, T, &mid);
    VkSemaphoreSignalInfo sgi = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, gate, 1};
    if (vkSignalSemaphore(dev, &sgi)) FAIL("vkSignalSemaphore");
    VkSemaphoreWaitInfo w3 = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &T, &three};
    VkResult r = vkWaitSemaphores(dev, &w3, 5000000000ull);
    if (r) FAIL("the timeline did not reach 3 after the gate (%d; it was at %llu before)", r, (unsigned long long)mid);
    vkDeviceWaitIdle(dev);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    printf("OK: the timeline was at %llu while submission 2 waited for the gate, then 3\n", (unsigned long long)mid);
    return 0;
}
