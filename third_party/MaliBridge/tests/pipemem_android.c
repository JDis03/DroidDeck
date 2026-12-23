/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * pipemem_android (11-20, LAZYPIPE): what one cache-hit graphics pipeline costs in a process's memory on the device's
 * own Vulkan driver, with no game around it. Built with the NDK (arm64, API 26) and run from adb shell. Makes N graphics
 * pipelines (one vertex + fragment pair, dynamic rendering, each a different depth-bias constant = a different create
 * info) into one VkPipelineCache (pass 1: compiles), destroys them, then makes the same N again from that cache (pass 2:
 * the driver finds them) and holds them. Prints, per pass, the change of RssFile+RssShmem (the pages the server's
 * "outside apps' memory" counts: the driver's GPU-visible memory), RssAnon, and the time per create (mean, p99, max).
 *   pipemem_android [N=2000]
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../server/probe_spv.h"

static long status_kb(const char *key)
{
    FILE *f = fopen("/proc/self/status", "r");
    char l[256];
    long v = -1;
    size_t n = strlen(key);
    while (f && fgets(l, sizeof(l), f))
        if (!strncmp(l, key, n)) v = atol(l + n);
    if (f) fclose(f);
    return v;
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int cmpd(const void *a, const void *b) { return *(const double *)a < *(const double *)b ? -1 : *(const double *)a > *(const double *)b; }

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 2000;
    if (n < 1) n = 1;
    void *lib = dlopen("libvulkan.so", RTLD_NOW);
    if (!lib) lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL: no libvulkan\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define GI(name) PFN_##name name = (PFN_##name)gipa(inst, #name)
#define GD(name) PFN_##name name = (PFN_##name)gdpa(dev, #name)
    VkInstance inst = VK_NULL_HANDLE;
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "pipemem", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    PFN_vkGetDeviceProcAddr gdpa = vkGetDeviceProcAddr;
    uint32_t np = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &np, &pd) < 0 || !np) {
        printf("FAIL: no physical device\n");
        return 1;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13, 0, 1, &qci};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAIL: device\n");
        return 1;
    }
    GD(vkCreateShaderModule);
    GD(vkCreatePipelineLayout);
    GD(vkCreatePipelineCache);
    GD(vkGetPipelineCacheData);
    GD(vkCreateGraphicsPipelines);
    GD(vkDestroyPipeline);
    VkShaderModuleCreateInfo vs = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_probe_vid), spv_probe_vid};
    VkShaderModuleCreateInfo fs = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_probe_col), spv_probe_col};
    VkShaderModule mv, mf;
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout pl;
    VkPipelineCacheCreateInfo pcci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    VkPipelineCache cache;
    if (vkCreateShaderModule(dev, &vs, NULL, &mv) || vkCreateShaderModule(dev, &fs, NULL, &mf) || vkCreatePipelineLayout(dev, &plci, NULL, &pl) ||
        vkCreatePipelineCache(dev, &pcci, NULL, &cache)) {
        printf("FAIL: setup\n");
        return 1;
    }
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, mv, "main", NULL},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, mf, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.cullMode = VK_CULL_MODE_NONE, rs.lineWidth = 1, rs.depthBiasEnable = VK_TRUE;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = VK_TRUE, ds.depthWriteEnable = VK_TRUE, ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    VkPipelineColorBlendAttachmentState ba = {0};
    ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, 0, 1, &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &cf, VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri, 0, 2, st, &vi, &ia, NULL, &vp, &rs, &ms, &ds, &cb, &dy, pl};
    VkPipeline *p = calloc((size_t)n, sizeof(*p));
    double *t = calloc((size_t)n, sizeof(*t));
    printf("GPU %s driver 0x%x, %d graphics pipelines a pass\n", props.deviceName, props.driverVersion, n);
    for (int pass = 1; pass <= 2; pass++) {
        long f0 = status_kb("RssFile:") + status_kb("RssShmem:"), a0 = status_kb("RssAnon:");
        double tt = now_ms();
        for (int i = 0; i < n; i++) {
            rs.depthBiasConstantFactor = (float)i;
            double s = now_ms();
            if (vkCreateGraphicsPipelines(dev, cache, 1, &ci, NULL, &p[i])) {
                printf("FAIL: pipeline %d pass %d\n", i, pass);
                return 1;
            }
            t[i] = now_ms() - s;
        }
        tt = now_ms() - tt;
        long f1 = status_kb("RssFile:") + status_kb("RssShmem:"), a1 = status_kb("RssAnon:");
        size_t csz = 0;
        vkGetPipelineCacheData(dev, cache, &csz, NULL);
        qsort(t, (size_t)n, sizeof(*t), cmpd);
        double sum = 0;
        for (int i = 0; i < n; i++) sum += t[i];
        printf("pass %d (%s): file+shmem %+ld KB (%.1f KB a pipeline), anon %+ld KB (%.1f KB a pipeline); create mean %.3f ms p50 %.3f p99 %.3f max %.1f; "
               "total %.0f ms; cache data %zu KB\n",
               pass, pass == 1 ? "compiles" : "cache hits", f1 - f0, (double)(f1 - f0) / n, a1 - a0, (double)(a1 - a0) / n, sum / n, t[n / 2],
               t[(int)(n * 0.99)], t[n - 1], tt, csz >> 10);
        fflush(stdout);
        if (pass == 1) {
            for (int i = 0; i < n; i++) vkDestroyPipeline(dev, p[i], NULL);
            long f2 = status_kb("RssFile:") + status_kb("RssShmem:"), a2 = status_kb("RssAnon:");
            printf("after destroying pass 1: file+shmem %+ld KB, anon %+ld KB (vs before pass 1)\n", f2 - f0, a2 - a0);
        }
    }
    /* pass 3 (argv[2] "dup"): N more live pipelines from ONE create info (depth bias n+1, new to the cache): does the driver
     * share identical create infos (~0 KB each) or pay per object? */
    if (argc > 2 && !strcmp(argv[2], "dup")) {
        long f0 = status_kb("RssFile:") + status_kb("RssShmem:"), a0 = status_kb("RssAnon:");
        rs.depthBiasConstantFactor = (float)(n + 1);
        VkPipeline *q = calloc((size_t)n, sizeof(*q));
        double tt = now_ms();
        for (int i = 0; i < n; i++)
            if (vkCreateGraphicsPipelines(dev, cache, 1, &ci, NULL, &q[i])) {
                printf("FAIL: dup %d\n", i);
                return 1;
            }
        tt = now_ms() - tt;
        long f1 = status_kb("RssFile:") + status_kb("RssShmem:"), a1 = status_kb("RssAnon:");
        printf("pass 3 (%d live copies of one create info): file+shmem %+ld KB (%.2f KB a pipeline), anon %+ld KB (%.2f KB a pipeline); %.3f ms a create\n",
               n, f1 - f0, (double)(f1 - f0) / n, a1 - a0, (double)(a1 - a0) / n, tt / n);
    }
    printf("OK\n");
    return 0;
}
