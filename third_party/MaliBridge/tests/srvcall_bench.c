/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * srvcall_bench (SRVCALL, 2026-11-29): the server's CPU per replayed command for a DXVK-like (Dark Souls III shaped) frame,
 * through the bridge on the host. Not a pass/fail test: it prints the server's CPU time per frame and per command.
 * The G925 tablet's DS3 frame (r6 server log, 10 s windows at 24 fps): ~72 render passes and ~6.4 submits a frame; the draw mix
 * is not logged on the device, so the per-draw sequence is DXVK's for a D3D11 draw on a device with extended dynamic state:
 *   pipeline change (1 in PIPE_EVERY draws): vkCmdBindPipeline + 4 dynamic states (cull, front face, depth test/write)
 *   every draw: vkCmdBindDescriptorSets (set 0, 2 dynamic offsets), vkCmdBindVertexBuffers2 (1 binding with stride), vkCmdDrawIndexed
 *   every 2nd draw: a second vkCmdBindDescriptorSets (set 1); every 3rd: vkCmdBindIndexBuffer; every 4th: vkCmdPushConstants
 *   per pass: vkCmdPipelineBarrier2, vkCmdBeginRendering, vkCmdSetViewport, vkCmdSetScissor, ..., vkCmdEndRendering
 *   per frame: SETS descriptor sets allocated from a per-frame pool and written (vkUpdateDescriptorSets, async requests),
 *              CBS command buffers (own pool each, vkResetCommandPool per frame), each its own vkQueueSubmit2, one fence wait.
 * usage: srvcall_bench [frames=600] [draws=1500] [passes=72] [cbs=6] [pipes=600] [sets=300] [pipe_every=4]
 * The server's pid comes from VKB_SERVER_PID (host/server_start.sh); its CPU (utime+stime of every thread, and of the busiest
 * thread) is read from /proc before and after the timed frames (the first 30 frames warm up and are not counted).
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const uint32_t spv_vert[] = {
#include "dynstate_vert.inc"
};
static const uint32_t spv_frag[] = {
#include "dynstate_frag.inc"
};

#define W 16
#define MAXCB 32

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkPhysicalDeviceMemoryProperties mp;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties);
I(vkCreateDevice); I(vkGetDeviceProcAddr); I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkResetCommandPool); I(vkAllocateCommandBuffers);
I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkQueueSubmit2); I(vkCreateFence); I(vkWaitForFences); I(vkResetFences);
I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory); I(vkBindBufferMemory); I(vkMapMemory); I(vkCreateImage);
I(vkGetImageMemoryRequirements); I(vkBindImageMemory); I(vkCreateImageView); I(vkCreateSampler); I(vkCreateShaderModule);
I(vkCreateDescriptorSetLayout); I(vkCreatePipelineLayout); I(vkCreateGraphicsPipelines); I(vkCreateDescriptorPool);
I(vkResetDescriptorPool); I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets); I(vkCmdBeginRendering); I(vkCmdEndRendering);
I(vkCmdBindPipeline); I(vkCmdBindDescriptorSets); I(vkCmdBindVertexBuffers2); I(vkCmdBindIndexBuffer); I(vkCmdPushConstants);
I(vkCmdDrawIndexed); I(vkCmdSetViewport); I(vkCmdSetScissor); I(vkCmdSetCullMode); I(vkCmdSetFrontFace); I(vkCmdSetDepthTestEnable);
I(vkCmdSetDepthWriteEnable); I(vkCmdPipelineBarrier2); I(vkDeviceWaitIdle);
#undef I

static uint32_t find_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkBuffer host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b = VK_NULL_HANDLE;
    if (vkCreateBuffer(dev, &bci, NULL, &b)) return VK_NULL_HANDLE;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, b, &r);
    uint32_t t = find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    VkDeviceMemory m;
    if (t == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b, m, 0) ||
        vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map))
        return VK_NULL_HANDLE;
    return b;
}

static VkImage device_image(VkFormat fmt, VkImageUsageFlags usage)
{
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, fmt, {W, W, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_TILING_OPTIMAL, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img = VK_NULL_HANDLE;
    if (vkCreateImage(dev, &ci, NULL, &img)) return VK_NULL_HANDLE;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    uint32_t t = find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) t = find_type(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
    VkDeviceMemory m;
    if (vkAllocateMemory(dev, &ai, NULL, &m) || vkBindImageMemory(dev, img, m, 0)) return VK_NULL_HANDLE;
    return img;
}

static VkImageView view_of(VkImage img, VkFormat fmt, VkImageAspectFlags asp)
{
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, fmt, {0}, {asp, 0, 1, 0, 1}};
    VkImageView v = VK_NULL_HANDLE;
    vkCreateImageView(dev, &vci, NULL, &v);
    return v;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* the server's CPU ticks: all threads, and the busiest thread's since the last call (per tid table) */
#define MAXT 512
static int tids[MAXT], ntid;
static unsigned long long tt0[MAXT];
/* ns on the CPU (schedstat's first field: exact, not 10 ms ticks) */
static unsigned long long stat_ticks(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long long v = 0;
    if (fscanf(f, "%llu", &v) != 1) v = 0;
    fclose(f);
    return v;
}
static unsigned long long thread_ticks(int pid, int tid);
static unsigned long long proc_ticks(int pid) /* every thread's */
{
    char p[64];
    snprintf(p, sizeof p, "/proc/%d/task", pid);
    DIR *d = opendir(p);
    unsigned long long v = 0;
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)))
        if (atoi(e->d_name) > 0) v += thread_ticks(pid, atoi(e->d_name));
    closedir(d);
    return v;
}
static unsigned long long thread_ticks(int pid, int tid)
{
    char p[96];
    snprintf(p, sizeof p, "/proc/%d/task/%d/schedstat", pid, tid);
    return stat_ticks(p);
}
static void threads_mark(int pid)
{
    char p[64];
    snprintf(p, sizeof p, "/proc/%d/task", pid);
    DIR *d = opendir(p);
    ntid = 0;
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && ntid < MAXT) {
        int t = atoi(e->d_name);
        if (t <= 0) continue;
        tids[ntid] = t;
        tt0[ntid++] = thread_ticks(pid, t);
    }
    closedir(d);
}
static unsigned long long threads_busiest(int pid, char *name, size_t cap)
{
    unsigned long long best = 0;
    int bt = 0;
    for (int i = 0; i < ntid; i++) {
        unsigned long long t = thread_ticks(pid, tids[i]);
        unsigned long long d = t >= tt0[i] ? t - tt0[i] : 0;
        if (d > best) best = d, bt = tids[i];
        if (getenv("SRVCALL_THREADS") && d > 1000000ull) {
            char p[96], nm[32] = "";
            snprintf(p, sizeof p, "/proc/%d/task/%d/comm", pid, tids[i]);
            FILE *f = fopen(p, "r");
            if (f) { if (fgets(nm, sizeof nm, f)) nm[strcspn(nm, "\n")] = 0; fclose(f); }
            fprintf(stderr, "thread %d %s: %.1f ms\n", tids[i], nm, d / 1e6);
        }
    }
    char p[96];
    snprintf(p, sizeof p, "/proc/%d/task/%d/comm", pid, bt);
    FILE *f = fopen(p, "r");
    name[0] = 0;
    if (f) {
        if (fgets(name, (int)cap, f)) name[strcspn(name, "\n")] = 0;
        fclose(f);
    }
    return best;
}

int main(int argc, char **argv)
{
    int frames = argc > 1 ? atoi(argv[1]) : 600, draws = argc > 2 ? atoi(argv[2]) : 1500, passes = argc > 3 ? atoi(argv[3]) : 72;
    int ncb = argc > 4 ? atoi(argv[4]) : 6, npipe = argc > 5 ? atoi(argv[5]) : 600, nsets = argc > 6 ? atoi(argv[6]) : 300;
    int pipe_every = argc > 7 ? atoi(argv[7]) : 4;
    if (ncb > MAXCB) ncb = MAXCB;
    if (passes < ncb) passes = ncb;
    const char *sp = getenv("VKB_SERVER_PID");
    int spid = sp ? atoi(sp) : 0;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAILED no libvulkan\n"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "srvcall_bench", 1, "DXVK", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) { printf("FAILED vkCreateInstance\n"); return 1; }
#define L(name) name = (PFN_##name)gipa(inst, #name)
    L(vkEnumeratePhysicalDevices); L(vkGetPhysicalDeviceQueueFamilyProperties); L(vkGetPhysicalDeviceMemoryProperties); L(vkCreateDevice);
    L(vkGetDeviceProcAddr);
#undef L
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) { printf("FAILED no GPU\n"); return 1; }
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE, f13.synchronization2 = VK_TRUE;
    /* DXVK enables robustness2's null descriptors (the bridge emulates robustness2 on Mali): SRVCALL_NO_ROBUST2=1 leaves it out */
    VkPhysicalDeviceRobustness2FeaturesEXT r2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, NULL, VK_TRUE, VK_TRUE, VK_TRUE};
    f13.pNext = &r2;
    const char *exts[] = {"VK_EXT_robustness2"};
    int use_r2 = !getenv("SRVCALL_NO_ROBUST2");
    if (!use_r2) f13.pNext = NULL;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13, 0, 1, &qci, 0, NULL, use_r2 ? 1u : 0u, exts, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAILED vkCreateDevice\n"); return 1; }
#define D(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    D(vkGetDeviceQueue); D(vkCreateCommandPool); D(vkResetCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer);
    D(vkEndCommandBuffer); D(vkQueueSubmit2); D(vkCreateFence); D(vkWaitForFences); D(vkResetFences); D(vkCreateBuffer);
    D(vkGetBufferMemoryRequirements); D(vkAllocateMemory); D(vkBindBufferMemory); D(vkMapMemory); D(vkCreateImage);
    D(vkGetImageMemoryRequirements); D(vkBindImageMemory); D(vkCreateImageView); D(vkCreateSampler); D(vkCreateShaderModule);
    D(vkCreateDescriptorSetLayout); D(vkCreatePipelineLayout); D(vkCreateGraphicsPipelines); D(vkCreateDescriptorPool);
    D(vkResetDescriptorPool); D(vkAllocateDescriptorSets); D(vkUpdateDescriptorSets); D(vkCmdBeginRendering); D(vkCmdEndRendering);
    D(vkCmdBindPipeline); D(vkCmdBindDescriptorSets); D(vkCmdBindVertexBuffers2); D(vkCmdBindIndexBuffer); D(vkCmdPushConstants);
    D(vkCmdDrawIndexed); D(vkCmdSetViewport); D(vkCmdSetScissor); D(vkCmdSetCullMode); D(vkCmdSetFrontFace); D(vkCmdSetDepthTestEnable);
    D(vkCmdSetDepthWriteEnable); D(vkCmdPipelineBarrier2); D(vkDeviceWaitIdle);
#undef D
    vkGetDeviceQueue(dev, qfam, 0, &queue);

    const VkFormat cfmt = VK_FORMAT_R8G8B8A8_UNORM, dfmt = VK_FORMAT_D32_SFLOAT;
    VkImage color = device_image(cfmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    VkImage depth = device_image(dfmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    VkImage tex = device_image(cfmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    VkImageView cview = view_of(color, cfmt, VK_IMAGE_ASPECT_COLOR_BIT), dview = view_of(depth, dfmt, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView tview = view_of(tex, cfmt, VK_IMAGE_ASPECT_COLOR_BIT);
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.maxLod = 1;
    VkSampler smp;
    vkCreateSampler(dev, &sci, NULL, &smp);
    void *map;
    VkBuffer ubo = host_buffer(1 << 20, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
    VkBuffer vbuf = host_buffer(1 << 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &map);
    memset(map, 0, 1 << 16);
    VkBuffer ibuf = host_buffer(1 << 12, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &map);
    uint16_t *ix = map;
    for (int i = 0; i < 1024; i++) ix[i] = (uint16_t)(i % 3);
    if (!ubo || !vbuf || !ibuf || !color || !depth || !tex) { printf("FAILED setup\n"); return 1; }

    /* DXVK-like layout: set 0 = 2 dynamic uniform buffers (vertex + fragment constants), set 1 = 4 textures (combined) + 1 UBO */
    VkDescriptorSetLayoutBinding b0[2] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
                                          {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
    VkDescriptorSetLayoutBinding b1[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
                                          {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo l0 = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b0};
    VkDescriptorSetLayoutCreateInfo l1 = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b1};
    VkDescriptorSetLayout sl[2];
    vkCreateDescriptorSetLayout(dev, &l0, NULL, &sl[0]);
    vkCreateDescriptorSetLayout(dev, &l1, NULL, &sl[1]);
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 2, sl, 1, &pcr};
    VkPipelineLayout layout;
    vkCreatePipelineLayout(dev, &plci, NULL, &layout);
    VkShaderModuleCreateInfo smv = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_vert), spv_vert};
    VkShaderModuleCreateInfo smf = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_frag), spv_frag};
    VkShaderModule mv, mf;
    vkCreateShaderModule(dev, &smv, NULL, &mv);
    vkCreateShaderModule(dev, &smf, NULL, &mf);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, mv, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, mf, "main", NULL}};
    /* DXVK's dynamic state list (extended dynamic state); every pipeline distinct by its static state */
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                                  VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                  VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
    VkPipeline *pipes = calloc((size_t)npipe, sizeof(*pipes));
    double tp = now();
    for (int i = 0; i < npipe; i++) {
        VkVertexInputBindingDescription bd = {0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
        VkVertexInputAttributeDescription ad = {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
        VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &bd, 1, &ad};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
        VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.lineWidth = 1.0f;
        rs.depthBiasEnable = (i >> 1) & 1;
        rs.depthBiasConstantFactor = (float)(i >> 2); /* distinct create infos */
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
        VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthCompareOp = (VkCompareOp)(i % 8);
        ds.maxDepthBounds = 1.0f;
        VkPipelineColorBlendAttachmentState cba = {0};
        cba.blendEnable = i & 1;
        cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        cba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0}};
        VkPipelineDynamicStateCreateInfo dsi = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, sizeof(dyn) / sizeof(dyn[0]), dyn};
        VkPipelineRenderingCreateInfo pr = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &cfmt, dfmt, VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pr, 0, 2, stages, &vi, &ia, NULL, &vps, &rs, &ms,
                                           &ds, &cbs, &dsi, layout, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
        if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipes[i])) { printf("FAILED pipeline %d\n", i); return 1; }
    }
    fprintf(stderr, "srvcall_bench: %d pipelines in %.1f s\n", npipe, now() - tp);

    VkDescriptorPoolSize psz[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, (uint32_t)nsets * 2},
                                   {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, (uint32_t)nsets * 4},
                                   {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, (uint32_t)nsets}};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, (uint32_t)nsets, 3, psz};
    VkDescriptorPool dpool;
    vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);
    VkDescriptorSet *sets = calloc((size_t)nsets, sizeof(*sets));
    VkDescriptorSetLayout *sll = calloc((size_t)nsets, sizeof(*sll));
    for (int i = 0; i < nsets; i++) sll[i] = sl[i & 1];

    VkCommandPool pools[MAXCB];
    VkCommandBuffer cbs[MAXCB];
    for (int i = 0; i < ncb; i++) {
        VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, qfam};
        vkCreateCommandPool(dev, &cpci, NULL, &pools[i]);
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pools[i], VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        vkAllocateCommandBuffers(dev, &ai, &cbs[i]);
    }
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    vkCreateFence(dev, &fci, NULL, &fence);

    unsigned seed = 12345;
    unsigned long long cmds = 0, c0 = 0, t0ticks = 0;
    double w0 = 0;
    const int warm = 30;
    int first_frame = 1;
    for (int fr = 0; fr < frames + warm; fr++) {
        if (fr == warm) {
            cmds = 0;
            if (spid) t0ticks = proc_ticks(spid), threads_mark(spid);
            w0 = now();
        }
        /* descriptors for this frame (async requests) */
        vkResetDescriptorPool(dev, dpool, 0);
        VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, (uint32_t)nsets, sll};
        if (vkAllocateDescriptorSets(dev, &dai, sets)) { printf("FAILED vkAllocateDescriptorSets\n"); return 1; }
        for (int i = 0; i < nsets; i++) {
            VkDescriptorBufferInfo bi[2] = {{ubo, 0, 256}, {ubo, 256, 256}};
            VkDescriptorImageInfo ii[4];
            for (int k = 0; k < 4; k++) ii[k] = (VkDescriptorImageInfo){smp, tview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet w[2];
            if (i & 1) {
                w[0] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[i], 0, 0, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, ii, NULL, NULL};
                w[1] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[i], 1, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, bi, NULL};
            } else {
                w[0] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[i], 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, NULL, &bi[0], NULL};
                w[1] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[i], 1, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, NULL, &bi[1], NULL};
            }
            vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
        }
        int d = 0, p = 0;
        for (int c = 0; c < ncb; c++) {
            vkResetCommandPool(dev, pools[c], 0);
            VkCommandBuffer cb = cbs[c];
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vkBeginCommandBuffer(cb, &bi);
            cmds++;
            int pend = passes * (c + 1) / ncb;
            if (first_frame && c == 0) {
                /* the texture's layout once */
                VkImageMemoryBarrier2 tb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_NONE, 0,
                                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, tex,
                                            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
                VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 0, NULL, 0, NULL, 1, &tb};
                vkCmdPipelineBarrier2(cb, &di);
            }
            for (; p < pend; p++) {
                VkImageMemoryBarrier2 ib[2] = {
                    {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, color,
                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                    {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT,
                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, depth,
                     {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}}};
                VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 0, NULL, 0, NULL, 2, ib};
                vkCmdPipelineBarrier2(cb, &di);
                VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, cview, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                                0, VK_NULL_HANDLE, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, {{{0, 0, 0, 0}}}};
                VkRenderingAttachmentInfo da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, dview, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                                0, VK_NULL_HANDLE, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE, {.depthStencil = {1, 0}}};
                VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, {{0, 0}, {W, W}}, 1, 0, 1, &ca, &da, NULL};
                vkCmdBeginRendering(cb, &ri);
                VkViewport vp = {0, 0, W, W, 0, 1};
                VkRect2D sc = {{0, 0}, {W, W}};
                vkCmdSetViewport(cb, 0, 1, &vp);
                vkCmdSetScissor(cb, 0, 1, &sc);
                cmds += 4;
                int dend = draws * (p + 1) / passes;
                int first = 1;
                for (; d < dend; d++) {
                    seed = seed * 1103515245u + 12345u;
                    if (first || (seed >> 16) % (unsigned)pipe_every == 0) {
                        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[(seed >> 4) % (unsigned)npipe]);
                        vkCmdSetCullMode(cb, (seed >> 9) & 1 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
                        vkCmdSetFrontFace(cb, VK_FRONT_FACE_CLOCKWISE);
                        vkCmdSetDepthTestEnable(cb, (seed >> 10) & 1);
                        vkCmdSetDepthWriteEnable(cb, (seed >> 11) & 1);
                        cmds += 5;
                        first = 0;
                    }
                    uint32_t offs[2] = {(uint32_t)(d & 255) * 256, (uint32_t)((d + 7) & 255) * 256};
                    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &sets[(d * 2) % nsets & ~1], 2, offs);
                    cmds++;
                    if (!(d & 1)) {
                        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &sets[((d * 2) % nsets) | 1], 0, NULL);
                        cmds++;
                    }
                    VkDeviceSize vo = (VkDeviceSize)(d & 63) * 64, vs = 16;
                    vkCmdBindVertexBuffers2(cb, 0, 1, &vbuf, &vo, NULL, &vs);
                    cmds++;
                    if (d % 3 == 0) vkCmdBindIndexBuffer(cb, ibuf, 0, VK_INDEX_TYPE_UINT16), cmds++;
                    if (d % 4 == 0) {
                        float pc[8] = {0, 0, 0, 1, 0.5f, 0, 0, 0};
                        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pc);
                        cmds++;
                    }
                    vkCmdDrawIndexed(cb, 3, 1, 0, 0, 0);
                    cmds++;
                }
                vkCmdEndRendering(cb);
                cmds++;
            }
            vkEndCommandBuffer(cb);
            VkCommandBufferSubmitInfo cbsi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, NULL, cb, 0};
            VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, NULL, 0, 0, NULL, 1, &cbsi, 0, NULL};
            vkQueueSubmit2(queue, 1, &si, c == ncb - 1 ? fence : VK_NULL_HANDLE);
        }
        first_frame = 0;
        vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev, 1, &fence);
    }
    vkDeviceWaitIdle(dev);
    double wall = now() - w0;
    const double tck = 1e9; /* ns: x 1000 / tck = ms */
    if (spid) {
        unsigned long long t1 = proc_ticks(spid);
        char tn[32];
        unsigned long long bt = threads_busiest(spid, tn, sizeof tn);
        c0 = t1 - t0ticks;
        double ms_all = c0 * 1000.0 / tck / frames, ms_top = bt * 1000.0 / tck / frames;
        printf("bench: frames %d draws %d passes %d cbs %d pipes %d sets %d | cmds/frame %.0f | wall %.3f ms/frame | server cpu %.3f ms/frame "
               "(all threads), busiest thread '%s' %.3f ms/frame = %.0f ns/cmd\n",
               frames, draws, passes, ncb, npipe, nsets, (double)cmds / frames, wall * 1000 / frames, ms_all, tn, ms_top,
               ms_top * 1e6 / ((double)cmds / frames));
    } else
        printf("bench: frames %d cmds/frame %.0f wall %.3f ms/frame (no VKB_SERVER_PID: no server CPU)\n", frames, (double)cmds / frames,
               wall * 1000 / frames);
    (void)c0;
    return 0;
}
