/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * psorepeat_check: shader module and pipeline creates that a game repeats (RE Village's PSO threads re-create ~1000 known
 * pipelines a second while the camera turns, each module and pipeline create a round trip of 2.5-4 ms on a Mali-G925 tablet).
 * host/psorepeat_test.sh runs it. Every module is the smoke compute shader
 * (dst[i] = src[i] * mul + k) with k a constant of its own, padded with unused integer adds to a size, so a pipeline made from the wrong
 * module's code (or a pipeline handle that names another pipeline) writes the wrong numbers.
 *   time [N]     the round trip of a module create (20 KB, 200 KB) and of a repeated pipeline create, N of each (default 200),
 *                with the server idle, then with a second thread streaming recorded command buffers ("T <what> <us each>")
 *   memo [N]     one create each of a 160 KB and a 336 KB module, then N (default 100) repeats of each timed
 *                ("T repeat160k <us each> ...": the shader code memo's case, host/psorepeat_test.sh wants < 150 us)
 *   distinct [N] N (default 30) distinct 100 KB modules, two rounds of module + pipeline each, every pipeline's numbers checked
 *                (more code than a small memo cap holds)
 *   repeat [N]   create module A, pipeline P(A), destroy both, the same N times (default 100); then the last P(A) run and its
 *                numbers checked ("ok repeat ...")
 *   values [N]   N modules with their own constants, a pipeline each, made twice (the second time a repeat of the first's
 *                keys); destroyed and re-made out of order (pipelines destroyed before their modules, modules before their
 *                pipelines run); every pipeline's numbers checked
 *   fail         a module of invalid SPIR-V (the magic wrong), a pipeline made from it: either create reports an error, no crash;
 *                then a good module and pipeline still right ("ok fail ...")
 *   threads [N]  three threads each making module + pipeline pairs of a small key set (repeats, like vkd3d's PSO threads),
 *                N per thread (default 300), while the main thread runs pipelines and checks their numbers
 * Prints "ok <step> ...", "FAIL <step> ..." and "OK" / "FAILED: k" last.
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

#include "smoke_spv.h"

#define N_ELEM 64
static int fails;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mp;
#define FN(n) static PFN_##n n
FN(vkGetDeviceProcAddr);
FN(vkCreateShaderModule);
FN(vkDestroyShaderModule);
FN(vkCreateComputePipelines);
FN(vkDestroyPipeline);
FN(vkCreateBuffer);
FN(vkGetBufferMemoryRequirements);
FN(vkAllocateMemory);
FN(vkBindBufferMemory);
FN(vkMapMemory);
FN(vkInvalidateMappedMemoryRanges);
FN(vkFlushMappedMemoryRanges);
FN(vkCreateDescriptorSetLayout);
FN(vkCreatePipelineLayout);
FN(vkCreateDescriptorPool);
FN(vkAllocateDescriptorSets);
FN(vkUpdateDescriptorSets);
FN(vkCreateCommandPool);
FN(vkAllocateCommandBuffers);
FN(vkFreeCommandBuffers);
FN(vkResetCommandBuffer);
FN(vkBeginCommandBuffer);
FN(vkEndCommandBuffer);
FN(vkCmdBindPipeline);
FN(vkCmdBindDescriptorSets);
FN(vkCmdPushConstants);
FN(vkCmdDispatch);
FN(vkQueueSubmit);
FN(vkQueueWaitIdle);
FN(vkGetDeviceQueue);
FN(vkCreatePipelineCache);
FN(vkCreateFence);
FN(vkWaitForFences);
FN(vkResetFences);
FN(vkDestroyFence);

static void step(int ok, const char *name, const char *detail)
{
    printf("%s %s %s\n", ok ? "ok" : "FAIL", name, detail);
    fflush(stdout);
    if (!ok) fails++;
}

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/* The smoke compute shader with "+ pc.add" replaced by the constant k, then about `pad` words of unused integer adds
 * (OpIAdd, 5 words each: a real module's density of instructions) after the function's first label. *size in bytes;
 * the caller frees. */
static uint32_t *make_code(uint32_t k, size_t pad, size_t *size)
{
    size_t n = sizeof(spv_smoke_comp) / 4;
    size_t nadd = pad / 5;
    uint32_t *out = malloc((n + 16 + nadd * 5) * 4);
    if (!out) return NULL;
    uint32_t id = spv_smoke_comp[3];
    size_t o = 0;
    int func_seen = 0, label_seen = 0;
    for (size_t w = 0; w < 5; w++) out[o++] = spv_smoke_comp[w];
    out[3] = id + 1 + (uint32_t)nadd;
    for (size_t w = 5; w < n;) {
        uint32_t op = spv_smoke_comp[w] & 0xffff, wc = spv_smoke_comp[w] >> 16;
        if (!func_seen && op == 54) { /* OpFunction: the constants ended */
            func_seen = 1;
            out[o++] = (4u << 16) | 43, out[o++] = 6 /* uint */, out[o++] = id, out[o++] = k;
        }
        for (uint32_t i = 0; i < wc; i++) out[o++] = spv_smoke_comp[w + i];
        if (op == 128 && wc == 5) out[o - 1] = id; /* OpIAdd's second operand: the constant */
        if (!label_seen && op == 248) { /* OpLabel */
            label_seen = 1;
            for (size_t i = 0; i < nadd; i++) /* %r = OpIAdd %uint %k %k */
                out[o++] = (5u << 16) | 128, out[o++] = 6, out[o++] = id + 1 + (uint32_t)i, out[o++] = id, out[o++] = id;
        }
        w += wc;
    }
    *size = o * 4;
    return out;
}

typedef struct {
    uint32_t *code;
    size_t size;
    uint32_t k;
} shader;

static shader shader_k(uint32_t k, size_t bytes)
{
    shader s = {NULL, 0, k};
    s.code = make_code(k, bytes / 4, &s.size);
    return s;
}

static VkShaderModule module_of(const shader *s)
{
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, s->size, s->code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &ci, NULL, &m)) return VK_NULL_HANDLE;
    return m;
}

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint32_t *ptr;
    VkMemoryPropertyFlags flags;
} buffer;
static buffer in_b, out_b;
static VkPipelineLayout pl;
static VkDescriptorSet set;
static VkCommandPool pool;
static VkPipelineCache pcache;

static int make_buffer(buffer *b)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, N_ELEM * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    if (vkCreateBuffer(dev, &bci, NULL, &b->buf)) return 0;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, b->buf, &r);
    uint32_t t = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && t == UINT32_MAX; i++)
        if ((r.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) t = i;
    if (t == UINT32_MAX) return 0;
    b->flags = mp.memoryTypes[t].propertyFlags;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    if (vkAllocateMemory(dev, &ai, NULL, &b->mem) || vkBindBufferMemory(dev, b->buf, b->mem, 0)) return 0;
    void *p;
    if (vkMapMemory(dev, b->mem, 0, VK_WHOLE_SIZE, 0, &p)) return 0;
    b->ptr = p;
    return 1;
}

/* Runs the pipeline; 1 when dst[i] = i * 3 + k for every element. One caller at a time (the buffers are shared). */
static pthread_mutex_t run_lock = PTHREAD_MUTEX_INITIALIZER;
static int run(VkPipeline p, uint32_t k)
{
    pthread_mutex_lock(&run_lock);
    for (uint32_t i = 0; i < N_ELEM; i++) in_b.ptr[i] = i, out_b.ptr[i] = 0xdeadbeef;
    VkMappedMemoryRange rr[2] = {{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, in_b.mem, 0, VK_WHOLE_SIZE},
                                 {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, out_b.mem, 0, VK_WHOLE_SIZE}};
    if (!(in_b.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) vkFlushMappedMemoryRanges(dev, 2, rr);
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    if (vkAllocateCommandBuffers(dev, &ai, &cb)) {
        pthread_mutex_unlock(&run_lock);
        return 0;
    }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
    uint32_t pc[2] = {3, 100000}; /* the shaders use their own constant, not pc.add */
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
    vkCmdDispatch(cb, 1, 1, 1);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
    int ok = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS && vkQueueWaitIdle(queue) == VK_SUCCESS;
    vkFreeCommandBuffers(dev, pool, 1, &cb);
    if (!(out_b.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) vkInvalidateMappedMemoryRanges(dev, 1, &rr[1]);
    for (uint32_t i = 0; ok && i < N_ELEM; i++)
        if (out_b.ptr[i] != i * 3 + k) ok = 0;
    pthread_mutex_unlock(&run_lock);
    return ok;
}

static VkResult pipe_of(VkShaderModule m, VkPipeline *out)
{
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, m,
                                                 "main", NULL};
    ci.layout = pl;
    *out = VK_NULL_HANDLE;
    return vkCreateComputePipelines(dev, pcache, 1, &ci, NULL, out);
}

/* ------------------------------------------------------------------ time */

/* The second thread of "time": records command buffers of `per_cb` push constants + dispatches each, submits them, waits
 * every 4th; the stream of asynchronous requests a game's render thread keeps going. */
static volatile int stream_stop;
static VkCommandPool stream_pool;
static VkPipeline stream_pipe;
static unsigned long long streamed;
static void *stream_main(void *arg)
{
    int per_cb = (int)(long)arg;
    VkCommandBuffer cbs[4];
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, stream_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 4};
    if (vkAllocateCommandBuffers(dev, &ai, cbs)) return NULL;
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f;
    vkCreateFence(dev, &fci, NULL, &f);
    for (unsigned it = 0; !stream_stop; it++) {
        VkCommandBuffer cb = cbs[it & 3];
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bi);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, stream_pipe);
        uint32_t pc[2] = {3, 1};
        for (int i = 0; i < per_cb; i++) {
            pc[1] = (uint32_t)i;
            vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
            if ((i & 63) == 63) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, stream_pipe);
        }
        vkEndCommandBuffer(cb);
        streamed += (unsigned long long)per_cb;
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
        int last = (it & 3) == 3;
        vkQueueSubmit(queue, 1, &si, last ? f : VK_NULL_HANDLE);
        if (last) {
            vkWaitForFences(dev, 1, &f, VK_TRUE, UINT64_MAX);
            vkResetFences(dev, 1, &f);
        }
    }
    vkQueueWaitIdle(queue);
    vkDestroyFence(dev, f, NULL);
    return NULL;
}

static void time_round(const char *tag, int n)
{
    shader small = shader_k(5, 20 * 1024), big = shader_k(6, 200 * 1024);
    char what[64];
    const shader *ss[2] = {&small, &big};
    const char *sn[2] = {"module20k", "module200k"};
    for (int s = 0; s < 2; s++) {
        double t0 = now_us(), worst = 0;
        for (int i = 0; i < n; i++) {
            double a = now_us();
            VkShaderModule m = module_of(ss[s]);
            double b = now_us();
            if (b - a > worst) worst = b - a;
            vkDestroyShaderModule(dev, m, NULL);
        }
        snprintf(what, sizeof(what), "%s-%s", sn[s], tag);
        printf("T %s %.1f worst %.1f\n", what, (now_us() - t0) / n, worst);
    }
    /* the repeated pipeline (a cache hit at the driver after the first): module made once */
    VkShaderModule m = module_of(&small);
    VkPipeline p;
    pipe_of(m, &p);
    vkDestroyPipeline(dev, p, NULL);
    double t0 = now_us(), worst = 0;
    for (int i = 0; i < n; i++) {
        double a = now_us();
        pipe_of(m, &p);
        double b = now_us();
        if (b - a > worst) worst = b - a;
        vkDestroyPipeline(dev, p, NULL);
    }
    printf("T pipeline-%s %.1f worst %.1f\n", tag, (now_us() - t0) / n, worst);
    /* the pair as a PSO thread makes it: module, pipeline, module destroyed */
    t0 = now_us();
    for (int i = 0; i < n; i++) {
        VkShaderModule mm = module_of(&small);
        pipe_of(mm, &p);
        vkDestroyShaderModule(dev, mm, NULL);
        vkDestroyPipeline(dev, p, NULL);
    }
    printf("T pair-%s %.1f\n", tag, (now_us() - t0) / n);
    vkDestroyShaderModule(dev, m, NULL);
    free(small.code), free(big.code);
    fflush(stdout);
}

static void do_time(int n)
{
    time_round("idle", n);
    shader s = shader_k(1, 0);
    VkShaderModule m = module_of(&s);
    pipe_of(m, &stream_pipe);
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    vkCreateCommandPool(dev, &cpi, NULL, &stream_pool);
    const char *per = getenv("PSOREPEAT_STREAM_PER_CB");
    pthread_t th;
    stream_stop = 0;
    pthread_create(&th, NULL, stream_main, (void *)(long)(per ? atoi(per) : 4000));
    usleep(200000);
    double t0 = now_us();
    unsigned long long s0 = streamed;
    time_round("stream", n);
    double el = now_us() - t0;
    stream_stop = 1;
    pthread_join(th, NULL);
    printf("T stream-rate %.0f per s\n", (streamed - s0) / (el / 1e6));
    vkDestroyPipeline(dev, stream_pipe, NULL);
    vkDestroyShaderModule(dev, m, NULL);
    free(s.code);
    step(1, "time", "done");
}

/* ------------------------------------------------------------------ repeat */

static void do_repeat(int n)
{
    shader s = shader_k(4242, 2048);
    VkPipeline p = VK_NULL_HANDLE;
    VkShaderModule m = VK_NULL_HANDLE;
    int bad = 0;
    for (int i = 0; i < n; i++) {
        m = module_of(&s);
        if (!m || pipe_of(m, &p) != VK_SUCCESS || !p) bad++;
        if (i == n - 1) break;
        vkDestroyPipeline(dev, p, NULL);
        vkDestroyShaderModule(dev, m, NULL);
    }
    int ok = !bad && run(p, 4242);
    vkDestroyShaderModule(dev, m, NULL); /* before the last pipeline's run is legal too: checked below */
    int ok2 = run(p, 4242);
    vkDestroyPipeline(dev, p, NULL);
    char d[160];
    snprintf(d, sizeof(d), "%d module + pipeline pairs of one key, %d failed creates, last pipeline right %d, right after its module went %d", n,
             bad, ok, ok2);
    step(ok && ok2, "repeat", d);
    free(s.code);
}

/* ------------------------------------------------------------------ values */

static void do_values(int n)
{
    shader *sh = calloc((size_t)n, sizeof(*sh));
    VkShaderModule *mods = calloc((size_t)n, sizeof(*mods));
    VkPipeline *pipes = calloc((size_t)n, sizeof(*pipes));
    for (int i = 0; i < n; i++) sh[i] = shader_k(2000u + 13u * (uint32_t)i, (size_t)(i % 5) * 1024);
    int right = 0, made = 0;
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < n; i++) {
            mods[i] = module_of(&sh[i]);
            if (mods[i] && pipe_of(mods[i], &pipes[i]) == VK_SUCCESS && pipes[i]) made++;
        }
        /* out of order: odd modules destroyed before their pipelines run, even pipelines destroyed before their modules */
        for (int i = 1; i < n; i += 2) vkDestroyShaderModule(dev, mods[i], NULL), mods[i] = VK_NULL_HANDLE;
        for (int i = n - 1; i >= 0; i--)
            if (pipes[i] && run(pipes[i], sh[i].k)) right++;
        for (int i = 0; i < n; i += 2) vkDestroyPipeline(dev, pipes[i], NULL), pipes[i] = VK_NULL_HANDLE;
        for (int i = 0; i < n; i += 2) vkDestroyShaderModule(dev, mods[i], NULL), mods[i] = VK_NULL_HANDLE;
        for (int i = 1; i < n; i += 2) vkDestroyPipeline(dev, pipes[i], NULL), pipes[i] = VK_NULL_HANDLE;
    }
    /* one module, its pipeline made, the module destroyed, a new module of OTHER code then a pipeline of the first's key again */
    VkShaderModule a = module_of(&sh[0]);
    VkPipeline pa, pb, pa2;
    pipe_of(a, &pa);
    vkDestroyShaderModule(dev, a, NULL);
    VkShaderModule b = module_of(&sh[1]);
    pipe_of(b, &pb);
    VkShaderModule a2 = module_of(&sh[0]);
    pipe_of(a2, &pa2);
    int mix = run(pa, sh[0].k) && run(pb, sh[1].k) && run(pa2, sh[0].k);
    vkDestroyPipeline(dev, pa, NULL), vkDestroyPipeline(dev, pb, NULL), vkDestroyPipeline(dev, pa2, NULL);
    vkDestroyShaderModule(dev, b, NULL), vkDestroyShaderModule(dev, a2, NULL);
    char d[200];
    snprintf(d, sizeof(d), "%d keys x 3 rounds: %d of %d made, %d right; handles reused across other code: %s", n, made, 3 * n, right,
             mix ? "right" : "WRONG");
    step(made == 3 * n && right == 3 * n && mix, "values", d);
    for (int i = 0; i < n; i++) free(sh[i].code);
    free(sh), free(mods), free(pipes);
}

/* ------------------------------------------------------------------ fail */

static void do_fail(void)
{
    shader s = shader_k(77, 0);
    shader bad = shader_k(78, 0);
    bad.code[0] = 0x12345678; /* not SPIR-V */
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, bad.size, bad.code};
    VkShaderModule m = VK_NULL_HANDLE;
    VkResult rm = vkCreateShaderModule(dev, &ci, NULL, &m);
    VkResult rp = VK_ERROR_UNKNOWN;
    VkPipeline p = VK_NULL_HANDLE;
    if (rm == VK_SUCCESS) {
        rp = pipe_of(m, &p);
        if (rp == VK_SUCCESS) vkDestroyPipeline(dev, p, NULL);
        vkDestroyShaderModule(dev, m, NULL);
    }
    /* a repeat of the same bad pair: the same answer */
    VkShaderModule m2 = VK_NULL_HANDLE;
    VkResult rm2 = vkCreateShaderModule(dev, &ci, NULL, &m2), rp2 = VK_ERROR_UNKNOWN;
    VkPipeline p2 = VK_NULL_HANDLE;
    if (rm2 == VK_SUCCESS) {
        rp2 = pipe_of(m2, &p2);
        if (rp2 == VK_SUCCESS) vkDestroyPipeline(dev, p2, NULL);
        vkDestroyShaderModule(dev, m2, NULL);
    }
    VkShaderModule g = module_of(&s);
    VkPipeline gp = VK_NULL_HANDLE;
    int good = g && pipe_of(g, &gp) == VK_SUCCESS && gp && run(gp, 77);
    if (gp) vkDestroyPipeline(dev, gp, NULL);
    vkDestroyShaderModule(dev, g, NULL);
    int reported = (rm != VK_SUCCESS || rp != VK_SUCCESS) && (rm2 != VK_SUCCESS || rp2 != VK_SUCCESS);
    char d[200];
    snprintf(d, sizeof(d), "invalid SPIR-V: module %d pipeline %d, again: module %d pipeline %d (an error reported: %s); a good pair after it %s",
             rm, rp, rm2, rp2, reported ? "yes" : "NO", good ? "right" : "WRONG");
    step(reported && good, "fail", d);
    free(s.code), free(bad.code);
}

/* ------------------------------------------------------------------ threads */

#define TH_KEYS 12
static shader th_sh[TH_KEYS];
static int th_n;
static int th_bad[3];
static void *pso_main(void *arg)
{
    int t = (int)(long)arg;
    unsigned seed = 1234u + (unsigned)t;
    for (int i = 0; i < th_n; i++) {
        int k = (int)(rand_r(&seed) % TH_KEYS);
        VkShaderModule m = module_of(&th_sh[k]);
        VkPipeline p = VK_NULL_HANDLE;
        if (!m || pipe_of(m, &p) != VK_SUCCESS || !p) {
            th_bad[t]++;
            if (m) vkDestroyShaderModule(dev, m, NULL);
            continue;
        }
        vkDestroyShaderModule(dev, m, NULL);
        if (i % 25 == 0 && !run(p, th_sh[k].k)) th_bad[t]++;
        vkDestroyPipeline(dev, p, NULL);
    }
    return NULL;
}

static void do_threads(int n)
{
    th_n = n;
    for (int i = 0; i < TH_KEYS; i++) th_sh[i] = shader_k(3000u + 17u * (uint32_t)i, (size_t)(i % 3) * 4096);
    pthread_t th[3];
    for (int t = 0; t < 3; t++) pthread_create(&th[t], NULL, pso_main, (void *)(long)t);
    for (int t = 0; t < 3; t++) pthread_join(th[t], NULL);
    char d[160];
    snprintf(d, sizeof(d), "3 threads x %d module + pipeline pairs of %d keys: %d / %d / %d failed or wrong", n, TH_KEYS, th_bad[0], th_bad[1],
             th_bad[2]);
    step(!th_bad[0] && !th_bad[1] && !th_bad[2], "threads", d);
    for (int i = 0; i < TH_KEYS; i++) free(th_sh[i].code);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "repeat";
    int n = argc > 2 ? atoi(argv[2]) : 0;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: no libvulkan.so.1\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "psorepeat_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAILED: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkCreateDevice);
    GI(vkGetPhysicalDeviceMemoryProperties);
    vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    uint32_t np = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &np, &pd) < 0 || !np) {
        printf("FAILED: no physical device\n");
        return 1;
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAILED: device\n");
        return 1;
    }
#define GD(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkCreateShaderModule);
    GD(vkDestroyShaderModule);
    GD(vkCreateComputePipelines);
    GD(vkDestroyPipeline);
    GD(vkCreateBuffer);
    GD(vkGetBufferMemoryRequirements);
    GD(vkAllocateMemory);
    GD(vkBindBufferMemory);
    GD(vkMapMemory);
    GD(vkInvalidateMappedMemoryRanges);
    GD(vkFlushMappedMemoryRanges);
    GD(vkCreateDescriptorSetLayout);
    GD(vkCreatePipelineLayout);
    GD(vkCreateDescriptorPool);
    GD(vkAllocateDescriptorSets);
    GD(vkUpdateDescriptorSets);
    GD(vkCreateCommandPool);
    GD(vkAllocateCommandBuffers);
    GD(vkFreeCommandBuffers);
    GD(vkResetCommandBuffer);
    GD(vkBeginCommandBuffer);
    GD(vkEndCommandBuffer);
    GD(vkCmdBindPipeline);
    GD(vkCmdBindDescriptorSets);
    GD(vkCmdPushConstants);
    GD(vkCmdDispatch);
    GD(vkQueueSubmit);
    GD(vkQueueWaitIdle);
    GD(vkGetDeviceQueue);
    GD(vkCreatePipelineCache);
    GD(vkCreateFence);
    GD(vkWaitForFences);
    GD(vkResetFences);
    GD(vkDestroyFence);
    vkGetDeviceQueue(dev, 0, 0, &queue);
    VkDescriptorSetLayoutBinding binds[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                             {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, binds};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkPipelineCacheCreateInfo pcci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl) || vkCreatePipelineLayout(dev, &plci, NULL, &pl) ||
        vkCreateDescriptorPool(dev, &dpci, NULL, &dp) || vkCreateCommandPool(dev, &cpi, NULL, &pool) || !make_buffer(&in_b) ||
        !make_buffer(&out_b) || vkCreatePipelineCache(dev, &pcci, NULL, &pcache)) {
        printf("FAILED: setup\n");
        return 1;
    }
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl};
    if (vkAllocateDescriptorSets(dev, &dsai, &set)) {
        printf("FAILED: set\n");
        return 1;
    }
    VkDescriptorBufferInfo bi[2] = {{in_b.buf, 0, VK_WHOLE_SIZE}, {out_b.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);

    if (!strcmp(mode, "time")) do_time(n ? n : 200);
    else if (!strcmp(mode, "repeat")) do_repeat(n ? n : 100);
    else if (!strcmp(mode, "values")) do_values(n ? n : 24);
    else if (!strcmp(mode, "fail")) do_fail();
    else if (!strcmp(mode, "threads")) do_threads(n ? n : 300);
    else if (!strcmp(mode, "distinct")) { /* N distinct 100 KB modules, two rounds of module + pipeline each, numbers checked */
        int k = n ? n : 30, right = 0;
        for (int round = 0; round < 2; round++)
            for (int i = 0; i < k; i++) {
                shader s = shader_k(9000u + 3u * (uint32_t)i, 100 * 1024);
                VkShaderModule m = module_of(&s);
                VkPipeline p = VK_NULL_HANDLE;
                if (m && pipe_of(m, &p) == VK_SUCCESS && p && run(p, s.k)) right++;
                if (p) vkDestroyPipeline(dev, p, NULL);
                vkDestroyShaderModule(dev, m, NULL);
                free(s.code);
            }
        char d[120];
        snprintf(d, sizeof(d), "%d distinct 100 KB modules x 2 rounds: %d of %d right", k, right, 2 * k);
        step(right == 2 * k, "distinct", d);
    } else if (!strcmp(mode, "memo")) { /* the repeat cost: one create of each size, then N repeats of it timed ("T repeat<KB>k <us each>") */
        static const size_t kb[2] = {160, 336};
        for (int z = 0; z < 2; z++) {
            shader s = shader_k(7000u + (uint32_t)z, kb[z] * 1024);
            vkDestroyShaderModule(dev, module_of(&s), NULL);
            int k = n ? n : 100;
            double t0 = now_us(), worst = 0;
            for (int i = 0; i < k; i++) {
                double a = now_us();
                VkShaderModule m = module_of(&s);
                double b = now_us();
                if (b - a > worst) worst = b - a;
                vkDestroyShaderModule(dev, m, NULL);
            }
            printf("T repeat%zuk %.1f worst %.1f (%zu bytes)\n", kb[z], (now_us() - t0) / k, worst, s.size);
            free(s.code);
        }
        step(1, "memo", "timed");
    } else if (!strcmp(mode, "modfile") && argc > 3) { /* profiling aid: N creates of the module in file argv[3] */
        FILE *f = fopen(argv[3], "rb");
        shader s = {NULL, 0, 0};
        if (f) {
            fseek(f, 0, SEEK_END);
            s.size = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            s.code = malloc(s.size);
            if (fread(s.code, 1, s.size, f) != s.size) s.size = 0;
            fclose(f);
        }
        double t0 = now_us();
        int k = n ? n : 200;
        for (int i = 0; i < k; i++) vkDestroyShaderModule(dev, module_of(&s), NULL);
        printf("T modfile %zu %.1f\n", s.size, (now_us() - t0) / k);
        free(s.code);
    } else if (!strcmp(mode, "modloop")) { /* profiling aid: N creates of one 200 KB module */
        shader s = shader_k(9, 200 * 1024);
        for (int i = 0; i < (n ? n : 5000); i++) vkDestroyShaderModule(dev, module_of(&s), NULL);
        free(s.code);
    } else if (!strcmp(mode, "all")) {
        do_repeat(100);
        do_values(24);
        do_fail();
        do_threads(300);
    } else {
        printf("FAILED: unknown mode %s\n", mode);
        return 2;
    }
    vkQueueWaitIdle(queue);
    if (fails) printf("FAILED: %d\n", fails);
    else printf("OK\n");
    fflush(stdout);
    return fails ? 1 : 0;
}
