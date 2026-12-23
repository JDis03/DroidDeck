/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * lazypipe_check (LAZYPIPE, host/lazypipe_test.sh): many pipelines made, few bound, as RE Village
 * makes ~12.7k at its title and binds ~160. Every step makes the same set (so a second run finds all of them in the server's
 * pipeline cache):
 *   G0..G399  graphics pipelines, one render pass, each with its own specialization data (a constant the shader does not use:
 *             a key of its own) and its own 8x8 viewport tile (tile i % 64 of a 64x64 target: a wrong pipeline draws elsewhere);
 *             G9 allows derivatives, G11 is destroyed right after its create, G12 names a pipeline layout destroyed right after it;
 *   D         a derivative of G9 (basePipelineHandle), tile 13;
 *   FR        (only where pipelineCreationCacheControl is offered) G14's create info with FAIL_ON_PIPELINE_COMPILE_REQUIRED
 *             ("failreq <VkResult>" printed; never bound);
 *   C0..C39   compute pipelines (bitwise_check's shader), each with its own specialization data;
 *   CI        a compute pipeline whose layout holds an immutable sampler (never deferred: a driver may refuse such a layout, as
 *             Mali and the Xclipse refuse immutable YCbCr samplers in compute layouts);
 *   CL        a compute pipeline whose layout is A (C's) in the learn step and B (a larger push range: the same pipeline key) in
 *             every other step (a key made with layout A is not made-good with layout B: not deferred);
 *   the shader modules are destroyed right after the creates (DXVK's and vkd3d's habit).
 * Steps (argv[1]):
 *   learn    binds G1-G4 and C1 (one draw / dispatch each), prints "image <hash>" and "compute <sum>", holds 7 s (the server's
 *            memory line), destroys everything;
 *   lazy     binds G1-G4, G5-G8, G12 (its layout gone) and D in one render pass, G10 inside a secondary command buffer executed
 *            in a second one, C1; prints the same lines, holds 7 s, then vkDestroyDevice with every pipeline left alive;
 *   latency  one command buffer binding G20-G35 (16 pipelines never bound before), destroys everything;
 *   probe    creates everything as learn does and binds NOTHING, destroys everything (a game's short first device: RE8's
 * re8.exe makes 36 pipelines on a device it destroys 0.25 s later, G925 tablet learn-try2 srv.log:2212-2246);
 *   dup      as learn, and creates G20-G29 a second time (R0-R9: the same create infos, in-session repeats) after the first
 *            ones; binds G1-G4 and R1 (G21's repeat), destroys everything;
 * evict (PIPEEVICT, host/pipeevict_test.sh) the creates of "lazy", then: a command buffer recording G1-G4 + C1 is ended (its binds
 *            are replayed at once: bound pipelines), the process waits argv[2] seconds (12) while a server with VKBRIDGE_PIPE_EVICT=1 and low memory imitated evicts the never-bound ones,
 *            then submits it ("image A"), makes a derivative D2 of G9 (G9 was evicted: made first as the base), binds G5-G8, G12, D, D2 and G10 (secondary) in a second one
 *            ("image B": the same picture as "lazy"'s once G1-G4 are in), destroys G20-G29 while evicted, and leaves the rest alive at vkDestroyDevice;
 *   evictrace (PIPEEVICT; argv[2] = seconds to wait first, 7) G0-G399 made one by one, and after each create a command buffer (a render pass of its own, loaded) drawing a pipeline
 *            chosen from those made so far (some young, some old, some bound already) is submitted and waited for, 2 ms apart, so binds race the server's evictor
 *            (age 0.02 s, tick 50 ms in host/pipeevict_test.sh); then a sweep binds every pipeline once (20 a buffer). Prints "image <hash>" of the one picture;
 *   async    only G0-G11, each created after a 150 ms pause (so the server's async layer, VKBRIDGE_ASYNC_COMPILE=3 with a slow
 *            compile imitated, has a worker free and hands back a stand-in of its own); binds G1-G8; prints "image <hash>".
 * Prints "OK" last, or "FAIL <what>" lines and "FAILED".
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const uint32_t spv_vert[] = {
#include "cullmode_vert.inc"
};
static const uint32_t spv_frag[] = {
#include "dynstate_frag.inc"
};
static const uint32_t spv_comp[] = {
#include "bitwise_comp.inc"
};

#define W 64
#define NG 400
#define NC 40
#define NBUF 21

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static int fails;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceQueueFamilyProperties);
I(vkGetPhysicalDeviceMemoryProperties); I(vkGetPhysicalDeviceFeatures2); I(vkCreateDevice); I(vkGetDeviceProcAddr); I(vkDestroyInstance);
I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkDestroyCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer);
I(vkEndCommandBuffer); I(vkQueueSubmit); I(vkQueueWaitIdle); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory);
I(vkBindBufferMemory); I(vkMapMemory); I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkBindImageMemory); I(vkCreateImageView);
I(vkCreateRenderPass); I(vkCreateFramebuffer); I(vkCreateShaderModule); I(vkDestroyShaderModule); I(vkCreatePipelineLayout);
I(vkDestroyPipelineLayout); I(vkCreateGraphicsPipelines); I(vkCreateComputePipelines); I(vkDestroyPipeline); I(vkCmdBeginRenderPass);
I(vkCmdEndRenderPass); I(vkCmdBindPipeline); I(vkCmdPushConstants); I(vkCmdDraw); I(vkCmdDispatch); I(vkCmdCopyImageToBuffer);
I(vkCmdPipelineBarrier); I(vkCmdExecuteCommands); I(vkCmdBindDescriptorSets); I(vkCreateDescriptorSetLayout); I(vkCreateDescriptorPool);
I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets); I(vkDestroyDevice); I(vkCreateSampler);
#undef I

static void fail(const char *what, int r)
{
    printf("FAIL %s (%d)\n", what, r);
    fflush(stdout);
    fails++;
}

static VkPhysicalDeviceMemoryProperties mp;
static uint32_t find_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkRenderPass rp_clear, rp_load;
static VkFramebuffer fb;
static VkImage color;
static VkBuffer rbuf, cbuf;
static uint8_t *rb;
static uint32_t *cmap;
static VkCommandPool cpool;
static VkPipelineLayout gl, gl2, cl, cl_b, cl_imm;
static VkShaderModule vs, fs, cs;
static VkDescriptorSet cset;
static VkPipeline G[NG], D, FR, C[NC], CI, CL;
static int have_fr;

typedef struct {
    uint32_t x;
    float f;
    uint32_t v[2], m[2];
} cpush;

static VkResult gfx(int i, VkPipelineCreateFlags flags, VkPipeline base, VkPipelineLayout layout, VkPipeline *out)
{
    uint32_t spec = 1000u + (uint32_t)i;
    VkSpecializationMapEntry me = {100, 0, 4}; /* SpecId 100: not in the shader (only the key differs) */
    VkSpecializationInfo si = {1, &me, 4, &spec};
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", &si},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL},
    };
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    int tile = (i < 0 ? 13 : i) % 64;
    VkViewport vp = {(float)(tile % 8 * 8), (float)(tile / 8 * 8), 8, 8, 0, 1};
    VkRect2D sc = {{0, 0}, {W, W}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0}};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, flags, 2, stages, &vi, &ia, NULL, &vps, &rs, &ms,
                                       NULL, &cbs, NULL, layout, rp_clear, 0, base, -1};
    *out = VK_NULL_HANDLE;
    return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, out);
}

static VkResult comp_l(int i, VkPipelineLayout layout, VkPipeline *out);
static VkResult comp(int i, VkPipeline *out) { return comp_l(i, cl, out); }
static VkResult comp_l(int i, VkPipelineLayout layout, VkPipeline *out)
{
    uint32_t spec = 5000u + (uint32_t)i;
    VkSpecializationMapEntry me = {100, 0, 4};
    VkSpecializationInfo si = {1, &me, 4, &spec};
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, cs,
                                                 "main", &si};
    ci.layout = layout;
    ci.basePipelineIndex = -1;
    *out = VK_NULL_HANDLE;
    return vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, out);
}

static void draw(VkCommandBuffer cb, VkPipeline p, int k)
{
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    float pc[8] = {(k * 37 % 255) / 255.0f, (k * 91 % 255) / 255.0f, (k * 53 % 255) / 255.0f, 1, 0, 0, 0, 0};
    vkCmdPushConstants(cb, gl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

static VkCommandBuffer cb_new(VkCommandBufferLevel level)
{
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, level, 1};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(dev, &ai, &cb)) fail("command buffer", -1);
    return cb;
}

static void rp_begin(VkCommandBuffer cb, VkRenderPass rp, VkSubpassContents contents)
{
    VkClearValue clear = {.color = {.float32 = {0, 0, 0, 0}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {W, W}}, 1, &clear};
    vkCmdBeginRenderPass(cb, &rbi, contents);
}

/* the target and the compute buffer read back, submitted and waited for; prints their hashes */
static void finish_run(VkCommandBuffer cb, int compute);
static void finish_rec(VkCommandBuffer cb, int compute)
{
    if (compute) {
        cpush p = {0x10u, 4.0f, {0xF0F0u, 0x1234u}, {0xFF00u, 0x0FF0u}};
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, C[1]);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cl, 0, 1, &cset, 0, NULL);
        vkCmdPushConstants(cb, cl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        vkCmdDispatch(cb, 1, 1, 1);
    }
    VkBufferImageCopy cp = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, W, 1}};
    vkCmdCopyImageToBuffer(cb, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &cp);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0,
                         NULL);
    VkResult r = vkEndCommandBuffer(cb);
    if (r) fail("vkEndCommandBuffer", r);
}

static void finish(VkCommandBuffer cb, int compute)
{
    finish_rec(cb, compute);
    finish_run(cb, compute);
}

static void finish_run(VkCommandBuffer cb, int compute)
{
    VkResult r;
    memset(rb, 0x55, W * W * 4);
    if (compute) memset(cmap, 0xAB, NBUF * 4);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    if ((r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE)) || (r = vkQueueWaitIdle(queue))) fail("submit", r);
    uint32_t h = 2166136261u;
    for (int i = 0; i < W * W * 4; i++) h = (h ^ rb[i]) * 16777619u;
    int drawn = 0;
    for (int i = 0; i < W * W; i++) drawn += rb[i * 4 + 3] != 0;
    printf("image %08x (%d pixels drawn)\n", h, drawn);
    if (compute) {
        uint32_t s = 2166136261u;
        for (int i = 0; i < NBUF; i++) s = (s ^ cmap[i]) * 16777619u;
        printf("compute %08x\n", s);
    }
    fflush(stdout);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

int main(int argc, char **argv)
{
    const char *step = argc > 1 ? argv[1] : "learn";
    int learn = !strcmp(step, "learn"), lazy = !strcmp(step, "lazy"), latency = !strcmp(step, "latency"), async = !strcmp(step, "async");
    int probe = !strcmp(step, "probe"), dup = !strcmp(step, "dup"), evict = !strcmp(step, "evict"), race = !strcmp(step, "evictrace");
    int wait_s = argc > 2 ? atoi(argv[2]) : race ? 7 : 12;
    if (!learn && !lazy && !latency && !async && !probe && !dup && !evict && !race) {
        printf("FAIL unknown step %s\n", step);
        return 2;
    }
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAIL no libvulkan\n"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "lazypipe_check", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) { printf("FAIL vkCreateInstance\n"); return 1; }
#define L(name) name = (PFN_##name)gipa(inst, #name)
    L(vkEnumeratePhysicalDevices); L(vkGetPhysicalDeviceProperties); L(vkGetPhysicalDeviceQueueFamilyProperties);
    L(vkGetPhysicalDeviceMemoryProperties); L(vkGetPhysicalDeviceFeatures2); L(vkCreateDevice); L(vkGetDeviceProcAddr); L(vkDestroyInstance);
#undef L
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) { printf("FAIL no GPU\n"); return 1; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t qfam = 0;
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)) qfam++;
    VkPhysicalDevicePipelineCreationCacheControlFeatures ccf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES};
    if (VK_API_VERSION_MINOR(props.apiVersion) >= 3 && vkGetPhysicalDeviceFeatures2) {
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &ccf};
        vkGetPhysicalDeviceFeatures2(pd, &f2);
        have_fr = ccf.pipelineCreationCacheControl == VK_TRUE;
    }
    ccf.pNext = NULL;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, have_fr ? &ccf : NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAIL vkCreateDevice\n"); return 1; }
#define D_(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    D_(vkGetDeviceQueue); D_(vkCreateCommandPool); D_(vkDestroyCommandPool); D_(vkAllocateCommandBuffers); D_(vkBeginCommandBuffer);
    D_(vkEndCommandBuffer); D_(vkQueueSubmit); D_(vkQueueWaitIdle); D_(vkCreateBuffer); D_(vkGetBufferMemoryRequirements);
    D_(vkAllocateMemory); D_(vkBindBufferMemory); D_(vkMapMemory); D_(vkCreateImage); D_(vkGetImageMemoryRequirements);
    D_(vkBindImageMemory); D_(vkCreateImageView); D_(vkCreateRenderPass); D_(vkCreateFramebuffer); D_(vkCreateShaderModule);
    D_(vkDestroyShaderModule); D_(vkCreatePipelineLayout); D_(vkDestroyPipelineLayout); D_(vkCreateGraphicsPipelines);
    D_(vkCreateComputePipelines); D_(vkDestroyPipeline); D_(vkCmdBeginRenderPass); D_(vkCmdEndRenderPass); D_(vkCmdBindPipeline);
    D_(vkCmdPushConstants); D_(vkCmdDraw); D_(vkCmdDispatch); D_(vkCmdCopyImageToBuffer); D_(vkCmdPipelineBarrier);
    D_(vkCmdExecuteCommands); D_(vkCmdBindDescriptorSets); D_(vkCreateDescriptorSetLayout); D_(vkCreateDescriptorPool);
    D_(vkAllocateDescriptorSets); D_(vkUpdateDescriptorSets); D_(vkDestroyDevice); D_(vkCreateSampler);
#undef D_
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkResult r;

    /* the target, its readback buffer, the compute buffer */
    {
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {W, W, 1}, 1, 1,
                                VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                                VK_IMAGE_LAYOUT_UNDEFINED};
        VkMemoryRequirements mr;
        VkDeviceMemory m;
        if (vkCreateImage(dev, &ii, NULL, &color)) { fail("image", -1); goto out; }
        vkGetImageMemoryRequirements(dev, color, &mr);
        uint32_t t = find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (t == UINT32_MAX) t = find_type(mr.memoryTypeBits, 0);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
        if (vkAllocateMemory(dev, &mai, NULL, &m) || vkBindImageMemory(dev, color, m, 0)) { fail("image memory", -1); goto out; }
        VkBuffer *bufs[2] = {&rbuf, &cbuf};
        void **maps[2] = {(void **)&rb, (void **)&cmap};
        VkDeviceSize sizes[2] = {W * W * 4, NBUF * 4};
        VkBufferUsageFlags use[2] = {VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        for (int i = 0; i < 2; i++) {
            VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, sizes[i], use[i], VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
            if (vkCreateBuffer(dev, &bci, NULL, bufs[i])) { fail("buffer", -1); goto out; }
            vkGetBufferMemoryRequirements(dev, *bufs[i], &mr);
            VkMemoryAllocateInfo bai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                        find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
            if (bai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &bai, NULL, &m) || vkBindBufferMemory(dev, *bufs[i], m, 0) ||
                vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, maps[i])) {
                fail("buffer memory", -1);
                goto out;
            }
        }
        VkImageView view;
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, color, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {0},
                                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(dev, &vci, NULL, &view)) { fail("view", -1); goto out; }
        for (int i = 0; i < 2; i++) { /* clear (the first pass) and load (the pass with the secondary): compatible */
            VkAttachmentDescription att = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, i ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR,
                                           VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                           i ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
            VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ref, NULL, NULL, 0, NULL};
            VkSubpassDependency deps[2] = {
                {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT, 0},
                {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0}};
            VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &sub, 2, deps};
            if (vkCreateRenderPass(dev, &rpci, NULL, i ? &rp_load : &rp_clear)) { fail("render pass", -1); goto out; }
        }
        VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp_clear, 1, &view, W, W, 1};
        if (vkCreateFramebuffer(dev, &fci, NULL, &fb)) { fail("framebuffer", -1); goto out; }
        VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
        if (vkCreateCommandPool(dev, &cpci, NULL, &cpool)) { fail("command pool", -1); goto out; }
    }
    /* modules and layouts */
    {
        VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_vert), spv_vert};
        VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
        VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
        if (vkCreateShaderModule(dev, &smci, NULL, &vs)) { fail("module", -1); goto out; }
        smci.codeSize = sizeof(spv_frag), smci.pCode = spv_frag;
        if (vkCreateShaderModule(dev, &smci, NULL, &fs)) { fail("module", -1); goto out; }
        smci.codeSize = sizeof(spv_comp), smci.pCode = spv_comp;
        if (vkCreateShaderModule(dev, &smci, NULL, &cs)) { fail("module", -1); goto out; }
        if (vkCreatePipelineLayout(dev, &plci, NULL, &gl) || vkCreatePipelineLayout(dev, &plci, NULL, &gl2)) { fail("layout", -1); goto out; }
        VkDescriptorSetLayoutBinding bind = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &bind};
        VkDescriptorSetLayout dsl;
        VkPushConstantRange cpr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cpush)};
        VkPipelineLayoutCreateInfo cplci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &cpr};
        if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl) || vkCreatePipelineLayout(dev, &cplci, NULL, &cl)) { fail("compute layout", -1); goto out; }
        VkPushConstantRange cpr_b = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cpush) + 16}; /* layout B: the key leaves layouts out */
        cplci.pPushConstantRanges = &cpr_b;
        if (vkCreatePipelineLayout(dev, &cplci, NULL, &cl_b)) { fail("compute layout B", -1); goto out; }
        VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        VkSampler smp;
        if (vkCreateSampler(dev, &sci, NULL, &smp)) { fail("sampler", -1); goto out; }
        VkDescriptorSetLayoutBinding ib[2] = {bind, {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &smp}};
        VkDescriptorSetLayoutCreateInfo ilci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, ib};
        VkDescriptorSetLayout idsl;
        cplci.pPushConstantRanges = &cpr;
        cplci.pSetLayouts = &idsl;
        if (vkCreateDescriptorSetLayout(dev, &ilci, NULL, &idsl) || vkCreatePipelineLayout(dev, &cplci, NULL, &cl_imm)) { fail("immutable-sampler layout", -1); goto out; }
        cplci.pSetLayouts = &dsl;
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
        VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
        VkDescriptorPool dp;
        VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, 0, 1, &dsl};
        if (vkCreateDescriptorPool(dev, &dpci, NULL, &dp) || (dsai.descriptorPool = dp, vkAllocateDescriptorSets(dev, &dsai, &cset))) {
            fail("descriptors", -1);
            goto out;
        }
        VkDescriptorBufferInfo dbi = {cbuf, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cset, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi};
        vkUpdateDescriptorSets(dev, 1, &wr, 0, NULL);
    }
    /* the pipelines */
    int ng = async ? 12 : NG;
    double t0 = now_ms();
    if (race) {
        struct timespec ts = {wait_s, 0};
        nanosleep(&ts, NULL); /* the server's memory thread says "low" after its first 5 s */
    }
    for (int i = 0; i < ng; i++) {
        if (async) usleep(150000);
        VkPipelineCreateFlags f = i == 9 ? VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT : 0;
        if ((r = gfx(i, f, VK_NULL_HANDLE, i == 12 ? gl2 : gl, &G[i]))) { fail("graphics pipeline", r); goto out; }
        if (i == 11) vkDestroyPipeline(dev, G[11], NULL), G[11] = VK_NULL_HANDLE; /* never bound */
        if (race) {
            int j = (i * 37) % (i + 1);
            if (!G[j]) j = 10 < i ? 10 : 0;
            VkCommandBuffer cb = cb_new(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
            VkCommandBufferBeginInfo rbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vkBeginCommandBuffer(cb, &rbi);
            rp_begin(cb, i == 0 ? rp_clear : rp_load, VK_SUBPASS_CONTENTS_INLINE);
            draw(cb, G[j], j);
            vkCmdEndRenderPass(cb);
            vkEndCommandBuffer(cb);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
            if ((r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE)) || (r = vkQueueWaitIdle(queue))) fail("race submit", r);
            usleep(2000);
        }
    }
    if (!async && !race) {
        if ((r = gfx(-1, VK_PIPELINE_CREATE_DERIVATIVE_BIT, G[9], gl, &D))) { fail("derivative pipeline", r); goto out; }
        if (have_fr) {
            r = gfx(14, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, VK_NULL_HANDLE, gl, &FR);
            printf("failreq %d\n", r);
            if (r != VK_SUCCESS && r != VK_PIPELINE_COMPILE_REQUIRED) fail("FAIL_ON_PIPELINE_COMPILE_REQUIRED create", r);
        }
        for (int i = 0; i < NC; i++)
            if ((r = comp(i, &C[i]))) { fail("compute pipeline", r); goto out; }
        if ((r = comp_l(1000, cl_imm, &CI))) { fail("immutable-sampler compute pipeline", r); goto out; }
        if ((r = comp_l(1001, learn || probe || dup ? cl : cl_b, &CL))) { fail("layout A/B compute pipeline", r); goto out; }
    }
    VkPipeline R[10] = {0};
    for (int i = 0; dup && i < 10; i++)
        if ((r = gfx(20 + i, 0, VK_NULL_HANDLE, gl, &R[i]))) { fail("repeat graphics pipeline", r); goto out; }
    printf("created %d graphics, %d compute in %.0f ms\n", ng + !async, async ? 0 : NC + 2, now_ms() - t0);
    vkDestroyShaderModule(dev, vs, NULL), vkDestroyShaderModule(dev, fs, NULL), vkDestroyShaderModule(dev, cs, NULL);
    vkDestroyPipelineLayout(dev, gl2, NULL); /* G12's, before G12 is first bound */
    vs = fs = cs = VK_NULL_HANDLE;

    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (evict) {
        VkCommandBuffer pre = cb_new(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        vkBeginCommandBuffer(pre, &bi);
        rp_begin(pre, rp_clear, VK_SUBPASS_CONTENTS_INLINE);
        for (int k = 1; k <= 4; k++) draw(pre, G[k], k);
        vkCmdEndRenderPass(pre);
        finish_rec(pre, 1); /* ended, not submitted: its binds were replayed (G1-G4, C1 bound) before the wait */
        struct timespec ts = {wait_s, 0};
        nanosleep(&ts, NULL); /* the server evicts the never-bound pipelines (memory low imitated) */
        printf("slept %d s\n", wait_s);
        fflush(stdout);
        finish_run(pre, 1); /* image A */
        VkPipeline D2 = VK_NULL_HANDLE;
        VkPipelineLayout dl = gl;
        (void)dl;
        /* a derivative of the evicted G9: its base is made first. Modules are gone: the derivative is created from fresh ones. */
        VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_vert), spv_vert};
        vkCreateShaderModule(dev, &smci, NULL, &vs);
        smci.codeSize = sizeof(spv_frag), smci.pCode = spv_frag;
        vkCreateShaderModule(dev, &smci, NULL, &fs);
        if ((r = gfx(-2, VK_PIPELINE_CREATE_DERIVATIVE_BIT, G[9], gl, &D2))) fail("derivative of an evicted pipeline", r);
        vkDestroyShaderModule(dev, vs, NULL), vkDestroyShaderModule(dev, fs, NULL);
        vs = fs = VK_NULL_HANDLE;
        VkCommandBuffer sec = cb_new(VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        VkCommandBufferInheritanceInfo inh = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, NULL, rp_load, 0, fb};
        VkCommandBufferBeginInfo sbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inh};
        vkBeginCommandBuffer(sec, &sbi);
        draw(sec, G[10], 10);
        if ((r = vkEndCommandBuffer(sec))) fail("secondary end", r);
        VkCommandBuffer cb = cb_new(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        vkBeginCommandBuffer(cb, &bi);
        rp_begin(cb, rp_clear, VK_SUBPASS_CONTENTS_INLINE);
        for (int k = 1; k <= 8; k++) draw(cb, G[k], k);
        draw(cb, G[12], 12);
        draw(cb, D, 13);
        draw(cb, D2, 14);
        vkCmdEndRenderPass(cb);
        rp_begin(cb, rp_load, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
        vkCmdExecuteCommands(cb, 1, &sec);
        vkCmdEndRenderPass(cb);
        finish(cb, 1); /* image B */
        for (int i = 20; i < 30; i++) vkDestroyPipeline(dev, G[i], NULL), G[i] = VK_NULL_HANDLE; /* destroyed while evicted, never bound */
        struct timespec t2 = {1, 0};
        nanosleep(&t2, NULL);
        vkDestroyDevice(dev, NULL);
        dev = VK_NULL_HANDLE;
        printf("device destroyed with its pipelines alive\n");
        goto out;
    }
    if (lazy) { /* the secondary first: replayed at its own vkEndCommandBuffer */
        VkCommandBuffer sec = cb_new(VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        VkCommandBufferInheritanceInfo inh = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, NULL, rp_load, 0, fb};
        VkCommandBufferBeginInfo sbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inh};
        vkBeginCommandBuffer(sec, &sbi);
        draw(sec, G[10], 10);
        if ((r = vkEndCommandBuffer(sec))) fail("secondary end", r);
        VkCommandBuffer cb = cb_new(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        vkBeginCommandBuffer(cb, &bi);
        rp_begin(cb, rp_clear, VK_SUBPASS_CONTENTS_INLINE);
        for (int k = 1; k <= 8; k++) draw(cb, G[k], k);
        draw(cb, G[12], 12);
        draw(cb, D, 13);
        vkCmdEndRenderPass(cb);
        rp_begin(cb, rp_load, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
        vkCmdExecuteCommands(cb, 1, &sec);
        vkCmdEndRenderPass(cb);
        finish(cb, 1);
    } else if (race) { /* the sweep: every pipeline bound once, 20 a buffer, then the picture */
        for (int a = 0; a < ng; a += 20) {
            VkCommandBuffer cb = cb_new(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
            vkBeginCommandBuffer(cb, &bi);
            rp_begin(cb, rp_load, VK_SUBPASS_CONTENTS_INLINE);
            for (int j = a; j < a + 20 && j < ng; j++)
                if (G[j]) draw(cb, G[j], j);
            vkCmdEndRenderPass(cb);
            vkEndCommandBuffer(cb);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
            if ((r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE)) || (r = vkQueueWaitIdle(queue))) fail("sweep submit", r);
        }
        VkCommandBuffer cb = cb_new(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        vkBeginCommandBuffer(cb, &bi);
        finish(cb, 0);
    } else if (!probe) {
        VkCommandBuffer cb = cb_new(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        vkBeginCommandBuffer(cb, &bi);
        rp_begin(cb, rp_clear, VK_SUBPASS_CONTENTS_INLINE);
        int a = learn || dup ? 1 : latency ? 20 : 1, b = learn || dup ? 4 : latency ? 35 : 8;
        for (int k = a; k <= b; k++) draw(cb, G[k], k);
        if (dup) draw(cb, R[1], 21);
        vkCmdEndRenderPass(cb);
        double tf = now_ms();
        finish(cb, learn || dup);
        if (latency) printf("latency: 16 first binds, submit to done %.1f ms\n", now_ms() - tf);
    }
    if (learn || lazy) {
        struct timespec ts = {7, 0};
        nanosleep(&ts, NULL); /* the server's memory line prints every ~5 s while something changed */
    }
    if (lazy) { /* every pipeline left alive: the server's device end takes them */
        vkDestroyDevice(dev, NULL);
        dev = VK_NULL_HANDLE;
        printf("device destroyed with its pipelines alive\n");
        goto out;
    }
    for (int i = 0; i < ng; i++)
        if (G[i]) vkDestroyPipeline(dev, G[i], NULL);
    if (D) vkDestroyPipeline(dev, D, NULL);
    if (FR) vkDestroyPipeline(dev, FR, NULL);
    for (int i = 0; i < NC; i++)
        if (C[i]) vkDestroyPipeline(dev, C[i], NULL);
    if (CI) vkDestroyPipeline(dev, CI, NULL);
    if (CL) vkDestroyPipeline(dev, CL, NULL);
    for (int i = 0; i < 10; i++)
        if (R[i]) vkDestroyPipeline(dev, R[i], NULL);
    vkDestroyCommandPool(dev, cpool, NULL);
    vkDestroyDevice(dev, NULL);
    dev = VK_NULL_HANDLE;
out:
    if (dev) vkDestroyDevice(dev, NULL);
    printf("%s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
