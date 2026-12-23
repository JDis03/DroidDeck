/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * recipe_check: a game's graphics pipelines for the pipeline recipe (server_recipe_layer.c, host/recipe_test.sh). Makes a device,
 * a render pass, a set layout with an immutable sampler, a pipeline layout and two shader modules (new handles every run, as a
 * game's every session), then --count graphics pipelines that differ in a specialization constant of the fragment shader
 * (constant id 1000 is not in the shader: the map changes the pipeline's key and the driver's, not its code), each destroyed
 * at the end. Prints the mean create time.
 *   --first N --count N   which pipelines (default 0, 24)
 *   --wait-file F         after the objects are made, wait (up to 20 s) for F to exist before the first pipeline (the test
 *                         lets the server's replay finish first)
 *   --no-destroy          end with _exit() and destroy nothing, as a killed game
 *   --hold-ms N           wait N ms after the pipelines (the server's lines meanwhile)
 *   --engine NAME         the instance's engine name (default recipe_check_engine): another name = another recipe fingerprint
 *   --dynrend             dynamic rendering (VkPipelineRenderingCreateInfo, Vulkan 1.3, as DXVK) instead of the render pass
 *   --inline              the fragment shader's code inline in its stage (VkShaderModuleCreateInfo in pNext, maintenance5: DXVK's
 *                         way where it has it)
 * Shaders: cullmode_check's vertex shader and dynstate_check's fragment shader.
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

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

int main(int argc, char **argv)
{
    const char *engine = "recipe_check_engine";
    int first = 0, count = 24, no_destroy = 0, hold_ms = 0, dynrend = 0, inl = 0;
    const char *wait_file = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--first") && i + 1 < argc) first = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--count") && i + 1 < argc) count = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--wait-file") && i + 1 < argc) wait_file = argv[++i];
        else if (!strcmp(argv[i], "--hold-ms") && i + 1 < argc) hold_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-destroy")) no_destroy = 1;
        else if (!strcmp(argv[i], "--dynrend")) dynrend = 1;
        else if (!strcmp(argv[i], "--engine") && i + 1 < argc) engine = argv[++i]; /* the instance's engine name (the recipe's fingerprint) */
        else if (!strcmp(argv[i], "--inline")) inl = 1, dynrend = 1;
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
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "recipe_check", 1, engine, VK_MAKE_VERSION(3, 1, 1),
                            dynrend ? VK_API_VERSION_1_3 : VK_API_VERSION_1_1};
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
    VkPhysicalDeviceMaintenance5FeaturesKHR m5 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, NULL, VK_TRUE};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, inl ? &m5 : NULL};
    f13.dynamicRendering = VK_TRUE;
    const char *m5ext = VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, dynrend ? &f13 : NULL, 0, 1, &qci, 0, NULL, inl ? 1 : 0, inl ? &m5ext : NULL};
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAIL: device\n");
        return 1;
    }
#define GD(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkDestroyDevice);
    GD(vkCreateShaderModule);
    GD(vkDestroyShaderModule);
    GD(vkCreateSampler);
    GD(vkDestroySampler);
    GD(vkCreateDescriptorSetLayout);
    GD(vkDestroyDescriptorSetLayout);
    GD(vkCreatePipelineLayout);
    GD(vkDestroyPipelineLayout);
    GD(vkCreateRenderPass);
    GD(vkDestroyRenderPass);
    GD(vkCreateGraphicsPipelines);
    GD(vkDestroyPipeline);

    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_vert), spv_vert};
    VkShaderModule vs, fs;
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.maxLod = 1.0f;
    VkSampler samp;
    if (vkCreateShaderModule(dev, &smci, NULL, &vs)) return printf("FAIL: vs\n"), 1;
    smci.codeSize = sizeof(spv_frag), smci.pCode = spv_frag;
    if (vkCreateShaderModule(dev, &smci, NULL, &fs)) return printf("FAIL: fs\n"), 1;
    if (vkCreateSampler(dev, &sci, NULL, &samp)) return printf("FAIL: sampler\n"), 1;
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &samp}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b};
    VkDescriptorSetLayout dsl;
    if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl)) return printf("FAIL: set layout\n"), 1;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
    VkPipelineLayout pl;
    if (vkCreatePipelineLayout(dev, &plci, NULL, &pl)) return printf("FAIL: pipeline layout\n"), 1;
    VkAttachmentDescription att = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                   VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ref, NULL, NULL, 0, NULL};
    VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &sub, 0, NULL};
    VkRenderPass rp = VK_NULL_HANDLE;
    if (!dynrend && vkCreateRenderPass(dev, &rpci, NULL, &rp)) return printf("FAIL: render pass\n"), 1;

    if (wait_file) {
        int w = 0;
        while (access(wait_file, F_OK) != 0 && w++ < 400) usleep(50000);
        if (access(wait_file, F_OK) != 0) printf("note: %s never appeared\n", wait_file);
    }
    VkPipeline *pipes = calloc(count > 0 ? count : 1, sizeof(*pipes));
    double t0 = now_ms(), worst = 0;
    for (int i = 0; i < count; i++) {
        uint32_t value = (uint32_t)(first + i);
        VkSpecializationMapEntry me = {1000, 0, 4};
        VkSpecializationInfo si = {1, &me, 4, &value};
        VkPipelineShaderStageCreateInfo st[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", &si},
        };
        VkShaderModuleCreateInfo fsci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_frag), spv_frag};
        if (inl) st[1].module = VK_NULL_HANDLE, st[1].pNext = &fsci;
        VkVertexInputBindingDescription vb = {0, 16, VK_VERTEX_INPUT_RATE_VERTEX};
        VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &vb, 0, NULL};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
        VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba = {0};
        cba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0}};
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
        VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
        VkPipelineRenderingCreateInfo rend = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &cf, VK_FORMAT_UNDEFINED,
                                              VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, dynrend ? &rend : NULL, 0, 2, st, &vi, &ia, NULL,
                                           &vps, &rs, &ms, NULL, &cbs, &dy, pl, rp, 0, VK_NULL_HANDLE, -1};
        double c0 = now_ms();
        VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipes[i]);
        double c = now_ms() - c0;
        if (c > worst) worst = c;
        if (r) {
            printf("FAIL: pipeline %d: %d\n", first + i, r);
            return 1;
        }
    }
    double ms = now_ms() - t0;
    if (hold_ms > 0) usleep((useconds_t)hold_ms * 1000);
    printf("OK: %d pipelines (%d..%d) in %.1f ms, mean %.2f ms, worst %.2f ms%s\n", count, first, first + count - 1, ms, count ? ms / count : 0.0,
           worst, no_destroy ? ", exiting without cleanup" : "");
    fflush(stdout);
    if (no_destroy) _exit(0);
    for (int i = 0; i < count; i++) vkDestroyPipeline(dev, pipes[i], NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroySampler(dev, samp, NULL);
    vkDestroyShaderModule(dev, vs, NULL);
    vkDestroyShaderModule(dev, fs, NULL);
    if (rp) vkDestroyRenderPass(dev, rp, NULL);
    vkDestroyDevice(dev, NULL);
    PFN_vkDestroyInstance vkDestroyInstance = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    vkDestroyInstance(inst, NULL);
    return 0;
}
