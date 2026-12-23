/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * hitch_check: frames made slow on purpose, one cause each, for the per-hitch line
 * (VKBRIDGE_HITCH_MS; server/server_hitch.c, client/hitch.c). host/hitch_test.sh runs it against a
 * server of its own and checks that each long frame's line in the server's log names its cause.
 *
 *   hitch_check [--engine NAME] [--ms N] action...
 *
 * Three ordinary frames (an acquire, a barrier, a present on a headless surface), then for each
 * action one frame that does it before its present, then three ordinary frames again. Actions:
 *   compile  a compute pipeline whose stage carries the test marker (the server compiles it slowly
 *            with VKBRIDGE_TEST_CRASH_PIPELINE=slow, VKBRIDGE_TEST_SLOW_S)
 *   bc       a BC1 texture of 256x256 uploaded and waited for (with VKBRIDGE_FAKE_MISSING=bc the
 *            server converts it; VKBRIDGE_TEST_HITCH_DELAY_MS makes that slow)
 *   alloc    128 MB of device-local memory (slow with VKBRIDGE_TEST_HITCH_DELAY_MS)
 *   gate     a submit that waits for a timeline semaphore another thread signals N ms later
 *            (--ms, default 400), waited for: the GPU queue held, nothing converted
 *   gatebc   the same with a BC upload in the held submit: the GPU's wait is the conversion's
 *   sleep    N ms on the CPU, nothing else (the game's own work)
 * Prints "action <name> frame <n>" (n: the present that ends the slow frame, counted from 1, as
 * the hitch line's frame=) and "OK: ..." / "FAILED: ..." last. --engine names the instance's
 * engine (DXVK: the client's DXVK config check runs at the first present).
 *
 *   --steady MS      after the plan, ordinary frames (about 60 a second, each waited for with
 *                    vkWaitForFences) for MS ms: the frames lines' smooth windows, the wait lines
 *   --bench F R      instead of the plan: F frames of R round trips each (vkGetPipelineCacheData's
 *                    size, which the server answers) and no sleep; prints the frames' wall and CPU
 *                    time ("BENCH ..."), what the default-on statistics cost (host/hitch_test.sh)
 *   --slow-after MS  MS ms into the steady frames, each frame sleeps 90 ms instead of 16 (the fps collapses from
 *                    ~60 to ~10, under the 100-ms hitch line: host/perfdiag_test.sh's fps-collapse signal)
 *   --slow-first MS  the first MS ms of the steady frames sleep 90 ms each (~10 fps, a loading screen), then 16 ms
 *                    (host/sessioncard_test.sh: a loading phase, then gameplay)
 *   --burn           a thread named "burner" spins on the CPU for the whole run (host/perfdiag_test.sh:
 *                    a CPU-bound game thread for the per-thread CPU line and the CPU verdict)
 *   --passes         each steady frame re-records and submits (waited for) a command buffer with one render pass clearing a
 *                    2048x2048 RGBA8 target and four clearing a 16x16 one: the big pass is the GPU's costliest shape
 *                    (host/autoprof_test.sh: the self-arming GPU profile must name it)
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "smoke_spv.h"

#define TEST_CRASH_SPEC_ID 0x7E57C0DEu /* server_guard.c */

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mp;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkCreateDevice);
I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer);
I(vkCmdPipelineBarrier); I(vkQueueSubmit); I(vkCreateSemaphore); I(vkSignalSemaphore); I(vkQueueWaitIdle); I(vkDeviceWaitIdle);
I(vkCreateHeadlessSurfaceEXT); I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR); I(vkGetPhysicalDeviceSurfaceSupportKHR);
I(vkCreateSwapchainKHR); I(vkGetSwapchainImagesKHR); I(vkAcquireNextImageKHR); I(vkQueuePresentKHR); I(vkCreateFence);
I(vkWaitForFences); I(vkResetFences); I(vkCreateShaderModule); I(vkCreateDescriptorSetLayout); I(vkCreatePipelineLayout);
I(vkCreateComputePipelines); I(vkDestroyPipeline); I(vkGetPhysicalDeviceMemoryProperties); I(vkAllocateMemory); I(vkFreeMemory);
I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkBindImageMemory); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements);
I(vkBindBufferMemory); I(vkMapMemory); I(vkCmdCopyBufferToImage); I(vkResetCommandBuffer); I(vkDestroyImage); I(vkDestroyBuffer);
I(vkCreatePipelineCache); I(vkGetPipelineCacheData); I(vkCreateImageView); I(vkCreateRenderPass); I(vkCreateFramebuffer);
I(vkCmdBeginRenderPass); I(vkCmdEndRenderPass);
#undef I

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static double cpu_s(void)
{
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

/* ------------------------------------------------------------------ the gate (a held queue) */

static VkSemaphore gate;
static uint64_t gate_value;
static int hold_ms = 400;
static volatile int burn_stop;

static void *burner(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "burner");
    volatile unsigned long x = 0;
    while (!burn_stop) x++;
    return NULL;
}

static void *signal_later(void *arg)
{
    uint64_t v = (uint64_t)(uintptr_t)arg;
    usleep((useconds_t)hold_ms * 1000);
    VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, gate, v};
    vkSignalSemaphore(dev, &si);
    return NULL;
}

/* ------------------------------------------------------------------ the actions */

static VkCommandPool pool;
static VkCommandBuffer work_cb;
static VkFence work_fence;

static int compile_slow_v(uint32_t v);
static int compile_slow(void) { return compile_slow_v(1); }
/* v: the marked specialization value (any value marks it; a new value = a new pipeline the server cannot answer from its caches) */
static int compile_slow_v(uint32_t v)
{
    VkDescriptorSetLayoutBinding binds[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                             {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, binds};
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl);
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
    vkCreatePipelineLayout(dev, &plci, NULL, &pl);
    VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_smoke_comp), spv_smoke_comp};
    VkShaderModule m;
    if (vkCreateShaderModule(dev, &mci, NULL, &m)) return 0;
    static const VkSpecializationMapEntry e = {TEST_CRASH_SPEC_ID, 0, 4};
    const uint32_t one = v;
    VkSpecializationInfo spec = {1, &e, 4, &one};
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, m,
                                                 "main", &spec};
    ci.layout = pl;
    VkPipeline p;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p)) return 0;
    vkDestroyPipeline(dev, p, NULL);
    return 1;
}

/* Records a BC1 upload of 256x256 into work_cb (begun). */
static int record_bc(void)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, {256, 256, 1}, 1,
                             1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ici, NULL, &img)) return 0;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(dev, img, &r);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory im;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &im) || vkBindImageMemory(dev, img, im, 0)) return 0;
    const VkDeviceSize bytes = 64 * 64 * 8;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buf;
    if (vkCreateBuffer(dev, &bci, NULL, &buf)) return 0;
    vkGetBufferMemoryRequirements(dev, buf, &r);
    ai = (VkMemoryAllocateInfo){VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size,
                                mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory bm;
    void *ptr;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &bm) || vkBindBufferMemory(dev, buf, bm, 0) ||
        vkMapMemory(dev, bm, 0, bytes, 0, &ptr))
        return 0;
    for (VkDeviceSize i = 0; i < bytes; i++) ((unsigned char *)ptr)[i] = (unsigned char)(i * 37);
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                              {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(work_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {256, 256, 1}};
    vkCmdCopyBufferToImage(work_cb, buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    return 1; /* the image and buffer stay (a few KB each, the test is short) */
}

/* A submit of work_cb (bc: with a BC upload; gated: held until the gate opens), waited for. */
static int submit_wait(int bc, int gated)
{
    vkResetCommandBuffer(work_cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(work_cb, &bi);
    if (bc && !record_bc()) return 0;
    vkEndCommandBuffer(work_cb);
    uint64_t v = ++gate_value;
    VkPipelineStageFlags st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo ts = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 1, &v, 0, NULL};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, gated ? &ts : NULL, gated ? 1 : 0, gated ? &gate : NULL, &st, 1, &work_cb, 0, NULL};
    pthread_t th;
    if (vkQueueSubmit(queue, 1, &si, work_fence)) return 0;
    int th_on = gated && !pthread_create(&th, NULL, signal_later, (void *)(uintptr_t)v);
    if (gated && !th_on) return 0;
    VkResult r = vkWaitForFences(dev, 1, &work_fence, VK_TRUE, 30000000000ull);
    vkResetFences(dev, 1, &work_fence);
    if (th_on) pthread_join(th, NULL);
    return r == VK_SUCCESS;
}

static int alloc_big(void)
{
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, 128ull << 20, mem_type(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory m;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m)) return 0;
    vkFreeMemory(dev, m, NULL);
    return 1;
}

/* "spin": the calling thread busy for --ms (CPU); "fault": reads --ms worth of a file just dropped from the page cache
 * through a mapping (major page faults, a thread waiting for the disk); for host/hitchthreads_test.sh */
static int spin_busy(void)
{
    double end = mono_s() + hold_ms / 1000.0;
    volatile unsigned x = 0;
    while (mono_s() < end)
        for (int i = 0; i < 10000; i++) x += (unsigned)i;
    return 1;
}

static int fault_disk(void)
{
    const char *d = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof(path), "%s/hitch-fault-%d.bin", d && *d ? d : "/tmp", (int)getpid());
    size_t sz = 64ull << 20;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    unlink(path);
    char *buf = calloc(1, 1 << 20);
    for (size_t o = 0; buf && o < sz; o += 1 << 20) {
        buf[0] = (char)o;
        if (write(fd, buf, 1 << 20) != 1 << 20) break;
    }
    free(buf);
    fsync(fd);
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    volatile unsigned s = 0;
    double end = mono_s() + hold_ms / 1000.0;
    while (mono_s() < end) { /* passes until --ms: each one drops the file from the page cache and reads it again */
        posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        unsigned char *m = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m == MAP_FAILED) return close(fd), 0;
        madvise(m, sz, MADV_RANDOM); /* one page per fault, no read-ahead */
        for (size_t o = 0; o < sz && mono_s() < end; o += 4096 * 7) s += m[o];
        munmap(m, sz);
    }
    close(fd);
    return 1;
}

/* --idle-after: the CPU time (ms) the client's sampler thread (vkb-hitchsamp) has used so far; -1 when not found */
static int idle_after_ms;
static int nonstop_ms; /* --nonstop: every steady frame long (a load); the sampler's CPU over the last 3 s is printed */
static int idle_threads_stop;
static void *idle_thread(void *arg) { (void)arg; while (!__atomic_load_n(&idle_threads_stop, __ATOMIC_RELAXED)) usleep(50000); return NULL; }
static double sampler_cpu_ms(void)
{
    DIR *d = opendir("/proc/self/task");
    if (!d) return -1;
    struct dirent *e;
    double r = -1;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char p[96], b[64] = {0};
        snprintf(p, sizeof(p), "/proc/self/task/%.16s/comm", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        int ok = fgets(b, sizeof(b), f) != NULL;
        fclose(f);
        if (!ok || strncmp(b, "vkb-hitchsamp", 13)) continue;
        snprintf(p, sizeof(p), "/proc/self/task/%.16s/schedstat", e->d_name);
        f = fopen(p, "r");
        unsigned long long ns = 0;
        if (f && fscanf(f, "%llu", &ns) == 1) r = ns / 1e6;
        if (f) fclose(f);
    }
    closedir(d);
    return r;
}

/* --passes: a colour target of w x h with a render pass that clears it and a framebuffer */
typedef struct pass_target {
    VkRenderPass rp;
    VkFramebuffer fb;
    uint32_t w, h;
} pass_target;

static int make_target(uint32_t w, uint32_t h, pass_target *t)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {w, h, 1}, 1, 1,
                             VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE, 0,
                             NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ici, NULL, &img)) return 0;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(dev, img, &r);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, mem_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory m;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m) || vkBindImageMemory(dev, img, m, 0)) return 0;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {0},
                                 {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    if (vkCreateImageView(dev, &vci, NULL, &view)) return 0;
    VkAttachmentDescription ad = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sd = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar, NULL, NULL, 0, NULL};
    VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &ad, 1, &sd, 0, NULL};
    if (vkCreateRenderPass(dev, &rpci, NULL, &t->rp)) return 0;
    VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, t->rp, 1, &view, w, h, 1};
    if (vkCreateFramebuffer(dev, &fci, NULL, &t->fb)) return 0;
    t->w = w, t->h = h;
    return 1;
}

static void clear_pass(VkCommandBuffer cb, const pass_target *t)
{
    VkClearValue cv = {.color = {{0.25f, 0.5f, 0.75f, 1.0f}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, t->rp, t->fb, {{0, 0}, {t->w, t->h}}, 1, &cv};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(cb);
}

static int act(const char *a)
{
    if (!strcmp(a, "spin")) return spin_busy();
    if (!strcmp(a, "fault")) return fault_disk();
    if (!strcmp(a, "compile")) return compile_slow();
    if (!strcmp(a, "bc")) return submit_wait(1, 0);
    if (!strcmp(a, "alloc")) return alloc_big();
    if (!strcmp(a, "gate")) return submit_wait(0, 1);
    if (!strcmp(a, "gatebc")) return submit_wait(1, 1);
    if (!strcmp(a, "sleep")) return usleep((useconds_t)hold_ms * 1000), 1;
    printf("FAILED: unknown action %s\n", a);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *engine = "vkbridge";
    int first = 1, steady_ms = 0, bench_frames = 0, bench_rt = 0, burn = 0, passes = 0, slow_after_ms = 0, slow_first_ms = 0, slow_first_compile = 0;
    while (first < argc && argv[first][0] == '-') {
        if (!strcmp(argv[first], "--engine") && first + 1 < argc) engine = argv[++first];
        else if (!strcmp(argv[first], "--ms") && first + 1 < argc) hold_ms = atoi(argv[++first]);
        else if (!strcmp(argv[first], "--steady") && first + 1 < argc) steady_ms = atoi(argv[++first]);
        else if (!strcmp(argv[first], "--bench") && first + 2 < argc) bench_frames = atoi(argv[++first]), bench_rt = atoi(argv[++first]);
        else if (!strcmp(argv[first], "--burn")) burn = 1;
        else if (!strcmp(argv[first], "--passes")) passes = 1;
        else if (!strcmp(argv[first], "--slow-after") && first + 1 < argc) slow_after_ms = atoi(argv[++first]);
        else if (!strcmp(argv[first], "--slow-first") && first + 1 < argc) slow_first_ms = atoi(argv[++first]);
        else if (!strcmp(argv[first], "--slow-first-compile") && first + 1 < argc) /* host/sessioncard_test.sh: a loading screen that
                                                                                      compiles (server slow hook) instead of sleeping */
            slow_first_ms = atoi(argv[++first]), slow_first_compile = 1;
        else if (!strcmp(argv[first], "--idle-after") && first + 1 < argc) /* host/hitchthreads_test.sh step 6: no present for that long */
            idle_after_ms = atoi(argv[++first]);
        else if (!strcmp(argv[first], "--nonstop") && first + 1 < argc) /* host/hitchthreads_test.sh step 7: nonstop long frames (a save load) */
            nonstop_ms = steady_ms = slow_first_ms = atoi(argv[++first]);
        else if (!strcmp(argv[first], "--thread-name") && first + 1 < argc) /* host/hitchthreads_test.sh: as Wine names a game's threads */
            prctl(PR_SET_NAME, argv[++first], 0, 0, 0);
        first++;
    }
    pthread_t burn_thread;
    if (burn && pthread_create(&burn_thread, NULL, burner, NULL) != 0) burn = 0;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: loader: %s\n", dlerror());
        return 2;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    const char *iexts[2] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-hitch-check", 1, engine, VK_MAKE_VERSION(2, 7, 1),
                             VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 2, iexts};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAILED: setup: vkCreateInstance\n");
        return 2;
    }
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkCreateDevice); G(vkGetDeviceQueue);
    G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer); G(vkCmdPipelineBarrier);
    G(vkQueueSubmit); G(vkCreateSemaphore); G(vkSignalSemaphore); G(vkQueueWaitIdle); G(vkDeviceWaitIdle);
    G(vkCreateHeadlessSurfaceEXT); G(vkGetPhysicalDeviceSurfaceCapabilitiesKHR); G(vkGetPhysicalDeviceSurfaceSupportKHR);
    G(vkCreateSwapchainKHR); G(vkGetSwapchainImagesKHR); G(vkAcquireNextImageKHR); G(vkQueuePresentKHR); G(vkCreateFence);
    G(vkWaitForFences); G(vkResetFences); G(vkCreateShaderModule); G(vkCreateDescriptorSetLayout); G(vkCreatePipelineLayout);
    G(vkCreateComputePipelines); G(vkDestroyPipeline); G(vkGetPhysicalDeviceMemoryProperties); G(vkAllocateMemory); G(vkFreeMemory);
    G(vkCreateImage); G(vkGetImageMemoryRequirements); G(vkBindImageMemory); G(vkCreateBuffer); G(vkGetBufferMemoryRequirements);
    G(vkBindBufferMemory); G(vkMapMemory); G(vkCmdCopyBufferToImage); G(vkResetCommandBuffer); G(vkDestroyImage); G(vkDestroyBuffer);
    G(vkCreatePipelineCache); G(vkGetPipelineCacheData); G(vkCreateImageView); G(vkCreateRenderPass); G(vkCreateFramebuffer);
    G(vkCmdBeginRenderPass); G(vkCmdEndRenderPass);
#undef G
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) {
        printf("FAILED: setup: no GPU\n");
        return 2;
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkSurfaceKHR surface;
    VkHeadlessSurfaceCreateInfoEXT hci = {VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    if (!vkCreateHeadlessSurfaceEXT || vkCreateHeadlessSurfaceEXT(inst, &hci, NULL, &surface)) {
        printf("FAILED: setup: vkCreateHeadlessSurfaceEXT\n");
        return 2;
    }
    uint32_t nq = 16;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < nq && family == UINT32_MAX; i++) {
        VkBool32 ok = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &ok);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && ok) family = i;
    }
    if (family == UINT32_MAX) {
        printf("FAILED: setup: no queue can present\n");
        return 2;
    }
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, family, 1, &prio};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    f2.features.textureCompressionBC = VK_TRUE; /* emulated by the server where the GPU lacks it */
    const char *dexts[1] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, NULL, 1, dexts, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAILED: setup: vkCreateDevice\n");
        return 2;
    }
    vkGetDeviceQueue(dev, family, 0, &queue);
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &caps);
    uint32_t want = caps.minImageCount > 3 ? caps.minImageCount : 3;
    if (caps.maxImageCount && want > caps.maxImageCount) want = caps.maxImageCount;
    VkExtent2D ext = caps.currentExtent.width == 0xFFFFFFFFu ? (VkExtent2D){64, 64} : caps.currentExtent;
    VkSwapchainCreateInfoKHR sci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, surface, want, VK_FORMAT_B8G8R8A8_UNORM,
                                    VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, ext, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                    VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                    VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_TRUE, VK_NULL_HANDLE};
    VkSwapchainKHR sc;
    if (vkCreateSwapchainKHR(dev, &sci, NULL, &sc)) {
        printf("FAILED: setup: vkCreateSwapchainKHR\n");
        return 2;
    }
    uint32_t nimg = 8;
    VkImage imgs[8];
    vkGetSwapchainImagesKHR(dev, sc, &nimg, imgs);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkCommandBuffer cbs[9];
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nimg + 1};
    vkAllocateCommandBuffers(dev, &cai, cbs);
    work_cb = cbs[nimg];
    for (uint32_t i = 0; i < nimg; i++) {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cbs[i], &bi);
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                  VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, imgs[i], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cbs[i], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        vkEndCommandBuffer(cbs[i]);
    }
    VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo tci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
    vkCreateSemaphore(dev, &tci, NULL, &gate);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence acq_fence;
    vkCreateFence(dev, &fci, NULL, &acq_fence);
    vkCreateFence(dev, &fci, NULL, &work_fence);

    pass_target big = {0}, small = {0};
    if (passes && (!make_target(2048, 2048, &big) || !make_target(16, 16, &small))) {
        printf("FAILED: setup: --passes targets\n");
        return 2;
    }
    VkPipelineCache pcache = VK_NULL_HANDLE;
    if (bench_frames) {
        VkPipelineCacheCreateInfo pcci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        if (vkCreatePipelineCache(dev, &pcci, NULL, &pcache)) {
            printf("FAILED: setup: vkCreatePipelineCache\n");
            return 2;
        }
    }
    double b_wall0 = 0, b_cpu0 = 0;
    /* the plan: 3 ordinary frames, then per action one slow frame and 3 ordinary ones (--bench: its
     * frames, after 20 to warm up; --steady: then ordinary frames for that long) */
    int nact = bench_frames ? 0 : argc - first, total = bench_frames ? bench_frames + 20 : 3 + nact * 4, presents = 0, failed = 0;
    double steady_end = 0, ns_c0 = -1;
    pthread_t nt[64]; /* --nonstop: a game's many threads for the sampler to read */
    if (nonstop_ms)
        for (int i = 0; i < 64; i++) pthread_create(&nt[i], NULL, idle_thread, NULL);
    for (int f = 0; !failed; f++) {
        if (f >= total) {
            if (!steady_ms || bench_frames) break;
            if (!steady_end) steady_end = mono_s() + steady_ms / 1000.0;
            if (nonstop_ms && ns_c0 < 0 && mono_s() >= steady_end - 3.0) ns_c0 = sampler_cpu_ms();
            if (mono_s() >= steady_end) break;
        }
        if (bench_frames && f == 20) b_wall0 = mono_s(), b_cpu0 = cpu_s();
        uint32_t idx = 0;
        VkResult r = vkAcquireNextImageKHR(dev, sc, 5000000000ull, VK_NULL_HANDLE, acq_fence, &idx);
        if (r < 0) {
            printf("FAILED: acquire %d at frame %d\n", r, f);
            return 1;
        }
        vkWaitForFences(dev, 1, &acq_fence, VK_TRUE, 5000000000ull);
        vkResetFences(dev, 1, &acq_fence);
        int k = f - 3;
        if (k >= 0 && k % 4 == 0 && k / 4 < nact) {
            const char *a = argv[first + k / 4];
            if (!act(a)) {
                printf("FAILED: action %s\n", a);
                failed = 1;
                break;
            }
            printf("action %s frame %d\n", a, presents + 1);
        }
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cbs[idx], 0, NULL};
        vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 0, NULL, 1, &sc, &idx, NULL};
        r = vkQueuePresentKHR(queue, &pi);
        presents++;
        if (r < 0) {
            printf("FAILED: present %d at frame %d\n", r, f);
            return 1;
        }
        if (bench_frames) {
            for (int i = 0; i < bench_rt; i++) {
                size_t sz = 0;
                vkGetPipelineCacheData(dev, pcache, &sz, NULL);
            }
            continue;
        }
        if (f >= total) { /* --steady: about 60 frames a second, each waited for */
            VkSubmitInfo wi = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            if (passes) { /* re-recorded every frame, as games do: the profiler stamps command buffers begun while it is armed */
                vkResetCommandBuffer(work_cb, 0);
                VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
                vkBeginCommandBuffer(work_cb, &bi);
                clear_pass(work_cb, &big);
                for (int i = 0; i < 4; i++) clear_pass(work_cb, &small);
                vkEndCommandBuffer(work_cb);
                wi.commandBufferCount = 1;
                wi.pCommandBuffers = &work_cb;
            }
            vkQueueSubmit(queue, 1, &wi, work_fence);
            vkWaitForFences(dev, 1, &work_fence, VK_TRUE, 5000000000ull);
            vkResetFences(dev, 1, &work_fence);
            /* --slow-after: the fps collapses (about 10 a second) that long into the steady frames */
            int slow = slow_after_ms && mono_s() >= steady_end - steady_ms / 1000.0 + slow_after_ms / 1000.0;
            if (slow_first_ms && mono_s() < steady_end - steady_ms / 1000.0 + slow_first_ms / 1000.0) slow = slow_first_compile ? 2 : 1;
            static uint32_t slow_v = 1000;
            if (slow == 2 && compile_slow_v(slow_v++)) continue; /* the frame's time goes to a (slowed) pipeline compile */
            usleep(slow ? 90000 : 16000);
            continue;
        }
        usleep(5000); /* ordinary frames: a few ms */
    }
    if (idle_after_ms > 0 && !failed) { /* a process that stops presenting (a launcher, a menu that waits): 64 idle threads */
        pthread_t it[64];
        for (int i = 0; i < 64; i++) pthread_create(&it[i], NULL, idle_thread, NULL);
        double t0 = mono_s(), c0 = -1;
        while (mono_s() - t0 < idle_after_ms / 1000.0) {
            if (c0 < 0 && mono_s() - t0 >= idle_after_ms / 1000.0 - 3.0) c0 = sampler_cpu_ms();
            usleep(10000);
        }
        double c1 = sampler_cpu_ms();
        __atomic_store_n(&idle_threads_stop, 1, __ATOMIC_RELAXED);
        for (int i = 0; i < 64; i++) pthread_join(it[i], NULL);
        printf("IDLE sampler ran %.1f ms in the last 3 s of %d ms without a present\n", c0 >= 0 && c1 >= 0 ? c1 - c0 : -1.0, idle_after_ms);
    }
    if (nonstop_ms) {
        __atomic_store_n(&idle_threads_stop, 1, __ATOMIC_RELAXED);
        for (int i = 0; i < 64; i++) pthread_join(nt[i], NULL);
    }
    if (nonstop_ms && !failed) {
        double c1 = sampler_cpu_ms();
        printf("NONSTOP sampler ran %.1f ms in the last 3 s, %.1f ms in all, of %d ms of long frames\n", ns_c0 >= 0 && c1 >= 0 ? c1 - ns_c0 : -1.0, c1, nonstop_ms);
    }
    vkDeviceWaitIdle(dev);
    if (burn) {
        burn_stop = 1;
        pthread_join(burn_thread, NULL);
    }
    if (failed) return 1;
    if (bench_frames) {
        double wall = mono_s() - b_wall0, cpu = cpu_s() - b_cpu0;
        printf("BENCH frames=%d rt=%d wall_us_per_frame=%.1f cpu_us_per_frame=%.1f wall_ns_per_rt=%.0f cpu_ns_per_rt=%.0f\n", bench_frames,
               bench_rt, wall * 1e6 / bench_frames, cpu * 1e6 / bench_frames, bench_rt ? wall * 1e9 / ((double)bench_frames * bench_rt) : 0.0,
               bench_rt ? cpu * 1e9 / ((double)bench_frames * bench_rt) : 0.0);
    }
    printf("OK: %d frames, %d slow on purpose\n", presents, nact);
    return 0;
}
