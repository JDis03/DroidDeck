/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * exittrail_check: the server's exit trail (server/server_trail.c). Three child processes, each
 * with its own instance and device:
 *   refused  - buffers and memory as a game's first seconds make them, then a memory allocation
 *              far past the heap (refused by the driver: a negative VkResult), then two buffers,
 *              then _exit() with the device alive (a player's re3.exe shape: gone without a teardown)
 *   clean    - the same work without the refused allocation, then _exit() with the device alive
 *   tidy     - destroys its device and instance before it exits (no trail expected)
 * The process names (prctl) are exittrail-refused, exittrail-clean and exittrail-tidy. The suite
 * (host/run_tests.sh) checks the server log: the refused child's trail names vkAllocateMemory with
 * its negative result as the last refused request, the clean child's says none was refused, the
 * tidy child has no trail; with VKBRIDGE_EXIT_TRAIL=0 no trail line at all.
 *   exittrail_check
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static PFN_vkGetInstanceProcAddr gipa;

static int child(const char *name, int refuse, int tidy)
{
    prctl(PR_SET_NAME, name, 0, 0, 0);
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return 2;
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, name, 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst)) return 3;
#define L(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    L(vkEnumeratePhysicalDevices); L(vkGetPhysicalDeviceQueueFamilyProperties); L(vkCreateDevice); L(vkGetDeviceProcAddr);
    L(vkGetPhysicalDeviceMemoryProperties); L(vkDestroyInstance);
#undef L
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) return 4;
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return 5;
#define D(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory); D(vkBindBufferMemory); D(vkDestroyDevice); D(vkDeviceWaitIdle);
#undef D
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkDeviceSize heap = mp.memoryHeaps[mp.memoryTypes[0].heapIndex].size;
    for (int i = 0; i < 5; i++) { /* a game's first buffers */
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 1u << 20, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
        VkBuffer b;
        if (vkCreateBuffer(dev, &bci, NULL, &b)) return 6;
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, b, &mr);
        uint32_t t = 0;
        while (t < mp.memoryTypeCount && !(mr.memoryTypeBits & (1u << t))) t++;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
        VkDeviceMemory m;
        if (vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b, m, 0)) return 7;
    }
    if (refuse) {
        /* far past the heap: every driver refuses it (out of device or host memory) */
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, heap * 64 + (1ull << 40), 0};
        VkDeviceMemory m;
        VkResult r = vkAllocateMemory(dev, &ai, NULL, &m);
        if (r >= 0) {
            fprintf(stderr, "%s: an allocation of %llu bytes did not fail (%d)\n", name, (unsigned long long)ai.allocationSize, r);
            return 8;
        }
        for (int i = 0; i < 2; i++) { /* something after it, as a program that goes on a little */
            VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                      VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
            VkBuffer b;
            if (vkCreateBuffer(dev, &bci, NULL, &b)) return 9;
        }
        /* buffers are named by the client and sent without waiting (server_bufmap.c): a program that ends with them still queued
         * leaves them out of the trail; this one waits for them first, as the trail's subject is what the server ran */
        vkDeviceWaitIdle(dev);
    }
    if (tidy) {
        vkDestroyDevice(dev, NULL);
        vkDestroyInstance(inst, NULL);
    }
    fflush(NULL);
    _exit(0); /* no teardown: the server finds the device alive */
}

static int run(const char *name, int refuse, int tidy)
{
    pid_t p = fork();
    if (p < 0) return -1;
    if (!p) _exit(child(name, refuse, tidy));
    int st = 0;
    if (waitpid(p, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 100 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

int main(void)
{
    int a = run("exittrail-refused", 1, 0);
    int b = run("exittrail-clean", 0, 0);
    int c = run("exittrail-tidy", 0, 1);
    usleep(500 * 1000); /* the server's cleanup of the three */
    if (a || b || c) {
        printf("FAIL: children exited %d %d %d\n", a, b, c);
        return 1;
    }
    printf("OK: three processes (one refused allocation, one without, one that cleaned up)\n");
    return 0;
}
