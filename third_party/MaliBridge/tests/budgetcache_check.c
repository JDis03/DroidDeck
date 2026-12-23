/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * budgetcache_check: vkGetPhysicalDeviceMemoryProperties2 with VkPhysicalDeviceMemoryBudgetPropertiesEXT, as UE's D3D12 RHI
 * (QueryVideoMemoryInfo through vkd3d-proton) and DXVK ask it many times a frame. Prints, for host/budgetcache_test.sh:
 *   burst: <n> calls, <us> us each          a burst of budget queries, the mean time per call
 *   alloc: heap <h> usage <+MB> at once     the device-local heap's usage right after a 64 MB vkAllocateMemory, against
 *                                           the query just before it
 *   free: heap <h> usage <-MB> at once      the same after its vkFreeMemory
 *   refresh: <us> us after <ms> ms idle (burst median <us> us)  the first query after a pause
 *   cap: budget <= heap size <0|1>          every heap's budget at most the heap's size the app is shown
 * "OK: ..." last; "SKIP: ..." when the device has no VK_EXT_memory_budget.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static PFN_vkGetPhysicalDeviceMemoryProperties2 props2;
static VkPhysicalDevice pd;

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static void query(VkPhysicalDeviceMemoryBudgetPropertiesEXT *b, VkPhysicalDeviceMemoryProperties2 *mp)
{
    memset(b, 0, sizeof(*b));
    b->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
    memset(mp, 0, sizeof(*mp));
    mp->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    mp->pNext = b;
    props2(pd, mp);
}

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 2000;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: loader\n");
        return 2;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
    PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    const char *eng = getenv("BCC_ENGINE"); /* "DXVK": the bridge's own budget where the driver has none (host/budgetcache_test.sh 6) */
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-budgetcache-check", 1, eng ? eng : "check", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (ci(&ici, NULL, &inst)) {
        printf("FAILED: vkCreateInstance\n");
        return 1;
    }
    PFN_vkEnumeratePhysicalDevices epd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkEnumerateDeviceExtensionProperties ede = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice cdev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    props2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)gipa(inst, "vkGetPhysicalDeviceMemoryProperties2");
    uint32_t c = 1;
    if (epd(inst, &c, &pd) < 0 || !c) {
        printf("FAILED: no physical device\n");
        return 1;
    }
    uint32_t ne = 0;
    ede(pd, NULL, &ne, NULL);
    VkExtensionProperties *ex = calloc(ne ? ne : 1, sizeof(*ex));
    ede(pd, NULL, &ne, ex);
    int has = 0;
    for (uint32_t i = 0; i < ne; i++) has |= !strcmp(ex[i].extensionName, "VK_EXT_memory_budget");
    if (!has) {
        printf("SKIP: no VK_EXT_memory_budget\n");
        return 0;
    }
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b;
    VkPhysicalDeviceMemoryProperties2 mp;
    query(&b, &mp);
    /* the burst */
    double *t = calloc(n, sizeof(double)), t0 = now_us();
    for (int i = 0; i < n; i++) {
        double a = now_us();
        query(&b, &mp);
        t[i] = now_us() - a;
    }
    double mean = (now_us() - t0) / n;
    qsort(t, n, sizeof(double), cmp_d);
    double med = t[n / 2];
    printf("burst: %d calls, %.2f us each (median %.2f)\n", n, mean, med);
    /* an allocation in the device-local heap */
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    const char *en[] = {"VK_EXT_memory_budget"};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 1, en, NULL};
    VkDevice dev;
    if (cdev(pd, &dci, NULL, &dev)) {
        printf("FAILED: vkCreateDevice\n");
        return 1;
    }
    PFN_vkAllocateMemory am = (PFN_vkAllocateMemory)gdpa(dev, "vkAllocateMemory");
    PFN_vkFreeMemory fm = (PFN_vkFreeMemory)gdpa(dev, "vkFreeMemory");
    PFN_vkDestroyDevice dd = (PFN_vkDestroyDevice)gdpa(dev, "vkDestroyDevice");
    uint32_t mt = 0;
    for (uint32_t i = 0; i < mp.memoryProperties.memoryTypeCount; i++)
        if (mp.memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            mt = i;
            break;
        }
    uint32_t h = mp.memoryProperties.memoryTypes[mt].heapIndex;
    const VkDeviceSize sz = 64ull << 20;
    query(&b, &mp);
    VkDeviceSize u0 = b.heapUsage[h];
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, sz, mt};
    VkDeviceMemory mem;
    if (am(dev, &ai, NULL, &mem)) {
        printf("FAILED: vkAllocateMemory\n");
        return 1;
    }
    query(&b, &mp);
    VkDeviceSize u1 = b.heapUsage[h];
    printf("alloc: heap %u usage %+.1f MB at once\n", h, ((double)u1 - (double)u0) / 1048576.0);
    fm(dev, mem, NULL);
    query(&b, &mp);
    VkDeviceSize u2 = b.heapUsage[h];
    printf("free: heap %u usage %+.1f MB at once\n", h, ((double)u2 - (double)u1) / 1048576.0);
    /* the first query after a pause longer than any snapshot age */
    struct timespec ps = {0, 300 * 1000000};
    nanosleep(&ps, NULL);
    double a = now_us();
    query(&b, &mp);
    printf("refresh: %.2f us after 300 ms idle (burst median %.2f us)\n", now_us() - a, med);
    int capok = 1;
    for (uint32_t i = 0; i < mp.memoryProperties.memoryHeapCount; i++)
        if (b.heapBudget[i] > mp.memoryProperties.memoryHeaps[i].size) capok = 0;
    printf("cap: budget <= heap size %d\n", capok);
    dd(dev, NULL);
    printf("OK: done\n");
    return 0;
}
