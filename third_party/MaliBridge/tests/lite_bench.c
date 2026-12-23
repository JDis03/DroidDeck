/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * lite_bench: the costs behind "lite mode", on the host, through the
 * bridge or a native driver (whatever VK_DRIVER_FILES names). Prints numbers, checks results.
 *
 *   lite_bench query [frames] [heavy_draws]
 *       A UE4-like frame: host reset of 16 occlusion queries, a pass with the 16 queried draws,
 *       then a heavy pass (heavy_draws full-target draws), one submit. The "render thread" then
 *       spins on the queries as UE4's D3D11 GetQueryData does (vkGetQueryPoolResults without
 *       WAIT, clock_gettime, sched_yield) until all are ready, then waits for the frame's fence.
 *       Per frame: submit -> queries ready, submit -> GPU done, polls, and the spinning thread's
 *       CPU time. A result read early would be wrong: every value is checked.
 *   lite_bench semwait [rounds] [heavy_draws] [backlog_cbs]
 *       DXVK's queue thread: a submit that signals a timeline semaphore, a waiter thread in
 *       vkWaitSemaphores, and meanwhile the app records backlog_cbs command buffers of 2,000
 *       draws each (queued requests the server replays at vkEndCommandBuffer). An observer thread
 *       polls vkGetSemaphoreCounterValue in a loop: the waiter's lateness is when its wait returned
 *       minus when the observer first saw the value. LITE_WAIT_MID=1: the wait starts halfway
 *       through the backlog (behind requests queued after the submit).
 *   lite_bench draws [draws] [reps]
 *       Client CPU per recorded draw (bind pipeline, viewport, scissor, push constants, draw), and
 *       per vkEndCommandBuffer + submit + wait of such a command buffer.
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "smoke_spv.h"

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkCommandPool cpool;
static VkPhysicalDeviceMemoryProperties mp;
static int precise;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceFeatures);
I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer);
I(vkQueueSubmit); I(vkAllocateMemory); I(vkCreateShaderModule); I(vkCreatePipelineLayout); I(vkCreateImage);
I(vkGetImageMemoryRequirements); I(vkBindImageMemory); I(vkCreateImageView); I(vkCreateRenderPass); I(vkCreateFramebuffer);
I(vkCreateGraphicsPipelines); I(vkCmdBeginRenderPass); I(vkCmdEndRenderPass); I(vkCmdDraw); I(vkCmdBindPipeline);
I(vkCmdPushConstants); I(vkCmdSetViewport); I(vkCmdSetScissor); I(vkCreateFence); I(vkWaitForFences); I(vkResetFences);
I(vkCreateQueryPool); I(vkResetQueryPool); I(vkCmdBeginQuery); I(vkCmdEndQuery); I(vkGetQueryPoolResults);
I(vkFreeCommandBuffers); I(vkDeviceWaitIdle); I(vkCreateSemaphore); I(vkWaitSemaphores); I(vkGetSemaphoreCounterValue);
I(vkDestroyDevice); I(vkDestroyInstance);
#undef I

static uint64_t now_ns(clockid_t c)
{
    struct timespec ts;
    clock_gettime(c, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#define MONO() now_ns(CLOCK_MONOTONIC)
#define TCPU() now_ns(CLOCK_THREAD_CPUTIME_ID)

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static double med_ms(uint64_t *v, int n)
{
    qsort(v, n, sizeof(*v), cmp_u64);
    return n ? v[n / 2] / 1e6 : 0;
}

static double p90_ms(uint64_t *v, int n)
{
    qsort(v, n, sizeof(*v), cmp_u64);
    return n ? v[(n * 9) / 10] / 1e6 : 0;
}

/* ------------------------------------------------------------------ drawing setup */

#define W 1024
#define H 1024
static VkRenderPass rp;
static VkFramebuffer fb;
static VkPipeline gpipe;
static VkPipelineLayout pl;

static uint32_t find_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkShaderModule shader(const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(dev, &ci, NULL, &m);
    return m;
}

static int setup_draw(void)
{
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, fmt, {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                             VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                             VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ici, NULL, &img)) return 0;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(dev, img, &r);
    uint32_t t = find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) t = find_type(r.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    VkDeviceMemory mem;
    if (vkAllocateMemory(dev, &ai, NULL, &mem) || vkBindImageMemory(dev, img, mem, 0)) return 0;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, fmt, {0},
                                 {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    if (vkCreateImageView(dev, &vci, NULL, &view)) return 0;
    VkAttachmentDescription att = {0, fmt, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                   VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ref, NULL, NULL, 0, NULL};
    VkSubpassDependency dep = {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0};
    VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &sub, 1, &dep};
    if (vkCreateRenderPass(dev, &rpci, NULL, &rp)) return 0;
    VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &view, W, H, 1};
    if (vkCreateFramebuffer(dev, &fci, NULL, &fb)) return 0;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
    if (vkCreatePipelineLayout(dev, &plci, NULL, &pl)) return 0;
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, shader(spv_smoke_vert, sizeof(spv_smoke_vert)), "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, shader(spv_smoke_frag, sizeof(spv_smoke_frag)), "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    /* blending on: every draw reads and writes the target (no early discard of overdraw) */
    VkPipelineColorBlendAttachmentState cba = {VK_TRUE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
                                               VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xF};
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0}};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, st, &vi, &ia, NULL, &vp, &rs, &ms, NULL, &cbs, &ds,
                                         pl, rp, 0, VK_NULL_HANDLE, -1};
    return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &gpipe) == VK_SUCCESS;
}

static VkCommandBuffer begin(void)
{
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &ai, &cb);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

static void begin_pass(VkCommandBuffer cb)
{
    VkClearValue clear = {.color = {.float32 = {0, 0, 0, 1}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {W, H}}, 1, &clear};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gpipe);
}

/* One draw as a game records it: viewport, scissor, constants, draw. Covers w x h samples. */
static void draw(VkCommandBuffer cb, uint32_t w, uint32_t h, uint32_t i)
{
    VkViewport v = {0, 0, (float)W, (float)H, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &v);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float color[4] = {0.001f * (i & 255), 0.4f, 0.6f, 0.05f};
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, color);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

static void heavy_pass(VkCommandBuffer cb, int n)
{
    begin_pass(cb);
    for (int i = 0; i < n; i++) draw(cb, W, H, (uint32_t)i);
    vkCmdEndRenderPass(cb);
}

/* ------------------------------------------------------------------ query: UE4-like spin */

#define NQ 16

static int bench_query(int frames, int heavy)
{
    VkQueryPoolCreateInfo qci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_OCCLUSION, NQ, 0};
    VkQueryPool pool;
    if (vkCreateQueryPool(dev, &qci, NULL, &pool)) return 1;
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    vkCreateFence(dev, &fci, NULL, &fence);
    uint64_t *ready = calloc(frames, 8), *done = calloc(frames, 8), *cpu = calloc(frames, 8), *polls = calloc(frames, 8);
    int bad = 0, n = 0;
    for (int f = 0; f < frames + 3; f++) {
        vkResetQueryPool(dev, pool, 0, NQ);
        VkCommandBuffer cb = begin();
        uint64_t want[NQ];
        begin_pass(cb);
        for (uint32_t q = 0; q < NQ; q++) {
            uint32_t w = 16 + 8 * q, h = 8 + 4 * ((q + f) % 16);
            want[q] = (uint64_t)w * h;
            vkCmdBeginQuery(cb, pool, q, precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
            draw(cb, w, h, q);
            vkCmdEndQuery(cb, pool, q);
        }
        vkCmdEndRenderPass(cb);
        heavy_pass(cb, heavy);
        vkEndCommandBuffer(cb);
        vkResetFences(dev, 1, &fence);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        uint64_t t0 = MONO(), c0 = TCPU();
        vkQueueSubmit(queue, 1, &si, fence);
        uint64_t np = 0, t_ready;
        /* UE4: one query at a time, GetData until S_OK, a timer read and a yield per try */
        for (uint32_t q = 0; q < NQ; q++) {
            uint64_t v = 0;
            for (;;) {
                np++;
                VkResult r = vkGetQueryPoolResults(dev, pool, q, 1, 8, &v, 8, VK_QUERY_RESULT_64_BIT);
                if (r == VK_SUCCESS) break;
                if (MONO() - t0 > 5000000000ull) break;
                sched_yield();
            }
            if (precise ? v != want[q] : !v) bad++;
        }
        t_ready = MONO();
        uint64_t c1 = TCPU();
        vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull);
        uint64_t t_done = MONO();
        vkFreeCommandBuffers(dev, cpool, 1, &cb);
        if (f < 3) continue; /* warm-up */
        ready[n] = t_ready - t0;
        done[n] = t_done - t0;
        cpu[n] = c1 - c0;
        polls[n] = np * 1000000; /* as "ms" x 1e6 for med_ms */
        n++;
    }
    double r = med_ms(ready, n), d = med_ms(done, n);
    printf("query: %d frames, %d heavy draws: submit->ready median %.2f ms (p90 %.2f), submit->GPU done %.2f ms, ready at %.0f%% of the GPU frame, "
           "spinning thread CPU %.2f ms/frame, polls/frame %.0f, wrong results %d\n",
           n, heavy, r, p90_ms(ready, n), d, d > 0 ? 100.0 * r / d : 0, med_ms(cpu, n), med_ms(polls, n), bad);
    return bad ? 1 : 0;
}

/* ------------------------------------------------------------------ semwait: DXVK's queue thread */

static VkSemaphore tsem;
static volatile uint64_t target, seen_at, waited_at, issued_at, stop;
static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static uint64_t go_target;

static void *waiter(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&mx);
        while (!go_target && !stop) pthread_cond_wait(&cv, &mx);
        uint64_t t = go_target;
        go_target = 0;
        pthread_mutex_unlock(&mx);
        if (stop) break;
        VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &tsem, &t};
        __atomic_store_n(&issued_at, MONO(), __ATOMIC_RELEASE);
        vkWaitSemaphores(dev, &wi, UINT64_MAX);
        __atomic_store_n(&waited_at, MONO(), __ATOMIC_RELEASE);
    }
    return NULL;
}

static void *observer(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        uint64_t t = __atomic_load_n(&target, __ATOMIC_ACQUIRE), v = 0;
        if (t && !__atomic_load_n(&seen_at, __ATOMIC_ACQUIRE)) {
            vkGetSemaphoreCounterValue(dev, tsem, &v);
            if (v >= t) __atomic_store_n(&seen_at, MONO(), __ATOMIC_RELEASE);
        }
        sched_yield();
    }
    return NULL;
}

static int bench_semwait(int rounds, int heavy, int backlog)
{
    VkSemaphoreTypeCreateInfo tci = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci, 0};
    if (vkCreateSemaphore(dev, &sci, NULL, &tsem)) return 1;
    pthread_t tw, to;
    pthread_create(&tw, NULL, waiter, NULL);
    pthread_create(&to, NULL, observer, NULL);
    uint64_t *late = calloc(rounds, 8), *gpu = calloc(rounds, 8), *rec = calloc(rounds, 8);
    int n = 0, lost = 0;
    for (int r = 1; r <= rounds + 2; r++) {
        VkCommandBuffer cb = begin();
        heavy_pass(cb, heavy);
        vkEndCommandBuffer(cb);
        uint64_t val = (uint64_t)r;
        VkTimelineSemaphoreSubmitInfo ts = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &val};
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &ts, 0, NULL, NULL, 1, &cb, 1, &tsem};
        __atomic_store_n(&seen_at, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&waited_at, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&target, val, __ATOMIC_RELEASE);
        uint64_t t0 = MONO();
        vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        /* LITE_WAIT_MID=1: the wait starts halfway through the backlog, behind queued requests */
        int mid = getenv("LITE_WAIT_MID") ? backlog / 2 : 0;
        /* the app records the next frame meanwhile: the server replays each at vkEndCommandBuffer */
        uint64_t c0 = MONO();
        for (int b = 0; b < backlog; b++) {
            if (b == mid) {
                pthread_mutex_lock(&mx);
                go_target = val;
                pthread_cond_signal(&cv);
                pthread_mutex_unlock(&mx);
            }
            VkCommandBuffer x = begin();
            begin_pass(x);
            for (int i = 0; i < 2000; i++) draw(x, 64, 64, (uint32_t)i);
            vkCmdEndRenderPass(x);
            vkEndCommandBuffer(x);
            vkFreeCommandBuffers(dev, cpool, 1, &x);
        }
        uint64_t c1 = MONO();
        while (!__atomic_load_n(&waited_at, __ATOMIC_ACQUIRE) || !__atomic_load_n(&seen_at, __ATOMIC_ACQUIRE)) {
            if (MONO() - t0 > 10000000000ull) {
                lost++;
                break;
            }
            sched_yield();
        }
        vkDeviceWaitIdle(dev);
        vkFreeCommandBuffers(dev, cpool, 1, &cb);
        if (r <= 2) continue;
        uint64_t s = seen_at, w = waited_at, is = issued_at;
        if (is > s) s = is; /* already done when the wait began: late only by the call itself */
        late[n] = w > s ? w - s : 0;
        gpu[n] = s - t0;
        rec[n] = c1 - c0;
        n++;
    }
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_mutex_lock(&mx);
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mx);
    pthread_join(tw, NULL);
    pthread_join(to, NULL);
    double g = med_ms(gpu, n), rc = med_ms(rec, n);
    printf("semwait: %d rounds, %d heavy draws, %d backlog command buffers: GPU done %.2f ms after submit, recording %.2f ms; "
           "wait returned late by median %.2f ms (p90 %.2f), lost %d\n",
           n, heavy, backlog, g, rc, med_ms(late, n), p90_ms(late, n), lost);
    return lost ? 1 : 0;
}

/* ------------------------------------------------------------------ draws: client CPU per draw */

static int bench_draws(int draws, int reps)
{
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    vkCreateFence(dev, &fci, NULL, &fence);
    uint64_t *rec = calloc(reps, 8), *sub = calloc(reps, 8), *wall = calloc(reps, 8);
    for (int r = 0; r < reps + 2; r++) {
        uint64_t w0 = MONO(), c0 = TCPU();
        VkCommandBuffer cb = begin();
        begin_pass(cb);
        for (int i = 0; i < draws; i++) draw(cb, 32, 32, (uint32_t)i);
        vkCmdEndRenderPass(cb);
        uint64_t c1 = TCPU();
        vkEndCommandBuffer(cb);
        vkResetFences(dev, 1, &fence);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        vkQueueSubmit(queue, 1, &si, fence);
        uint64_t c2 = TCPU();
        vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull);
        uint64_t w1 = MONO();
        vkFreeCommandBuffers(dev, cpool, 1, &cb);
        if (r < 2) continue;
        rec[r - 2] = (c1 - c0) * 1000 / draws; /* ns per draw x 1000, "ms" = ns */
        sub[r - 2] = c2 - c1;
        wall[r - 2] = w1 - w0;
    }
    printf("draws: %d draws x %d: client CPU per draw %.0f ns (4 calls + draw), end+submit CPU %.3f ms, record->GPU done wall %.2f ms "
           "(%.0f ns per draw end to end)\n",
           draws, reps, med_ms(rec, reps) * 1000, med_ms(sub, reps), med_ms(wall, reps), med_ms(wall, reps) * 1e6 / draws);
    return 0;
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "query";
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return 2;
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-lite-bench", 1, "vkbridge", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) return 2;
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceProperties); G(vkGetPhysicalDeviceQueueFamilyProperties);
    G(vkGetPhysicalDeviceMemoryProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr); G(vkDestroyInstance);
    G(vkGetPhysicalDeviceFeatures);
#undef G
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) return 2;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkPhysicalDeviceFeatures feats;
    vkGetPhysicalDeviceFeatures(pd, &feats);
    precise = feats.occlusionQueryPrecise;
    uint32_t nq = 16;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.hostQueryReset = VK_TRUE;
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceFeatures en = {0};
    en.occlusionQueryPrecise = feats.occlusionQueryPrecise;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12, 0, 1, &qci, 0, NULL, 0, NULL, &en};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer); G(vkEndCommandBuffer);
    G(vkQueueSubmit); G(vkAllocateMemory); G(vkCreateShaderModule); G(vkCreatePipelineLayout); G(vkCreateImage);
    G(vkGetImageMemoryRequirements); G(vkBindImageMemory); G(vkCreateImageView); G(vkCreateRenderPass); G(vkCreateFramebuffer);
    G(vkCreateGraphicsPipelines); G(vkCmdBeginRenderPass); G(vkCmdEndRenderPass); G(vkCmdDraw); G(vkCmdBindPipeline);
    G(vkCmdPushConstants); G(vkCmdSetViewport); G(vkCmdSetScissor); G(vkCreateFence); G(vkWaitForFences); G(vkResetFences);
    G(vkCreateQueryPool); G(vkResetQueryPool); G(vkCmdBeginQuery); G(vkCmdEndQuery); G(vkGetQueryPoolResults);
    G(vkFreeCommandBuffers); G(vkDeviceWaitIdle); G(vkCreateSemaphore); G(vkWaitSemaphores); G(vkGetSemaphoreCounterValue);
    G(vkDestroyDevice);
#undef G
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    vkCreateCommandPool(dev, &pci, NULL, &cpool);
    if (!setup_draw()) {
        printf("FAIL draw setup\n");
        return 2;
    }
    printf("lite_bench %s on %s\n", mode, props.deviceName);
    int rc;
    if (!strcmp(mode, "query")) rc = bench_query(argc > 2 ? atoi(argv[2]) : 60, argc > 3 ? atoi(argv[3]) : 400);
    else if (!strcmp(mode, "semwait")) rc = bench_semwait(argc > 2 ? atoi(argv[2]) : 40, argc > 3 ? atoi(argv[3]) : 400, argc > 4 ? atoi(argv[4]) : 20);
    else if (!strcmp(mode, "draws")) rc = bench_draws(argc > 2 ? atoi(argv[2]) : 5000, argc > 3 ? atoi(argv[3]) : 30);
    else rc = 2;
    vkDeviceWaitIdle(dev);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return rc;
}
