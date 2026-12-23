/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * qcopy_check: the query-results copy a driver faulted in (a player log, Redmi 24094RAD4G, PowerVR B-Series BXM-8-256:
 * 'CONTAINED driver crash: signal 11 (address 0x0) in vkCmdCopyQueryPoolResults (command 72 of 76 ...) on device 26
 * (steamwebhelper ...)', six times in one session, each a zink web-helper device; the copy came right after
 * vkCmdWriteTimestamp, vkCmdEndRendering). The line could not say what the copy was given.
 * A timestamp pool of 4 queries and a 32-byte host-visible buffer; one command buffer resets the pool, writes
 * timestamps 0 and 1 and copies them (64-bit, WAIT) to offset 0, stride 8.
 *   lost  that copy only; with VKBRIDGE_TEST_CRASH_CMD=vkCmdCopyQueryPoolResults the server's driver call faults
 *         (server_crashctx.c): the device must be lost (the script reads what the crash line says about the copy)
 *   bad   first two copies the spec does not allow, then the valid one: queries 3..4 of the 4 (past the pool), and
 *         queries 0..1 to offset 24 of the 32 bytes (past the buffer). The server must leave both out (never on a
 *         driver: run only after the script saw the server's check is on) and the valid one must give its values;
 *         the word at offset 24 must keep its sentinel
 *   ok    the valid copy only: two timestamps, the second not before the first
 *
 *   cc -O2 -Wall -Ithird_party/Vulkan-Headers-1.4.341/include -o host/out/qcopy_check tests/qcopy_check.c -ldl
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkDevice dev;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties);
I(vkCreateDevice); I(vkGetDeviceProcAddr); I(vkGetDeviceQueue); I(vkCreateQueryPool); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements);
I(vkAllocateMemory); I(vkBindBufferMemory); I(vkMapMemory); I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer);
I(vkEndCommandBuffer); I(vkCmdResetQueryPool); I(vkCmdWriteTimestamp); I(vkCmdCopyQueryPoolResults); I(vkCmdPipelineBarrier);
I(vkQueueSubmit); I(vkDeviceWaitIdle);
#undef I

#define FAILED(...)                                                                                                    \
    do {                                                                                                               \
        printf("FAILED: " __VA_ARGS__);                                                                                \
        printf("\n");                                                                                                  \
        return 1;                                                                                                      \
    } while (0)

#define SENTINEL 0x5151515151515151ull

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "ok";
    int lost_mode = !strcmp(mode, "lost"), bad_mode = !strcmp(mode, "bad");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) FAILED("loader: %s", dlerror());
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-qcopy-check", 1, "mesa zink", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) FAILED("vkCreateInstance");
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkGetPhysicalDeviceMemoryProperties);
    G(vkCreateDevice); G(vkGetDeviceProcAddr);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) FAILED("no physical device");
    uint32_t nq = 16, qfam;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq && !((qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) && qp[qfam].timestampValidBits); qfam++) {}
    if (qfam == nq) FAILED("no graphics queue with timestamps");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) FAILED("vkCreateDevice");
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkCreateQueryPool); G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory);
    G(vkBindBufferMemory); G(vkMapMemory); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer);
    G(vkEndCommandBuffer); G(vkCmdResetQueryPool); G(vkCmdWriteTimestamp); G(vkCmdCopyQueryPoolResults); G(vkCmdPipelineBarrier);
    G(vkQueueSubmit); G(vkDeviceWaitIdle);
#undef G
    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);
    VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 4, 0};
    VkQueryPool pool;
    if (vkCreateQueryPool(dev, &qpi, NULL, &pool)) FAILED("vkCreateQueryPool");
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 32, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE,
                              0, NULL};
    VkBuffer buf;
    if (vkCreateBuffer(dev, &bci, NULL, &buf)) FAILED("vkCreateBuffer");
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t mt = 0;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    while (mt < mp.memoryTypeCount && !((mr.memoryTypeBits & (1u << mt)) && (mp.memoryTypes[mt].propertyFlags & want) == want)) mt++;
    if (mt == mp.memoryTypeCount) FAILED("no host-visible coherent memory for the buffer");
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt};
    VkDeviceMemory mem;
    void *map = NULL;
    if (vkAllocateMemory(dev, &mai, NULL, &mem) || vkBindBufferMemory(dev, buf, mem, 0) || vkMapMemory(dev, mem, 0, 32, 0, &map) || !map)
        FAILED("buffer memory");
    volatile uint64_t *v = map;
    for (int i = 0; i < 4; i++) v[i] = SENTINEL;
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    VkCommandPool cp;
    if (vkCreateCommandPool(dev, &cpi, NULL, &cp)) FAILED("vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    if (vkAllocateCommandBuffers(dev, &cai, &cb)) FAILED("vkAllocateCommandBuffers");
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    if (vkBeginCommandBuffer(cb, &bi)) FAILED("vkBeginCommandBuffer");
    vkCmdResetQueryPool(cb, pool, 0, 4);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, 0);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, 1);
    const VkQueryResultFlags fl = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT;
    if (bad_mode) {
        vkCmdCopyQueryPoolResults(cb, pool, 3, 2, buf, 0, 8, fl);  /* queries 3..4 of 4 */
        vkCmdCopyQueryPoolResults(cb, pool, 0, 2, buf, 24, 8, fl); /* bytes 24..40 of 32 */
    }
    vkCmdCopyQueryPoolResults(cb, pool, 0, 2, buf, 0, 8, fl);
    VkMemoryBarrier host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
    VkResult re = vkEndCommandBuffer(cb), rs = VK_ERROR_UNKNOWN, rw = VK_ERROR_UNKNOWN;
    if (re == VK_SUCCESS) {
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        rs = vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    }
    rw = vkDeviceWaitIdle(dev);
    if (lost_mode) {
        int lost = re == VK_ERROR_DEVICE_LOST || rs == VK_ERROR_DEVICE_LOST || rw == VK_ERROR_DEVICE_LOST;
        printf("%s the device is lost after the faulting copy (end %d, submit %d, wait idle %d)\n", lost ? "PASS" : "FAIL", re, rs, rw);
        return lost ? 0 : 1;
    }
    if (re || rs || rw) FAILED("the command buffer did not run (end %d, submit %d, wait idle %d)", re, rs, rw);
    uint64_t t0 = v[0], t1 = v[1], w3 = v[3];
    int vals = t0 != SENTINEL && t1 != SENTINEL && t1 >= t0;
    int kept = !bad_mode || w3 == SENTINEL;
    printf("%s %s: timestamps %llu, %llu (%s); the word at offset 24 %s\n", vals && kept ? "PASS" : "FAIL", mode, (unsigned long long)t0,
           (unsigned long long)t1, vals ? "written, in order" : "NOT right", w3 == SENTINEL ? "kept its sentinel" : "was written");
    return vals && kept ? 0 : 1;
}
