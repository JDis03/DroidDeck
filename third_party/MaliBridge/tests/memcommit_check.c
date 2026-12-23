/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * memcommit_check: does vkAllocateMemory take physical pages when it is called, or when they are
 * first touched? Decides whether reserved (sparse) buffers on a driver without sparse memory can be
 * backed up to their full size: if an untouched allocation costs
 * nothing, a reserved buffer of any size can be made and only the tiles a game writes are paid for.
 *
 *   memcommit_check [MB ...] [--touch]     (default 256 1024 4096)
 *
 * For each size: the system's MemAvailable and this process's RSS before, after the allocation,
 * after mapping it and writing one page (host-visible types), and, with --touch, after writing all
 * of it; then the memory is freed and MemAvailable is read once more. It prints the deltas; the
 * reading is the result (exit 0 when every allocation succeeded). Stops at the first allocation that
 * fails, which is itself a finding (the driver counts the size against a heap).
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static long long meminfo_kb(const char *key, const char *file)
{
    FILE *f = fopen(file, "r");
    char line[256];
    long long v = -1;
    size_t n = strlen(key);
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, key, n)) { v = atoll(line + n); break; }
    if (f) fclose(f);
    return v;
}

static void snap(const char *what, long long *avail0, long long *rss0)
{
    long long a = meminfo_kb("MemAvailable:", "/proc/meminfo"), r = meminfo_kb("VmRSS:", "/proc/self/status");
    printf("  %-34s MemAvailable %8lld MB (%+lld)  RSS %6lld MB (%+lld)\n", what, a >> 10, (a - *avail0) >> 10, r >> 10,
           (r - *rss0) >> 10);
    fflush(stdout);
    *avail0 = a;
    *rss0 = r;
}

int main(int argc, char **argv)
{
    unsigned long long sizes[16];
    int n = 0, touch = 0, bad = 0;
    for (int i = 1; i < argc && n < 16; i++) {
        if (!strcmp(argv[i], "--touch")) touch = 1;
        else sizes[n++] = strtoull(argv[i], NULL, 10);
    }
    if (!n) sizes[0] = 256, sizes[1] = 1024, sizes[2] = 4096, n = 3;

    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAILED: no libvulkan.so.1\n"); return 1; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "memcommit_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst)) { printf("FAILED: vkCreateInstance\n"); return 1; }
#define IP(x) PFN_##x x = (PFN_##x)gipa(inst, #x)
    IP(vkEnumeratePhysicalDevices); IP(vkGetPhysicalDeviceMemoryProperties);
    IP(vkCreateDevice); IP(vkGetDeviceProcAddr); IP(vkGetPhysicalDeviceProperties);
    uint32_t np = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &np, &pd) < 0 || !np) { printf("FAILED: no device\n"); return 1; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float prio = 1;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qi, 0, NULL, 0, NULL, NULL};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAILED: vkCreateDevice\n"); return 1; }
    PFN_vkAllocateMemory alloc = (PFN_vkAllocateMemory)vkGetDeviceProcAddr(dev, "vkAllocateMemory");
    PFN_vkFreeMemory freem = (PFN_vkFreeMemory)vkGetDeviceProcAddr(dev, "vkFreeMemory");
    PFN_vkMapMemory map = (PFN_vkMapMemory)vkGetDeviceProcAddr(dev, "vkMapMemory");
    PFN_vkUnmapMemory unmap = (PFN_vkUnmapMemory)vkGetDeviceProcAddr(dev, "vkUnmapMemory");

    /* a device-local type, and a host-visible one if it is a different one (UMA: usually the same) */
    uint32_t dl = UINT32_MAX, hv = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if (f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) continue;
        if (dl == UINT32_MAX && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) dl = i;
        if (hv == UINT32_MAX && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) hv = i;
    }
    printf("%s: %u memory types, device-local type %d, host-visible type %d\n", props.deviceName, mp.memoryTypeCount,
           dl == UINT32_MAX ? -1 : (int)dl, hv == UINT32_MAX ? -1 : (int)hv);
    uint32_t type = dl != UINT32_MAX ? dl : hv;
    int mappable = type != UINT32_MAX && (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (type == UINT32_MAX) { printf("FAILED: no usable memory type\n"); return 1; }
    printf("using type %u (%s)\n", type, mappable ? "host-visible: one page and, with --touch, all of it are written" : "not host-visible");

    for (int i = 0; i < n; i++) {
        long long a = meminfo_kb("MemAvailable:", "/proc/meminfo"), r = meminfo_kb("VmRSS:", "/proc/self/status");
        long long a_start = a;
        VkDeviceMemory m;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, sizes[i] << 20, type};
        printf("%llu MB\n", sizes[i]);
        VkResult res = alloc(dev, &ai, NULL, &m);
        if (res) { printf("  allocation refused (%d)\n", res); bad = 1; break; }
        snap("after vkAllocateMemory", &a, &r);
        if (mappable) {
            void *p = NULL;
            if (map(dev, m, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS && p) {
                snap("after vkMapMemory", &a, &r);
                ((volatile char *)p)[0] = 1;
                snap("after writing one page", &a, &r);
                if (touch) {
                    for (unsigned long long o = 0; o < (sizes[i] << 20); o += 4096) ((volatile char *)p)[o] = 1;
                    snap("after writing all of it", &a, &r);
                }
                unmap(dev, m);
            }
        }
        freem(dev, m, NULL);
        snap("after vkFreeMemory", &a, &r);
        printf("  net after free: %+lld MB\n", (a - a_start) >> 10);
    }
    printf(bad ? "FAILED: an allocation was refused\n" : "OK: read the deltas above (MemAvailable after vkAllocateMemory, untouched: a drop of ~the size means pages are taken at allocation)\n");
    return bad;
}
