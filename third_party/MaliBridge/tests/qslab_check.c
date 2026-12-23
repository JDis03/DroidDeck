/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * qslab_check: what the query mirror costs a process per query pool, and that pools sharing mirror memory stay right.
 * (client/query.c: each mirrored pool used to get its own VkBuffer + VkDeviceMemory + dma-buf + mmap (200 pools = 205 mappings), 512 B - 4 KB used of a
 * page; now the pools' 8-byte slots come from shared slabs.)
 * Run with an engine name that keeps the mirror (QP_ENGINE unset = "vkbridge"). One line per check, PASS/FAIL, then
 *   RESULT: pools=<n> fds_added=<f> maps_added=<m>
 * 1  N timestamp pools of 128 queries are created; the process's open fds and /proc/self/maps lines are counted before and after
 * 2  every pool gets a timestamp in query 3 (one command buffer a pool, one submit): its host read says available, WAIT or not
 * 3  a GPU reset of one pool does not touch another's results (neighbours in a slab)
 * 4  all pools are destroyed in a shuffled order and created again: the same checks pass (slots reused)
 * 5  4 threads each create / use / destroy pools 40 times
 * 6  the device is destroyed with pools still alive (no crash)
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER; /* vkQueueSubmit is externally synchronised */

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceQueueFamilyProperties);
I(vkCreateDevice); I(vkGetDeviceProcAddr); I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers);
I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkQueueSubmit); I(vkCreateFence); I(vkWaitForFences); I(vkResetFences);
I(vkCreateQueryPool); I(vkDestroyQueryPool); I(vkCmdResetQueryPool); I(vkCmdWriteTimestamp); I(vkGetQueryPoolResults);
I(vkDestroyFence); I(vkDestroyCommandPool); I(vkDestroyDevice); I(vkDeviceWaitIdle);
#undef I

static int fails;
static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) fails++;
}

static int count_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    int n = 0;
    if (!d) return -1;
    while (readdir(d)) n++;
    closedir(d);
    return n - 3; /* ., .., the DIR's own fd */
}

static int count_maps(void)
{
    FILE *f = fopen("/proc/self/maps", "r");
    int n = 0, c;
    if (!f) return -1;
    while ((c = fgetc(f)) != EOF) n += c == '\n';
    fclose(f);
    return n;
}

/* a timestamp in query 3 of pool p, then a host read of it (WAIT, then non-WAIT with availability); 1 = right */
static VkCommandPool mkpool(void)
{
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    VkCommandPool cp;
    vkCreateCommandPool(dev, &pci, NULL, &cp);
    return cp;
}

static int stamp(VkCommandPool cp, VkQueryPool p, int gpu_reset_first)
{
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    if (gpu_reset_first) vkCmdResetQueryPool(cb, p, 0, 128);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, p, 3);
    vkEndCommandBuffer(cb);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f;
    vkCreateFence(dev, &fci, NULL, &f);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
    pthread_mutex_lock(&qlock);
    vkQueueSubmit(queue, 1, &si, f);
    pthread_mutex_unlock(&qlock);
    vkWaitForFences(dev, 1, &f, VK_TRUE, UINT64_MAX);
    vkDestroyFence(dev, f, NULL);
    uint64_t v[2] = {0, 0}, w = 0;
    int ok = vkGetQueryPoolResults(dev, p, 3, 1, 8, &w, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS;
    for (int i = 0; i < 2000 && ok; i++) { /* the mirror's copy follows the end of the command buffer */
        VkResult r = vkGetQueryPoolResults(dev, p, 3, 1, 16, v, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (r == VK_SUCCESS && v[1]) break;
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    return ok && v[1] == 1 && v[0] == w;
}

static VkQueryPool newpool(void)
{
    VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 128, 0};
    VkQueryPool p = VK_NULL_HANDLE;
    vkCreateQueryPool(dev, &qpi, NULL, &p);
    return p;
}

static void *worker(void *arg)
{
    int *bad = arg;
    VkCommandPool cp = mkpool();
    for (int i = 0; i < 40; i++) {
        VkQueryPool a = newpool(), b = newpool();
        if (!stamp(cp, a, 1) || !stamp(cp, b, 1)) (*bad)++;
        vkDestroyQueryPool(dev, (i & 1) ? a : b, NULL);
        vkDestroyQueryPool(dev, (i & 1) ? b : a, NULL);
    }
    vkDestroyCommandPool(dev, cp, NULL);
    return NULL;
}

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 200;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: loader: %s\n", dlerror());
        return 2;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define G(x) x = (PFN_##x)gipa(inst, #x)
    G(vkCreateInstance);
    const char *engine = getenv("QP_ENGINE");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-qslab-check", 1, engine && *engine ? engine : "vkbridge", 1, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAILED: vkCreateInstance\n");
        return 1;
    }
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceProperties); G(vkGetPhysicalDeviceQueueFamilyProperties);
    G(vkCreateDevice); G(vkGetDeviceProcAddr);
#undef G
    uint32_t np = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &np, &pd) < 0 || !np) {
        printf("FAILED: no physical device\n");
        return 1;
    }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if ((qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) && qp[qfam].timestampValidBits) break;
    if (qfam == nq) {
        printf("FAILED: no graphics queue with timestamps\n");
        return 1;
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAILED: vkCreateDevice\n");
        return 1;
    }
#define G(x) x = (PFN_##x)vkGetDeviceProcAddr(dev, #x)
    G(vkGetDeviceQueue); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer);
    G(vkQueueSubmit); G(vkCreateFence); G(vkWaitForFences); G(vkResetFences); G(vkCreateQueryPool); G(vkDestroyQueryPool);
    G(vkCmdResetQueryPool); G(vkCmdWriteTimestamp); G(vkGetQueryPoolResults); G(vkDestroyFence); G(vkDestroyCommandPool);
    G(vkDestroyDevice); G(vkDeviceWaitIdle);
#undef G
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPool cp = mkpool();
    VkQueryPool *pools = calloc((size_t)n, sizeof(*pools));

    int fd0 = count_fds(), map0 = count_maps();
    for (int i = 0; i < n; i++) pools[i] = newpool();
    int fds = count_fds() - fd0, maps = count_maps() - map0;
    printf("RESULT: pools=%d fds_added=%d maps_added=%d\n", n, fds, maps);
    fflush(stdout);

    int bad = 0;
    for (int i = 0; i < n; i++) bad += !stamp(cp, pools[i], 0);
    check(!bad, "every pool's timestamp reads back available (WAIT and non-WAIT agree)");
    /* neighbours: a GPU reset of pool 1 leaves pool 0 and 2 ready */
    int nb = 0;
    if (n >= 3) {
        stamp(cp, pools[1], 1);
        uint64_t v[2];
        for (int k = 0; k < 3; k += 2) {
            VkResult r = vkGetQueryPoolResults(dev, pools[k], 3, 1, 16, v, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            nb += !(r == VK_SUCCESS && v[1] == 1);
        }
    }
    check(!nb, "a GPU reset of one pool leaves its neighbours' results");
    /* shuffled destroy, create again */
    for (int i = 0; i < n; i++) {
        int j = (int)(((unsigned)i * 7919u + 13u) % (unsigned)n);
        VkQueryPool t = pools[i];
        pools[i] = pools[j];
        pools[j] = t;
    }
    for (int i = 0; i < n; i++) if (i % 3) { vkDestroyQueryPool(dev, pools[i], NULL); pools[i] = VK_NULL_HANDLE; }
    for (int i = 0; i < n; i++) if (!pools[i]) pools[i] = newpool();
    bad = 0;
    for (int i = 0; i < n; i++) bad += !stamp(cp, pools[i], 1);
    check(!bad, "after destroying two thirds in shuffled order and creating again, every pool is right");
    pthread_t th[4];
    int tbad[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, worker, &tbad[i]);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    check(!(tbad[0] + tbad[1] + tbad[2] + tbad[3]), "4 threads creating, using and destroying pools");
    vkDeviceWaitIdle(dev);
    for (int i = 0; i < n; i += 2) vkDestroyQueryPool(dev, pools[i], NULL);
    vkDestroyCommandPool(dev, cp, NULL);
    vkDestroyDevice(dev, NULL); /* the odd pools are still alive: the device takes them */
    check(1, "device destroyed with pools alive");
    printf("%s\n", fails ? "FAILED" : "OK");
    return fails != 0;
}
