/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * memgrind_check: a game's shader churn for the server's memory (host/memory_test.sh). Makes N
 * distinct shader modules of about K KB each (the smoke compute shader with OpSourceContinued text
 * added, so every module's code differs and is valid SPIR-V), a compute pipeline from each, and
 *   --keep      keeps the modules until the end (Zink, DXVK's own shader objects), else
 *   (default)   destroys each module right after its pipeline (vkd3d-proton, DXVK with pipeline
 *               libraries), then
 *   --pipes     keeps the pipelines (a game keeps them), else destroys them as Steam's pre-caching does.
 * Then waits --hold seconds (default 3) so the server's memory line and /proc can be read.
 *   --no-destroy  ends with _exit() and destroys nothing, as a game that is killed or quits without cleaning up (Wine,
 *               Steam's fossilize_replay): the server cleans up after it.
 *   --cmdbufs N   also allocates N command buffers from a pool of its own (destroyed at the end, or left with --no-destroy).
 *   --graphics  vertex and fragment modules in turn (the smoke shaders, each with its own text), a graphics pipeline from each
 *               pair (Steam's pre-cache keeps graphics modules alive: the driver's own memory per module is far larger there)
 *   --per-module P  P compute pipelines from each module (Steam's replayer reuses a module across pipelines), each but the
 *               last destroyed at once; "CREATE pipelines=N us=T per=T/N" gives the time spent in vkCreateComputePipelines
 *               (the cost of making the driver's module per pipeline, host/lazymod A/B); modules_us: in vkCreateShaderModule,
 *               total_per: both per pipeline (lazy driver modules move the driver's module creation into the pipeline call).
 *   memgrind_check [--modules N] [--kb K] [--keep] [--destroy-pipes] [--hold S] [--no-destroy]
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "smoke_spv.h"

/* The smoke shader with `kb` KB of source text in OpSourceContinued after its OpSource. */
static uint32_t *make_code_of(const uint32_t *base, size_t n, unsigned idx, unsigned kb, size_t *size)
{
    size_t at = 0;
    for (size_t w = 5; w < n;) { /* the instruction after OpSource (opcode 3) */
        uint32_t op = base[w] & 0xffff, wc = base[w] >> 16;
        w += wc;
        if (op == 3) {
            at = w;
            break;
        }
    }
    if (!at) return NULL;
    size_t text_words = (size_t)kb * 1024 / 4, chunk = 16000, ops = 0, extra = 0;
    for (size_t left = text_words; left; ops++) {
        size_t c = left > chunk ? chunk : left;
        extra += 1 + c;
        left -= c;
    }
    uint32_t *out = malloc((n + extra) * 4);
    if (!out) return NULL;
    memcpy(out, base, at * 4);
    size_t o = at;
    unsigned seed = idx * 2654435761u + 12345;
    for (size_t left = text_words; left;) {
        size_t c = left > chunk ? chunk : left;
        out[o++] = (uint32_t)((1 + c) << 16) | 2;
        for (size_t i = 0; i < c; i++) {
            uint8_t b[4];
            for (int k = 0; k < 4; k++) {
                seed = seed * 1664525u + 1013904223u;
                b[k] = (uint8_t)('a' + (seed >> 24) % 26);
            }
            if (i == c - 1) b[3] = 0; /* the string's end */
            memcpy(&out[o++], b, 4);
        }
        left -= c;
    }
    memcpy(out + o, base + at, (n - at) * 4);
    *size = (o + (n - at)) * 4;
    return out;
}

static uint32_t *make_code(unsigned idx, unsigned kb, size_t *size)
{
    return make_code_of(spv_smoke_comp, sizeof(spv_smoke_comp) / 4, idx, kb, size);
}

int main(int argc, char **argv)
{
    int modules = 2000, kb = 16, keep = 0, destroy_pipes = 0, hold = 3, no_destroy = 0, cmdbufs = 0, per_module = 1;
    double create_us = 0, module_us = 0;
    int graphics = 0;
    long creates = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--modules") && i + 1 < argc) modules = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--kb") && i + 1 < argc) kb = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cmdbufs") && i + 1 < argc) cmdbufs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--per-module") && i + 1 < argc) per_module = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--graphics")) graphics = 1;
        else if (!strcmp(argv[i], "--hold") && i + 1 < argc) hold = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--keep")) keep = 1;
        else if (!strcmp(argv[i], "--no-destroy")) no_destroy = 1;
        else if (!strcmp(argv[i], "--destroy-pipes")) destroy_pipes = 1;
    }
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL: no libvulkan.so.1\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    VkInstance inst = VK_NULL_HANDLE;
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "memgrind_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAIL: no physical device\n");
        return 1;
    }
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAIL: device\n");
        return 1;
    }
#define GD(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkDestroyDevice);
    GD(vkCreateShaderModule);
    GD(vkDestroyShaderModule);
    GD(vkCreateDescriptorSetLayout);
    GD(vkCreatePipelineLayout);
    GD(vkCreateCommandPool);
    GD(vkAllocateCommandBuffers);
    GD(vkDestroyCommandPool);
    GD(vkCreateComputePipelines);
    GD(vkCreateGraphicsPipelines);
    GD(vkCreateRenderPass);
    GD(vkDestroyPipeline);
    VkDescriptorSetLayoutBinding binds[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                             {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, binds};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
    VkPipelineLayout pl;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl) || vkCreatePipelineLayout(dev, &plci, NULL, &pl)) {
        printf("FAIL: setup\n");
        return 1;
    }
    if (cmdbufs > 0) {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
        VkCommandPool pool;
        VkCommandBuffer *cbs = calloc((size_t)cmdbufs, sizeof(*cbs));
        VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, (uint32_t)cmdbufs};
        if (vkCreateCommandPool(dev, &pci, NULL, &pool) || ((cai.commandPool = pool), vkAllocateCommandBuffers(dev, &cai, cbs))) {
            printf("FAIL: command buffers\n");
            return 1;
        }
        cmd_pool = pool;
    }
    /* graphics: a render pass with one colour attachment, the smoke fragment shader's colour pushed */
    VkAttachmentDescription att = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                   VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar};
    VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &sub};
    VkRenderPass rp = VK_NULL_HANDLE;
    VkPushConstantRange gpcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo gplci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &gpcr};
    VkPipelineLayout gpl = VK_NULL_HANDLE;
    if (graphics && (vkCreateRenderPass(dev, &rpci, NULL, &rp) || vkCreatePipelineLayout(dev, &gplci, NULL, &gpl))) {
        printf("FAIL: graphics setup\n");
        return 1;
    }
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vp = {0, 0, 64, 64, 0, 1};
    VkRect2D sc = {{0, 0}, {64, 64}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL, rs.cullMode = VK_CULL_MODE_NONE, rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba};
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, NULL, &vi, &ia, NULL, &vps, &rs, &ms, NULL, &cb, NULL,
                                        gpl, rp, 0};
    VkShaderModule *mods = calloc((size_t)modules, sizeof(*mods));
    VkPipeline *pipes = calloc((size_t)modules, sizeof(*pipes));
    size_t bytes = 0;
    for (int i = 0; i < modules; i++) {
        size_t size = 0;
        uint32_t *code = !graphics ? make_code((unsigned)i, (unsigned)kb, &size)
                         : i & 1 ? make_code_of(spv_smoke_frag, sizeof(spv_smoke_frag) / 4, (unsigned)i, (unsigned)kb, &size)
                                 : make_code_of(spv_smoke_vert, sizeof(spv_smoke_vert) / 4, (unsigned)i, (unsigned)kb, &size);
        if (!code) {
            printf("FAIL: code\n");
            return 1;
        }
        VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
        struct timespec m0, m1;
        clock_gettime(CLOCK_MONOTONIC, &m0);
        VkResult mr = vkCreateShaderModule(dev, &smci, NULL, &mods[i]);
        clock_gettime(CLOCK_MONOTONIC, &m1);
        module_us += (m1.tv_sec - m0.tv_sec) * 1e6 + (m1.tv_nsec - m0.tv_nsec) / 1e3;
        if (mr) {
            printf("FAIL: module %d\n", i);
            return 1;
        }
        free(code);
        bytes += size;
        VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                                                       mods[i], "main", NULL};
        cpci.layout = pl;
        VkPipelineShaderStageCreateInfo gst[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, i ? mods[i - 1] : VK_NULL_HANDLE, "main", NULL},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, mods[i], "main", NULL}};
        gci.pStages = gst;
        if (graphics && !(i & 1)) continue; /* the vertex module: its pipeline comes with the next (fragment) one */
        for (int k = 0; k < per_module; k++) {
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            VkResult pr = graphics ? vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &pipes[i])
                                   : vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipes[i]);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            create_us += (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
            creates++;
            if (pr) {
                printf("FAIL: pipeline %d\n", i);
                return 1;
            }
            if (k + 1 < per_module) vkDestroyPipeline(dev, pipes[i], NULL);
        }
        if (destroy_pipes) vkDestroyPipeline(dev, pipes[i], NULL), pipes[i] = VK_NULL_HANDLE;
        if (!keep) vkDestroyShaderModule(dev, mods[i], NULL), mods[i] = VK_NULL_HANDLE;
        if (!keep && graphics) vkDestroyShaderModule(dev, mods[i - 1], NULL), mods[i - 1] = VK_NULL_HANDLE;
    }
    printf("CREATE pipelines=%ld us=%.0f per=%.1f modules_us=%.0f total_per=%.1f\n", creates, create_us, creates ? create_us / creates : 0,
           module_us, creates ? (create_us + module_us) / creates : 0);
    printf("MODULES %d bytes=%zu\n", modules, bytes);
    fflush(stdout);
    if (hold > 0) sleep((unsigned)hold);
    if (no_destroy) {
        printf("OK: %d modules of %d KB, exiting without cleanup\n", modules, kb);
        fflush(stdout);
        _exit(0);
    }
    for (int i = 0; i < modules; i++) {
        if (pipes[i]) vkDestroyPipeline(dev, pipes[i], NULL);
        if (mods[i]) vkDestroyShaderModule(dev, mods[i], NULL);
    }
    if (cmd_pool) vkDestroyCommandPool(dev, cmd_pool, NULL);
    vkDestroyDevice(dev, NULL);
    printf("OK: %d modules of %d KB (%s modules, %s pipelines)\n", modules, kb, keep ? "kept" : "destroyed after use", destroy_pipes ? "destroyed" : "kept");
    return 0;
}
