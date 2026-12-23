/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * cballoc_check: vkAllocateCommandBuffers round trips of Elden Ring's loader threads (command buffer allocation; ER LoadProcess_M1-5 waited
 * 1.0-1.27 s of every 10.7 s for 184-211 allocates a thread, 4.8-6.2 ms each in the drop windows, the ordered wait behind the
 * process's queued replays; vkbridge-client.log:642-645 of a player log). The shape: NTHREADS loader threads, each with its own pool,
 * allocate one command buffer at a time, record a vkCmdFillBuffer into a host-visible buffer (a word of its own), end, submit; while a
 * load thread keeps submitting vkCmdCopyBufferToImage uploads (the queue the order wait sits behind). Then:
 *   phase 1  the loaders (primary allocates; a secondary one in 16 run through vkCmdExecuteCommands; some freed on the way)
 *   phase 2  lifetimes: 40 allocates, frees from the middle, 20 more, vkResetCommandPool (release resources), all re-recorded and
 *            run again, the pool destroyed with everything live
 *   phase 3  pool churn (create, allocate 1/3/8, destroy; 400 times): the client's memory must not grow
 * Lines: "T allocs N", "T sync_per_alloc <ms>" (wall of the allocate call, the mean over phase 1), "T rss_growth_kb", "OK"/"FAILED".
 * Round trips are counted by the shell from VKBRIDGE_STATS (host/cballoc_test.sh). VKB_CBALLOC_LIMIT_MS (default 0.2): the bound
 * the mean must stay under.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
static int errors;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceQueueFamilyProperties);
I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr); I(vkDestroyInstance); I(vkGetDeviceQueue);
I(vkCreateCommandPool); I(vkDestroyCommandPool); I(vkResetCommandPool); I(vkAllocateCommandBuffers); I(vkFreeCommandBuffers);
I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkResetCommandBuffer); I(vkQueueSubmit); I(vkCreateFence); I(vkDestroyFence);
I(vkWaitForFences); I(vkResetFences); I(vkDeviceWaitIdle); I(vkDestroyDevice); I(vkCreateImage); I(vkDestroyImage);
I(vkGetImageMemoryRequirements); I(vkCreateBuffer); I(vkDestroyBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory);
I(vkFreeMemory); I(vkBindImageMemory); I(vkBindBufferMemory); I(vkMapMemory); I(vkUnmapMemory); I(vkCmdFillBuffer);
I(vkCmdPipelineBarrier); I(vkCmdCopyBufferToImage); I(vkCmdExecuteCommands);
#undef I

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void bad(const char *fmt, int a, int b)
{
    printf("FAIL ");
    printf(fmt, a, b);
    printf("\n");
    fflush(stdout);
    __atomic_add_fetch(&errors, 1, __ATOMIC_RELAXED);
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

#define NTHREADS 4
#define NALLOC 192
#define NWORDS (NTHREADS * NALLOC + 64)
static VkBuffer wbuf;
static volatile uint32_t *words; /* host-visible, coherent */
static volatile int stop_load;
static uint64_t load_submits;
static VkBuffer lsrc;

static void submit_fence(VkCommandBuffer cb, VkFence f)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
    pthread_mutex_lock(&qlock);
    VkResult r = vkQueueSubmit(queue, 1, &si, f);
    pthread_mutex_unlock(&qlock);
    if (r) bad("vkQueueSubmit %d (%d)", r, 0);
}

static void *loader(void *arg)
{
    (void)arg;
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D, ci.format = VK_FORMAT_R8G8B8A8_UNORM, ci.extent = (VkExtent3D){1024, 1024, 1};
    ci.mipLevels = 1, ci.arrayLayers = 1, ci.samples = VK_SAMPLE_COUNT_1_BIT, ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImage img[4];
    VkDeviceMemory mem[4];
    for (int i = 0; i < 4; i++) {
        vkCreateImage(dev, &ci, NULL, &img[i]);
        VkMemoryRequirements r;
        vkGetImageMemoryRequirements(dev, img[i], &r);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, mem_type(r.memoryTypeBits, 0)};
        vkAllocateMemory(dev, &ai, NULL, &mem[i]);
        vkBindImageMemory(dev, img[i], mem[i], 0);
    }
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    enum { RING = 4 };
    const char *fe = getenv("VKB_CBALLOC_FILLS");
    int FILLS = fe ? atoi(fe) : 20000;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, RING};
    VkCommandBuffer cbs[RING];
    vkAllocateCommandBuffers(dev, &cai, cbs);
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    vkCreateFence(dev, &fi, NULL, &fence);
    /* ER's drop windows: 46k render passes and 15k b2i copies a 10 s sit in the process's replay queue; the loaders' sync calls wait
     * behind it. Here: long recordings (VKB_CBALLOC_FILLS commands + 4 uploads), 4 in flight, a wait only every 4th submit. */
    for (int round = 0; !stop_load; round++) {
        VkCommandBuffer cb = cbs[round % RING];
        if (round >= RING && round % RING == 0) {
            vkWaitForFences(dev, 1, &fence, VK_TRUE, 20000000000ull);
            vkResetFences(dev, 1, &fence);
        }
        if (round >= RING) vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bi);
        for (int k = 0; k < 4; k++) {
            VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img[k],
                                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
            VkBufferImageCopy rg = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {1024, 1024, 1}};
            vkCmdCopyBufferToImage(cb, lsrc, img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        }
        for (int k = 0; k < FILLS; k++) vkCmdFillBuffer(cb, wbuf, (VkDeviceSize)(NWORDS - 8) * 4, 4, (uint32_t)k);
        vkEndCommandBuffer(cb);
        submit_fence(cb, round % RING == RING - 1 ? fence : VK_NULL_HANDLE);
        load_submits++;
    }
    vkDeviceWaitIdle(dev);
    return NULL;
}

/* one primary: begin, fill word `w` with `val`, end */
static void record_fill(VkCommandBuffer cb, uint32_t w, uint32_t val, VkCommandBuffer sec)
{
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    vkCmdFillBuffer(cb, wbuf, (VkDeviceSize)w * 4, 4, val);
    if (sec) vkCmdExecuteCommands(cb, 1, &sec);
    vkEndCommandBuffer(cb);
}

static double alloc_ms[NTHREADS];
static int alloc_n[NTHREADS];

static void *worker(void *arg)
{
    int t = (int)(intptr_t)arg;
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    vkCreateFence(dev, &fi, NULL, &fence);
    VkCommandBuffer live[NALLOC];
    int nlive = 0, pending_free = 0;
    for (int i = 0; i < NALLOC; i++) {
        uint32_t w = (uint32_t)(t * NALLOC + i);
        int secondary = i % 16 == 15;
        VkCommandBuffer cb, sec = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        double t0 = now_ms();
        VkResult r = vkAllocateCommandBuffers(dev, &cai, &cb);
        alloc_ms[t] += now_ms() - t0;
        alloc_n[t]++;
        if (r) { bad("thread %d: vkAllocateCommandBuffers %d", t, r); return NULL; }
        if (secondary) {
            cai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
            t0 = now_ms();
            r = vkAllocateCommandBuffers(dev, &cai, &sec);
            alloc_ms[t] += now_ms() - t0;
            alloc_n[t]++;
            if (r) { bad("thread %d: secondary allocate %d", t, r); return NULL; }
            VkCommandBufferInheritanceInfo ii = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &ii};
            vkBeginCommandBuffer(sec, &bi);
            vkCmdFillBuffer(sec, wbuf, (VkDeviceSize)(NTHREADS * NALLOC + t) * 4, 4, 0xC0DE0000u + (uint32_t)t);
            vkEndCommandBuffer(sec);
        }
        record_fill(cb, w, 0xA5000000u + w, sec);
        submit_fence(cb, i % 8 == 7 ? fence : VK_NULL_HANDLE); /* one fence per 8 submits, never on pending work */
        live[nlive++] = cb;
        if (sec) live[nlive++] = sec;
        /* every 8 rounds: wait, then free the three oldest (the middle of the pool's list stays) */
        if (i % 8 == 7) {
            vkWaitForFences(dev, 1, &fence, VK_TRUE, 20000000000ull);
            vkResetFences(dev, 1, &fence);
            VkCommandBuffer fr[3] = {live[0], live[1], live[2]};
            vkFreeCommandBuffers(dev, pool, 3, fr);
            memmove(live, live + 3, (size_t)(nlive - 3) * sizeof(*live));
            nlive -= 3;
            pending_free += 3;
        }
    }
    /* the pool is reset and destroyed with live buffers: no frees at all for what is left */
    vkResetCommandPool(dev, pool, 0);
    vkDestroyFence(dev, fence, NULL);
    vkDestroyCommandPool(dev, pool, NULL);
    (void)pending_free;
    return NULL;
}

static long rss_kb(void)
{
    long a = 0, b = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) {
        if (fscanf(f, "%ld %ld", &a, &b) != 2) b = 0;
        fclose(f);
    }
    return b * (sysconf(_SC_PAGESIZE) / 1024);
}

static void phase2(void)
{
    enum { N = 40 };
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    vkCreateFence(dev, &fi, NULL, &fence);
    VkCommandBuffer cb[N + 20];
    int n = 0;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    for (int i = 0; i < N; i++) if (vkAllocateCommandBuffers(dev, &cai, &cb[n])) bad("phase2 alloc %d (%d)", i, 0); else n++;
    VkCommandBuffer fr[20];
    for (int i = 0; i < 20; i++) fr[i] = cb[5 + i];
    vkFreeCommandBuffers(dev, pool, 20, fr);
    memmove(cb + 5, cb + 25, (size_t)(n - 25) * sizeof(*cb));
    n -= 20;
    cai.commandBufferCount = 20; /* a count > 1: from what the pool keeps, or more */
    if (vkAllocateCommandBuffers(dev, &cai, &cb[n])) bad("phase2 alloc x20 (%d,%d)", 0, 0); else n += 20;
    if (n != N) bad("phase2: %d buffers (want 40) %d", n, 0);
    uint32_t base = NTHREADS * NALLOC + 8;
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < n; i++) record_fill(cb[i], base + (uint32_t)i % 16, 0x5E000000u + (uint32_t)(round * 100 + i), VK_NULL_HANDLE);
        for (int i = 0; i < n; i++) {
            submit_fence(cb[i], i == n - 1 ? fence : VK_NULL_HANDLE);
        }
        vkWaitForFences(dev, 1, &fence, VK_TRUE, 20000000000ull);
        vkResetFences(dev, 1, &fence);
        vkDeviceWaitIdle(dev);
        /* word base+k holds the last i with i % 16 == k: (n-1) - ((n-1-k) % 16) ... recomputed */
        for (int k = 0; k < 16; k++) {
            int last = -1;
            for (int i = 0; i < n; i++) if (i % 16 == k) last = i;
            uint32_t want = 0x5E000000u + (uint32_t)(round * 100 + last);
            if (words[base + k] != want) bad("phase2 round %d: word %d wrong", round, k);
        }
        if (round == 0) vkResetCommandPool(dev, pool, VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT);
    }
    vkDestroyFence(dev, fence, NULL);
    vkDestroyCommandPool(dev, pool, NULL); /* everything still live */
}

static void phase3(long *growth)
{
    static const uint32_t counts[3] = {1, 3, 8};
    long r0 = 0;
    for (int it = 0; it < 400; it++) {
        if (it == 100) r0 = rss_kb();
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
        VkCommandPool pool;
        vkCreateCommandPool(dev, &pci, NULL, &pool);
        for (int k = 0; k < 3; k++) {
            VkCommandBuffer cbs[8];
            VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, counts[k]};
            if (vkAllocateCommandBuffers(dev, &cai, cbs)) bad("phase3 alloc %d (%d)", it, 0);
        }
        vkDestroyCommandPool(dev, pool, NULL);
    }
    *growth = rss_kb() - r0;
}

int main(int argc, char **argv)
{
    int loaders_only = argc > 1 && !strcmp(argv[1], "loaders"); /* phase 1 only: its round trips are counted from the client's stats */
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: loader: %s\n", dlerror());
        return 2;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-cballoc-check", 1, "vkbridge", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAILED: vkCreateInstance\n");
        return 1;
    }
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceProperties); G(vkGetPhysicalDeviceQueueFamilyProperties);
    G(vkGetPhysicalDeviceMemoryProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr); G(vkDestroyInstance);
#undef G
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAILED: no physical device\n");
        return 1;
    }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAILED: vkCreateDevice\n");
        return 1;
    }
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkCreateCommandPool); G(vkDestroyCommandPool); G(vkResetCommandPool); G(vkAllocateCommandBuffers);
    G(vkFreeCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer); G(vkResetCommandBuffer); G(vkQueueSubmit);
    G(vkCreateFence); G(vkDestroyFence); G(vkWaitForFences); G(vkResetFences); G(vkDeviceWaitIdle); G(vkDestroyDevice);
    G(vkCreateImage); G(vkDestroyImage); G(vkGetImageMemoryRequirements); G(vkCreateBuffer); G(vkDestroyBuffer);
    G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkFreeMemory); G(vkBindImageMemory); G(vkBindBufferMemory);
    G(vkMapMemory); G(vkUnmapMemory); G(vkCmdFillBuffer); G(vkCmdPipelineBarrier); G(vkCmdCopyBufferToImage); G(vkCmdExecuteCommands);
#undef G
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    /* the words the command buffers fill (host visible, coherent), and the upload source */
    VkDeviceSize wsz = (VkDeviceSize)NWORDS * 4, lsz = 4u << 20;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, wsz, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    vkCreateBuffer(dev, &bci, NULL, &wbuf);
    bci.size = lsz, bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    vkCreateBuffer(dev, &bci, NULL, &lsrc);
    VkMemoryRequirements wr, lr;
    vkGetBufferMemoryRequirements(dev, wbuf, &wr);
    vkGetBufferMemoryRequirements(dev, lsrc, &lr);
    VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkDeviceMemory wm, lm;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, wr.size, mem_type(wr.memoryTypeBits, hv)};
    vkAllocateMemory(dev, &ai, NULL, &wm);
    ai.allocationSize = lr.size, ai.memoryTypeIndex = mem_type(lr.memoryTypeBits, 0);
    vkAllocateMemory(dev, &ai, NULL, &lm);
    vkBindBufferMemory(dev, wbuf, wm, 0);
    vkBindBufferMemory(dev, lsrc, lm, 0);
    void *p;
    vkMapMemory(dev, wm, 0, wsz, 0, &p);
    words = p;
    memset(p, 0, wsz);
    printf("cballoc: %d loader threads x %d primaries, load thread: b2i uploads\n", NTHREADS, NALLOC);
    fflush(stdout);

    pthread_t lt, wt[NTHREADS];
    pthread_create(&lt, NULL, loader, NULL);
    usleep(300000);
    double t0 = now_ms();
    for (int i = 0; i < NTHREADS; i++) pthread_create(&wt[i], NULL, worker, (void *)(intptr_t)i);
    for (int i = 0; i < NTHREADS; i++) pthread_join(wt[i], NULL);
    double wall = now_ms() - t0;
    stop_load = 1;
    pthread_join(lt, NULL);
    vkDeviceWaitIdle(dev);
    double tot = 0;
    int cnt = 0;
    for (int i = 0; i < NTHREADS; i++) tot += alloc_ms[i], cnt += alloc_n[i];
    for (int t = 0; t < NTHREADS; t++)
        for (int i = 0; i < NALLOC; i++) {
            uint32_t w = (uint32_t)(t * NALLOC + i);
            if (words[w] != 0xA5000000u + w) bad("phase1: word %d = wrong (%d)", (int)w, (int)words[w]);
        }
    for (int t = 0; t < NTHREADS; t++)
        if (words[NTHREADS * NALLOC + t] != 0xC0DE0000u + (uint32_t)t) bad("phase1: secondary word %d wrong (%d)", t, 0);
    long growth = 0;
    if (!loaders_only) {
        phase2();
        phase3(&growth);
    }
    double per = cnt ? tot / cnt : 1e9;
    printf("T allocs %d\nT sync_per_alloc %.3f\nT wall_ms %.1f load_submits %llu\nT rss_growth_kb %ld\nT errors %d\n", cnt, per, wall,
           (unsigned long long)load_submits, growth, errors);
    vkUnmapMemory(dev, wm);
    vkDeviceWaitIdle(dev);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    const char *lim = getenv("VKB_CBALLOC_LIMIT_MS");
    double limit = lim ? atof(lim) : 0.2;
    if (errors) {
        printf("FAILED: %d errors (correctness)\n", errors);
        return 1;
    }
    if (growth > 4096) {
        printf("FAILED: client memory grew %ld KB over 300 pool cycles (limit 4096)\n", growth);
        return 1;
    }
    if (per > limit) {
        printf("FAILED: sync time per vkAllocateCommandBuffers %.3f ms > %.2f ms\n", per, limit);
        return 1;
    }
    printf("OK: sync time per vkAllocateCommandBuffers %.3f ms <= %.2f ms\n", per, limit);
    return 0;
}
