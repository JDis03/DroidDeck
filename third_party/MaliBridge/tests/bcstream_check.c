/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * bcstream_check: the synchronous calls of one streamed BC texture, as vkd3d-proton makes them when an area streams in (RE8 on Mali:
 * vkCreateImageView 2.3-3.3 ms each on arrival; BC streaming). One worker thread creates N BC textures (BC7/BC1/BC3, vkd3d's
 * usage and pNext chain): vkGetDeviceImageMemoryRequirements, vkCreateImage, vkGetImageMemoryRequirements2 x2 (one with the dedicated
 * hint), vkAllocateMemory, vkBindImageMemory, vkCreateImageView. Every call is timed on the worker (wall time, order wait included):
 *   bcstream_check alone   nothing else running
 *   bcstream_check load    another thread keeps submitting vkCmdCopyBufferToImage uploads of BC data (the arrival shape)
 * Lines: "S <stage> <n> <total ms> <mean ms> <max ms>", "T sync_per_texture <ms>" (devreq + create + 2 requirements + view),
 * "T rt_per_texture <n>" is counted by the shell from VKBRIDGE_STATS; then "OK" / "FAILED: sync per texture X ms > LIMIT ms".
 * VKB_BCSTREAM_LIMIT_MS (default 0.5) is the bound the sync time per texture must stay under.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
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
static int failures, checks;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceQueueFamilyProperties);
I(vkGetPhysicalDeviceMemoryProperties); I(vkGetPhysicalDeviceFormatProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
I(vkDestroyInstance); I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkDestroyCommandPool); I(vkAllocateCommandBuffers);
I(vkFreeCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkQueueSubmit); I(vkCreateFence); I(vkDestroyFence);
I(vkWaitForFences); I(vkDeviceWaitIdle); I(vkDestroyDevice); I(vkCreateImage); I(vkDestroyImage); I(vkGetImageMemoryRequirements);
I(vkGetImageMemoryRequirements2); I(vkCreateBuffer); I(vkDestroyBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory);
I(vkFreeMemory); I(vkBindImageMemory); I(vkBindBufferMemory); I(vkMapMemory); I(vkUnmapMemory); I(vkCmdFillBuffer);
I(vkCmdPipelineBarrier); I(vkCmdCopyBufferToImage); I(vkCmdCopyImageToBuffer);
I(vkGetPhysicalDeviceMemoryProperties2); I(vkGetDeviceImageMemoryRequirementsKHR); I(vkGetDeviceBufferMemoryRequirementsKHR);
#undef I
static int with_m4; /* queries mode: VK_KHR_maintenance4 on the device */

static void judge(const char *what, int ok, const char *fmt, ...)
{
    char extra[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(extra, sizeof(extra), fmt, ap);
    va_end(ap);
    checks++;
    if (!ok) failures++;
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", what, extra);
    fflush(stdout);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static VkImageCreateInfo image_ci(VkFormat f, uint32_t w, uint32_t h, uint32_t mips)
{
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = (VkExtent3D){w, h, 1};
    ci.mipLevels = mips;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return ci;
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if (bits & (1u << i)) return i;
    return UINT32_MAX;
}

static PFN_vkCreateImageView vkCreateImageView;
static PFN_vkDestroyImageView vkDestroyImageView;
static PFN_vkResetCommandBuffer vkResetCommandBuffer;
static PFN_vkResetFences vkResetFences;
static VkCommandPool pool_a;

enum { ST_DEVREQ, ST_CREATE, ST_REQ2A, ST_REQ2B, ST_ALLOC, ST_BIND, ST_VIEW, ST_N };
static const char *const st_name[ST_N] = {"devreq", "create", "req2_plain", "req2_dedicated", "alloc", "bind", "view"};
static double st_tot[ST_N], st_max[ST_N];
static int st_cnt[ST_N];

static void note(int s, double t0)
{
    double d = now_ms() - t0;
    st_tot[s] += d;
    st_cnt[s]++;
    if (d > st_max[s]) st_max[s] = d;
}

#define NTEX 200
static volatile int stop_load;
static uint64_t load_submits;

/* the arrival's uploads: b2i copies of BC7 data into a few resident images, back to back */
static void *loader(void *arg)
{
    (void)arg;
    VkImageCreateInfo ci = image_ci(VK_FORMAT_BC7_UNORM_BLOCK, 512, 512, 10);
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
    VkDeviceSize ssz = 512 * 512 * 2;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, ssz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer sb;
    vkCreateBuffer(dev, &bci, NULL, &sb);
    VkMemoryRequirements br;
    vkGetBufferMemoryRequirements(dev, sb, &br);
    VkDeviceMemory sm;
    VkMemoryAllocateInfo bai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, br.size, mem_type(br.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
    vkAllocateMemory(dev, &bai, NULL, &sm);
    vkBindBufferMemory(dev, sb, sm, 0);
    void *p;
    vkMapMemory(dev, sm, 0, ssz, 0, &p);
    for (VkDeviceSize i = 0; i < ssz; i++) ((uint8_t *)p)[i] = (uint8_t)(i * 2654435761u >> 13);
    vkUnmapMemory(dev, sm);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool_a, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    vkCreateFence(dev, &fi, NULL, &fence);
    for (int round = 0; !stop_load; round++) {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bi);
        for (int k = 0; k < 4; k++) {
            VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img[k],
                                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 10, 0, 1}};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
            VkBufferImageCopy rg[10];
            uint32_t w = 512, off = 0;
            for (int m = 0; m < 10; m++, w = w > 4 ? w / 2 : 4) {
                rg[m] = (VkBufferImageCopy){off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)m, 0, 1}, {0, 0, 0}, {w, w, 1}};
                off += (w / 4) * (w / 4) * 16;
            }
            vkCmdCopyBufferToImage(cb, sb, img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 10, rg);
        }
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
        vkQueueSubmit(queue, 1, &si, fence);
        vkWaitForFences(dev, 1, &fence, VK_TRUE, 20000000000ull);
        vkResetFences(dev, 1, &fence);
        vkResetCommandBuffer(cb, 0);
        load_submits++;
    }
    vkDeviceWaitIdle(dev);
    return NULL;
}

typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; } tex;

/* one streamed texture, the way vkd3d-proton makes it */
static int stream_one(int i, tex *t, int m4)
{
    static const VkFormat fmts[3] = {VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK};
    static const VkFormat fmts_srgb[3] = {VK_FORMAT_BC7_SRGB_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK};
    VkFormat f = fmts[i % 3], fs = fmts_srgb[i % 3];
    uint32_t sz = 128u << (i % 4); /* 128..1024 */
    VkImageCreateInfo ci = image_ci(f, sz, sz, 5 + i % 4);
    ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkFormat list[2] = {f, fs};
    VkImageFormatListCreateInfo fl = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, 2, list};
    VkImageCompressionControlEXT cc = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT, &fl, 0, 0, NULL};
    ci.pNext = &cc;
    double t0;
    if (m4) {
        VkDeviceImageMemoryRequirements di = {VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, NULL, &ci, 0};
        VkMemoryRequirements2 r2 = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        t0 = now_ms();
        vkGetDeviceImageMemoryRequirementsKHR(dev, &di, &r2);
        note(ST_DEVREQ, t0);
    }
    t0 = now_ms();
    if (vkCreateImage(dev, &ci, NULL, &t->img)) return 0;
    note(ST_CREATE, t0);
    VkImageMemoryRequirementsInfo2 ri = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, NULL, t->img};
    VkMemoryRequirements2 a = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    t0 = now_ms();
    vkGetImageMemoryRequirements2(dev, &ri, &a);
    note(ST_REQ2A, t0);
    VkMemoryDedicatedRequirements dr = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 b = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dr};
    t0 = now_ms();
    vkGetImageMemoryRequirements2(dev, &ri, &b);
    note(ST_REQ2B, t0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, a.memoryRequirements.size, mem_type(a.memoryRequirements.memoryTypeBits, 0)};
    t0 = now_ms();
    if (vkAllocateMemory(dev, &ai, NULL, &t->mem)) return 0;
    note(ST_ALLOC, t0);
    t0 = now_ms();
    vkBindImageMemory(dev, t->img, t->mem, 0);
    note(ST_BIND, t0);
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, t->img, VK_IMAGE_VIEW_TYPE_2D, f,
                                {0, 0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, ci.mipLevels, 0, 1}};
    t0 = now_ms();
    if (vkCreateImageView(dev, &vi, NULL, &t->view)) return 0;
    note(ST_VIEW, t0);
    return 1;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "alone";
    int ntex = argc > 2 ? atoi(argv[2]) : NTEX;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: loader: %s\n", dlerror());
        return 2;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-bcstream-check", 1, "vkbridge", 1, VK_API_VERSION_1_1};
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
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceFeatures feat = {0};
    feat.textureCompressionBC = VK_TRUE;
    PFN_vkEnumerateDeviceExtensionProperties ext = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    const char *want[] = {"VK_KHR_maintenance4", "VK_EXT_image_compression_control"};
    const char *use[2];
    uint32_t nuse = 0;
    uint32_t ne = 0;
    VkExtensionProperties *ep = NULL;
    int have[2] = {0, 0};
    if (ext && ext(pd, NULL, &ne, NULL) == VK_SUCCESS && ne && (ep = calloc(ne, sizeof(*ep))) && ext(pd, NULL, &ne, ep) == VK_SUCCESS)
        for (uint32_t i = 0; i < ne; i++)
            for (int k = 0; k < 2; k++) have[k] |= !strcmp(ep[i].extensionName, want[k]);
    int m4 = have[0];
    if (m4) use[nuse++] = want[0];
    (void)have[1]; /* the chain is built either way: the bridge accepts the sType whether the driver lists it or not */
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, nuse, use, &feat};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAILED: vkCreateDevice\n");
        return 1;
    }
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer);
    G(vkQueueSubmit); G(vkCreateFence); G(vkWaitForFences); G(vkDeviceWaitIdle); G(vkDestroyDevice); G(vkCreateImage);
    G(vkDestroyImage); G(vkGetImageMemoryRequirements); G(vkGetImageMemoryRequirements2); G(vkCreateBuffer);
    G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkFreeMemory); G(vkBindImageMemory); G(vkBindBufferMemory);
    G(vkMapMemory); G(vkUnmapMemory); G(vkCmdPipelineBarrier); G(vkCmdCopyBufferToImage); G(vkGetDeviceImageMemoryRequirementsKHR);
    G(vkCreateImageView); G(vkDestroyImageView); G(vkResetCommandBuffer); G(vkResetFences);
#undef G
    if (!vkGetDeviceImageMemoryRequirementsKHR) m4 = 0;
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    vkCreateCommandPool(dev, &pci, NULL, &pool_a);
    printf("device: %s, maintenance4 %d, mode %s, %d textures\n", props.deviceName, m4, mode, ntex);
    pthread_t lt;
    int load = !strcmp(mode, "load");
    if (load) {
        pthread_create(&lt, NULL, loader, NULL);
        usleep(300000);
    }
    /* thread B (this one for the streaming): a warm-up texture first, its connection and first round trips */
    tex *ts = calloc((size_t)ntex + 1, sizeof(tex));
    stream_one(0, &ts[ntex], m4);
    memset(st_tot, 0, sizeof(st_tot)), memset(st_cnt, 0, sizeof(st_cnt)), memset(st_max, 0, sizeof(st_max));
    double t0 = now_ms();
    int made = 0;
    for (int i = 0; i < ntex; i++) made += stream_one(i, &ts[i], m4);
    double wall = now_ms() - t0;
    stop_load = 1;
    if (load) pthread_join(lt, NULL);
    double sync = 0;
    for (int s = 0; s < ST_N; s++) {
        printf("S %s %d %.2f %.3f %.3f\n", st_name[s], st_cnt[s], st_tot[s], st_cnt[s] ? st_tot[s] / st_cnt[s] : 0.0, st_max[s]);
        if (s != ST_ALLOC && s != ST_BIND) sync += st_tot[s];
    }
    double per = made ? sync / made : 1e9;
    printf("T sync_per_texture %.3f\nT wall_per_texture %.3f\nT made %d load_submits %llu\n", per, made ? wall / made : 0.0, made,
           (unsigned long long)load_submits);
    for (int i = 0; i < ntex; i++) {
        if (ts[i].view) vkDestroyImageView(dev, ts[i].view, NULL);
        if (ts[i].img) vkDestroyImage(dev, ts[i].img, NULL);
        if (ts[i].mem) vkFreeMemory(dev, ts[i].mem, NULL);
    }
    vkDeviceWaitIdle(dev);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    const char *lim = getenv("VKB_BCSTREAM_LIMIT_MS");
    double limit = lim ? atof(lim) : 0.5;
    if (made != ntex) {
        printf("FAILED: only %d of %d textures made\n", made, ntex);
        return 1;
    }
    if (per > limit) {
        printf("FAILED: sync time per streamed BC texture %.3f ms > %.2f ms (%s)\n", per, limit, mode);
        return 1;
    }
    printf("OK: sync time per streamed BC texture %.3f ms <= %.2f ms (%s)\n", per, limit, mode);
    return 0;
}
