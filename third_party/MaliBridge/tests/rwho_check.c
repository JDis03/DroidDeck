/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * rwho_check: a submission RUNNING when the driver logs a GPU READ fault at an address that is a pushed VALUE (host/rwho_test.sh).
 * Why: the READ fault family on Mali r49p1 (G925 RE8 / RE4 / Elden Ring, G720 MC7 Tokyo Xtreme Racer): the driver logs
 * 'sideband(<VA>), status(...2c1)' where <VA> reads as a float (0x3dccccc0 ~ 0.1f, 0x3f800000 = 1.0f). With VKBRIDGE_RWHO=1 the
 * server names the pipelines of the running submission and every pushed 32/64-bit value equal to the VA (server_rwho.c).
 * The program (Vulkan 1.2: timeline semaphores, buffer device address): submission 1 (a fill) finishes; submission 2 WAITS for a
 * gate timeline only the host signals later and carries a compute dispatch with push constants: bytes 0-7 the shader's own
 * inputs (mul 3, add 1), bytes 8-15 the buffer's device address, bytes 16-23 0.1f (0x3dcccccd) with a zero high word, bytes
 * 24-31 1.0f and 0x12345678. The shader reads bytes 0-7 only: nothing invalid reaches the GPU. Submission 3 (a fill) follows.
 * The program waits 700 ms, signals the gate, waits for the end.
 * Prints the buffer's device address and "OK: ..." / "FAILED: ..." last.
 * 'rwho_check hold <n> <churn> <stop file>' (run under another program name: a symlink): another process's devices, as Steam,
 * steamwebhelper, gldriverquery, mangoapp and explorer.exe made 50 before RE8's on the G925 tablet (re8 R1: 16 slots full, the
 * game's device not recorded): <churn> devices made and destroyed, then <n> devices (Vulkan 1.0, no feature, no extension) kept
 * until <stop file> exists (60 s at most). Prints "held <n> devices" once they are all made.
 * 'rwho_check resub' (re8 RW2 on the G925 tablet: in all 64 READ records the same two command buffers were in flight with their
 * begin older than a 262144-event ring: recorded long ago and submitted again): the dispatch's command buffer is recorded ONCE
 * (no one-time flag) and submitted 4 times, each waited for; then a command buffer of 1200 pushes (more than a 1024-event ring)
 * runs; then the dispatch's command buffer is submitted a 5th time behind the gate (the device's 7th submission), then a fill.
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
I(vkGetPhysicalDeviceMemoryProperties); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceFeatures2);
I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory); I(vkBindBufferMemory); I(vkGetBufferDeviceAddress);
I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkCmdFillBuffer);
I(vkCmdPipelineBarrier);
I(vkCreateDescriptorSetLayout); I(vkCreatePipelineLayout); I(vkCreateShaderModule); I(vkCreateComputePipelines);
I(vkCreateDescriptorPool); I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets); I(vkCmdBindPipeline);
I(vkCmdBindDescriptorSets); I(vkCmdPushConstants); I(vkCmdDispatch);
I(vkCreateSemaphore); I(vkWaitSemaphores); I(vkSignalSemaphore); I(vkGetSemaphoreCounterValue);
#undef I

#define FAIL(...) do { printf("FAILED: " __VA_ARGS__); printf("\n"); return 1; } while (0)

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

static int bind_mem(VkMemoryRequirements req, int bda, VkDeviceMemory *out)
{
    uint32_t type = 0;
    while (type < mp.memoryTypeCount && !(req.memoryTypeBits & (1u << type))) type++;
    if (type == mp.memoryTypeCount) return -1;
    VkMemoryAllocateFlagsInfo fi = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, bda ? &fi : NULL, req.size, type};
    return vkAllocateMemory(dev, &mai, NULL, out) ? -1 : 0;
}

static VkSemaphore timeline(void)
{
    VkSemaphoreTypeCreateInfo tci = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci, 0};
    VkSemaphore s = VK_NULL_HANDLE;
    return vkCreateSemaphore(dev, &sci, NULL, &s) ? VK_NULL_HANDLE : s;
}

static int hold(PFN_vkGetInstanceProcAddr gipa, int n, int churn, const char *stop)
{
    VkInstance inst = VK_NULL_HANDLE;
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, NULL, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) FAIL("hold: vkCreateInstance");
    G(vkEnumeratePhysicalDevices); G(vkCreateDevice); G(vkGetDeviceProcAddr); G(vkDestroyInstance);
#undef G
    uint32_t one = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &one, &pd) < 0 || !one) FAIL("hold: no physical device");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    VkDevice d[256];
    if (n > 256) n = 256;
    for (int i = 0; i < churn; i++) {
        VkDevice c;
        if (vkCreateDevice(pd, &dci, NULL, &c)) FAIL("hold: churned device %d", i);
        PFN_vkDestroyDevice dd = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(c, "vkDestroyDevice");
        dd(c, NULL);
    }
    for (int i = 0; i < n; i++)
        if (vkCreateDevice(pd, &dci, NULL, &d[i])) FAIL("hold: device %d", i);
    printf("held %d devices (%d made and destroyed before)\n", n, churn);
    fflush(stdout);
    for (int k = 0; k < 600; k++) {
        FILE *f = fopen(stop, "r");
        if (f) {
            fclose(f);
            break;
        }
        struct timespec ts = {0, 100000000L};
        nanosleep(&ts, NULL);
    }
    for (int i = 0; i < n; i++) ((PFN_vkDestroyDevice)vkGetDeviceProcAddr(d[i], "vkDestroyDevice"))(d[i], NULL);
    vkDestroyInstance(inst, NULL);
    printf("OK: held and let go\n");
    return 0;
}

int main(int argc, char **argv)
{
    int resub = argc >= 2 && !strcmp(argv[1], "resub");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) FAIL("loader: %s", dlerror());
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (argc >= 5 && !strcmp(argv[1], "hold")) return hold(gipa, atoi(argv[2]), atoi(argv[3]), argv[4]);
    VkInstance inst = VK_NULL_HANDLE;
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-rwho-check", 1, "vkbridge", 1, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) FAIL("vkCreateInstance");
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr);
    G(vkDestroyInstance); G(vkGetPhysicalDeviceMemoryProperties); G(vkGetPhysicalDeviceProperties); G(vkGetPhysicalDeviceFeatures2);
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
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    if (!f12.timelineSemaphore || !f12.bufferDeviceAddress) {
        printf("SKIP: no timelineSemaphore / bufferDeviceAddress\n");
        return 0;
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 0, qfam;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT) break;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceVulkan12Features e12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    e12.timelineSemaphore = VK_TRUE, e12.bufferDeviceAddress = VK_TRUE;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e12, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (qfam == nq || vkCreateDevice(pd, &dci, NULL, &dev)) FAIL("vkCreateDevice (timelineSemaphore, bufferDeviceAddress)");
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkQueueSubmit); G(vkDeviceWaitIdle); G(vkDestroyDevice);
    G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkBindBufferMemory); G(vkGetBufferDeviceAddress);
    G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer); G(vkCmdFillBuffer);
    G(vkCmdPipelineBarrier);
    G(vkCreateDescriptorSetLayout); G(vkCreatePipelineLayout); G(vkCreateShaderModule); G(vkCreateComputePipelines);
    G(vkCreateDescriptorPool); G(vkAllocateDescriptorSets); G(vkUpdateDescriptorSets); G(vkCmdBindPipeline);
    G(vkCmdBindDescriptorSets); G(vkCmdPushConstants); G(vkCmdDispatch);
    G(vkCreateSemaphore); G(vkWaitSemaphores); G(vkSignalSemaphore); G(vkGetSemaphoreCounterValue);
#undef G
    if (!vkWaitSemaphores || !vkSignalSemaphore || !vkGetBufferDeviceAddress) FAIL("no timeline / device address commands");
    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);

    /* the storage buffer: fill target, the shader's input and output; its device address is pushed (never read by the shader) */
    VkBuffer buf;
    VkDeviceMemory bmem;
    VkMemoryRequirements req;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    if (vkCreateBuffer(dev, &bci, NULL, &buf)) FAIL("vkCreateBuffer");
    vkGetBufferMemoryRequirements(dev, buf, &req);
    if (bind_mem(req, 1, &bmem) || vkBindBufferMemory(dev, buf, bmem, 0)) FAIL("the buffer's memory");
    VkBufferDeviceAddressInfo dai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf};
    VkDeviceAddress bda = vkGetBufferDeviceAddress(dev, &dai);
    if (!bda) FAIL("vkGetBufferDeviceAddress answered 0");

    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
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
    VkCommandBuffer cb[4];
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 4};
    if (vkCreateCommandPool(dev, &pci, NULL, &pool) || (cai.commandPool = pool, vkAllocateCommandBuffers(dev, &cai, cb))) FAIL("command buffers");
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
    vkBeginCommandBuffer(cb[0], &bi);
    vkCmdFillBuffer(cb[0], buf, 0, 4096, 7);
    vkCmdPipelineBarrier(cb[0], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vkEndCommandBuffer(cb[0]);
    /* 2: the dispatch; bytes 8-31 of the push block are never read by the shader */
    VkCommandBufferBeginInfo bi1 = bi;
    if (resub) bi1.flags = 0; /* submitted again and again */
    vkBeginCommandBuffer(cb[1], &bi1);
    uint32_t pc0[2] = {3, 1};
    uint32_t pc1[6] = {(uint32_t)bda, (uint32_t)(bda >> 32), 0x3dcccccdu, 0, 0x3f800000u, 0x12345678u};
    vkCmdBindPipeline(cb[1], VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
    vkCmdBindDescriptorSets(cb[1], VK_PIPELINE_BIND_POINT_COMPUTE, cpl, 0, 1, &cset, 0, NULL);
    vkCmdPushConstants(cb[1], cpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc0);
    vkCmdPushConstants(cb[1], cpl, VK_SHADER_STAGE_COMPUTE_BIT, 8, 24, pc1);
    vkCmdDispatch(cb[1], 4, 1, 1);
    vkEndCommandBuffer(cb[1]);
    vkBeginCommandBuffer(cb[2], &bi);
    vkCmdFillBuffer(cb[2], buf, 3072, 1024, 9);
    vkEndCommandBuffer(cb[2]);
    if (resub) { /* 1200 pushes: the dispatch's begin falls out of a 1024-event ring */
        vkBeginCommandBuffer(cb[3], &bi);
        vkCmdBindPipeline(cb[3], VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
        for (int i = 0; i < 1200; i++) vkCmdPushConstants(cb[3], cpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc0);
        vkEndCommandBuffer(cb[3]);
    }

    VkSemaphore T = timeline(), gate = timeline();
    if (!T || !gate) FAIL("timeline semaphores");
    printf("compute pipeline %#llx, buffer %#llx at device address %#llx, timeline %#llx, gate %#llx\n", (unsigned long long)(uintptr_t)cpipe,
           (unsigned long long)(uintptr_t)buf, (unsigned long long)bda, (unsigned long long)(uintptr_t)T, (unsigned long long)(uintptr_t)gate);
    uint64_t one = 1, two = 2, three = 3;
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (resub) {
        uint64_t v = 1;
        VkTimelineSemaphoreSubmitInfo tr = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &v};
        VkSubmitInfo sr = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &tr, 0, NULL, NULL, 1, &cb[0], 1, &T};
        VkSemaphoreWaitInfo wr = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &T, &v};
        for (int k = 0; k < 6; k++) { /* 1 the fill, 2-5 the dispatch's command buffer again and again, 6 the pushes */
            v = (uint64_t)k + 1;
            sr.pCommandBuffers = k == 0 ? &cb[0] : k < 5 ? &cb[1] : &cb[3];
            if (vkQueueSubmit(q, 1, &sr, VK_NULL_HANDLE)) FAIL("submission %d", k + 1);
            if (vkWaitSemaphores(dev, &wr, 5000000000ull)) FAIL("submission %d did not finish", k + 1);
        }
        uint64_t seven = 7, eight = 8;
        VkTimelineSemaphoreSubmitInfo t7 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 1, &one, 1, &seven};
        VkSubmitInfo s7 = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &t7, 1, &gate, &ws, 1, &cb[1], 1, &T};
        if (vkQueueSubmit(q, 1, &s7, VK_NULL_HANDLE)) FAIL("submission 7");
        VkTimelineSemaphoreSubmitInfo t8 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &eight};
        VkSubmitInfo s8 = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &t8, 0, NULL, NULL, 1, &cb[2], 1, &T};
        if (vkQueueSubmit(q, 1, &s8, VK_NULL_HANDLE)) FAIL("submission 8");
        struct timespec ts = {0, 700000000L};
        nanosleep(&ts, NULL);
        VkSemaphoreSignalInfo sgi = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, gate, 1};
        if (vkSignalSemaphore(dev, &sgi)) FAIL("vkSignalSemaphore");
        VkSemaphoreWaitInfo w8 = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &T, &eight};
        if (vkWaitSemaphores(dev, &w8, 5000000000ull)) FAIL("the timeline did not reach 8 after the gate");
        vkDeviceWaitIdle(dev);
        vkDestroyDevice(dev, NULL);
        vkDestroyInstance(inst, NULL);
        printf("OK: the dispatch's command buffer recorded once, submitted 5 times (the 5th behind the gate)\n");
        return 0;
    }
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
