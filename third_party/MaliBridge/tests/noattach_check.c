/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * noattach_check: renderings with NO attachments (a D3D12 draw with no render target and no depth: vkd3d-proton begins them at
 * the device's maximum framebuffer size and layer count, 16384 x 16384 x 256 on our Mali profile; Mali walks every tile of that
 * area in the fragment job; W3 fights). Whatever the bridge sends the driver (server_noattach.c),
 * the fragments the draws make must be the same. Each fragment adds 1 to the SSBO slot its push constant names:
 *   A  one rendering at the device maximum (area, layers <= 256), viewport 256x256 (bigger than the scissor):
 *      slot 0: scissor 64x64                         -> 4096
 *      slot 1: scissor grown to 128x128 in the rendering -> 16384
 *      slot 2: a pipeline whose vertex shader writes Layer 1 (shaderOutputLayer) -> 16384 (on layer 1)
 *      slot 3: a pipeline with a STATIC scissor 200x200 (viewport dynamic) -> 40000
 *   B  a rendering at the maximum, scissor 32x32 at (1000, 1000), viewport 64x64 there -> slot 4: 1024
 *   C  an occlusion query begun inside a rendering at the maximum, scissor 16x16 then grown to 32x32 inside the query:
 *      slot 5: 256 + 1024 = 1280, the query result > 0
 * D-G renderings at the maximum with VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT (DXVK's form; Overwatch on the G720 tablet):
 *      each secondary sets viewport 512x512 and its own scissor, one draw
 *   D  one vkCmdExecuteCommands of two secondaries, scissors 64x64 at (100,100) and 32x32 at (300,200): slot 6 4096, slot 7 1024
 *      (the bridge may send the union, 232x132 at (100,100))
 *   E  two vkCmdExecuteCommands, scissor 16x16 then 48x48: slot 8 256 + 2304 = 2560
 *   F  a secondary binding the Layer-1 pipeline, scissor 64x64: slot 9 4096 (on layer 1)
 *   G  an occlusion query begun before the rendering, secondaries (occlusionQueryEnable) 16x16 then 32x32: slot 10 1280, query > 0
 *   H  an occlusion query begun in the PRIMARY inside the rendering, secondaries 16x16 then 32x32: slot 11 1280, query = 1280 (precise)
 *   I  DXVK's stream-output form (Overwatch): a secondary with only a rasterizer-discard pipeline (no viewport state, no dynamic state,
 *      no scissor set), an occlusion query in the primary: slot 12 0, query 0, vertex shader invocations >= 3 (the draw ran)
 * --vrs null|view: every rendering carries a VkRenderingFragmentShadingRateAttachmentInfoKHR in pNext (vkd3d-proton adds it on GPUs with
 * attachmentFragmentShadingRate, imageView NULL when the app set no shading-rate image: G925): "null" = that struct with a NULL view
 * (the bridge may still clamp), "view" = a real R8_UINT shading-rate image cleared to 0 (rate 1x1; the bridge must send the rendering
 * as asked). Needs VK_KHR_fragment_shading_rate with attachmentFragmentShadingRate (RADV, a profile that shows it: r56).
 * Prints "RESULT <case> <got> <want>" per slot, PASS/FAIL lines and "OK: n of n checks passed" / "FAIL: ..." last.
 * Shaders: tests/shaders/noattach/ (glslc -O --target-env=vulkan1.2 -mfmt=num -> noattach_*.inc).
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t spv_vert[] = {
#include "noattach_vert.inc"
};
static const uint32_t spv_layer[] = {
#include "noattach_layer_vert.inc"
};
static const uint32_t spv_frag[] = {
#include "noattach_frag.inc"
};

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static int failures, checks;
static int vrs_mode;                 /* 0 none, 1 --vrs null, 2 --vrs view */
static VkPipelineCreateFlags pflags; /* VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR with a shading-rate view */
static VkPhysicalDeviceMemoryProperties mp;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkEnumerateDeviceExtensionProperties);
I(vkGetPhysicalDeviceFeatures2); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice);
I(vkGetDeviceProcAddr); I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer);
I(vkEndCommandBuffer); I(vkQueueSubmit); I(vkQueueWaitIdle); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory);
I(vkBindBufferMemory); I(vkMapMemory); I(vkCreateShaderModule); I(vkCreatePipelineLayout); I(vkCreateGraphicsPipelines);
I(vkCmdBindPipeline); I(vkCmdDraw); I(vkCmdPipelineBarrier); I(vkCmdBeginRendering); I(vkCmdEndRendering); I(vkCmdSetViewport);
I(vkCmdSetScissor); I(vkCmdPushConstants); I(vkCmdBindDescriptorSets); I(vkCreateDescriptorSetLayout); I(vkCreateDescriptorPool);
I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets); I(vkCreateQueryPool); I(vkCmdResetQueryPool); I(vkCmdBeginQuery);
I(vkCmdEndQuery); I(vkGetQueryPoolResults); I(vkDestroyDevice); I(vkDestroyInstance); I(vkCreateImage); I(vkGetImageMemoryRequirements);
I(vkBindImageMemory); I(vkCreateImageView); I(vkCmdClearColorImage); I(vkGetPhysicalDeviceProperties2); I(vkCmdExecuteCommands);
#undef I

static void check(int ok, const char *what, const char *detail)
{
    checks++;
    if (!ok) failures++;
    printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail && *detail ? ": " : "", detail ? detail : "");
    fflush(stdout);
}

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

static VkPipelineLayout layout;

/* no vertex input, no attachments; viewport dynamic; scissor dynamic unless static_scissor */
static VkPipeline pipeline(VkShaderModule vs, VkShaderModule fs, int static_scissor)
{
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkRect2D sc = {{0, 0}, {200, 200}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dsi = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, static_scissor ? 1u : 2u, dyn};
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 0, NULL, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pri, pflags, 2, st, &vi, &ia, NULL, &vps, &rs, &ms,
                                       &ds, &cbs, &dsi, layout, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p);
    if (r) printf("vkCreateGraphicsPipelines: %d\n", r);
    return p;
}

/* DXVK's form for stream-output-only draws (Overwatch on the G720 tablet, 11-29): rasterizer discard statically on, no viewport state, no
 * dynamic state at all (Vulkan allows the NULL viewport state only with static discard) */
static VkPipeline discard_pipeline(VkShaderModule vs, VkShaderModule fs)
{
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.rasterizerDiscardEnable = VK_TRUE;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 0, NULL, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pri, 0, 2, st, &vi, &ia, NULL, NULL, &rs, NULL,
                                       NULL, NULL, NULL, layout, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p);
    if (r) printf("vkCreateGraphicsPipelines (discard): %d\n", r);
    return p;
}

static VkCommandBuffer cb;
static VkCommandPool pool;
static VkDescriptorSet set;

/* a secondary with only the discard pipeline: no viewport or scissor set (its pipeline has none), one draw counting into slot (must
 * stay 0: no fragment), inside it a pipeline-statistics query of vertex shader invocations when the device has them */
static VkCommandBuffer discard_secondary(VkPipeline p, uint32_t slot, VkQueryPool stats, int in_query)
{
    VkCommandBuffer s = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY, 1};
    if (vkAllocateCommandBuffers(dev, &cai, &s)) return VK_NULL_HANDLE;
    VkCommandBufferInheritanceRenderingInfo iri = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, NULL, 0, 0, 0, NULL,
                                                   VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT};
    VkCommandBufferInheritanceInfo ii = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, &iri, VK_NULL_HANDLE, 0, VK_NULL_HANDLE,
                                         in_query ? VK_TRUE : VK_FALSE, 0, 0};
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT | VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &ii};
    vkBeginCommandBuffer(s, &bi);
    vkCmdBindDescriptorSets(s, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    vkCmdBindPipeline(s, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdPushConstants(s, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &slot);
    if (stats) vkCmdBeginQuery(s, stats, 0, 0);
    vkCmdDraw(s, 3, 1, 0, 0);
    if (stats) vkCmdEndQuery(s, stats, 0);
    vkEndCommandBuffer(s);
    return s;
}

/* a secondary for a rendering with no attachments (dynamic rendering inheritance; an occlusion query of the primary may be
 * active): viewport 512x512 at 0,0, the scissor given, one draw of pipeline p counting into slot */
static VkCommandBuffer secondary(VkPipeline p, uint32_t slot, int32_t x, int32_t y, uint32_t w, uint32_t h, int in_query)
{
    VkCommandBuffer s = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY, 1};
    if (vkAllocateCommandBuffers(dev, &cai, &s)) return VK_NULL_HANDLE;
    VkCommandBufferInheritanceRenderingInfo iri = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, NULL, 0, 0, 0, NULL,
                                                   VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT};
    VkCommandBufferInheritanceInfo ii = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, &iri, VK_NULL_HANDLE, 0, VK_NULL_HANDLE,
                                         in_query ? VK_TRUE : VK_FALSE, 0, 0};
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT | VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &ii};
    vkBeginCommandBuffer(s, &bi);
    vkCmdBindDescriptorSets(s, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    VkViewport v = {0, 0, 512, 512, 0, 1};
    vkCmdSetViewport(s, 0, 1, &v);
    VkRect2D sc = {{x, y}, {w, h}};
    vkCmdSetScissor(s, 0, 1, &sc);
    vkCmdBindPipeline(s, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdPushConstants(s, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &slot);
    vkCmdDraw(s, 3, 1, 0, 0);
    vkEndCommandBuffer(s);
    return s;
}

static void scissor(int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    VkRect2D s = {{x, y}, {w, h}};
    vkCmdSetScissor(cb, 0, 1, &s);
}

static void viewport(float x, float y, float w, float h)
{
    VkViewport v = {x, y, w, h, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &v);
}

static void draw(VkPipeline p, uint32_t slot)
{
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &slot);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "--vrs")) vrs_mode = !strcmp(argv[2], "view") ? 2 : 1;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAIL: no libvulkan\n"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "noattach_check", 1, "vkd3d", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) { printf("FAIL: vkCreateInstance\n"); return 1; }
#define L(name) name = (PFN_##name)gipa(inst, #name)
    L(vkEnumeratePhysicalDevices); L(vkGetPhysicalDeviceProperties); L(vkEnumerateDeviceExtensionProperties); L(vkGetPhysicalDeviceFeatures2);
    L(vkGetPhysicalDeviceQueueFamilyProperties); L(vkGetPhysicalDeviceMemoryProperties); L(vkCreateDevice); L(vkGetDeviceProcAddr);
    L(vkDestroyInstance); L(vkGetPhysicalDeviceProperties2);
#undef L
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) { printf("FAIL: no GPU\n"); return 1; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    int core13 = props.apiVersion >= VK_API_VERSION_1_3;
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    f12.pNext = vrs_mode ? &fsr : NULL;
    VkPhysicalDeviceDynamicRenderingFeatures drf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &drf};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    uint32_t fw = props.limits.maxFramebufferWidth, fh = props.limits.maxFramebufferHeight, fl = props.limits.maxFramebufferLayers;
    if (fl > 256) fl = 256; /* vkd3d's own cap is the device's; ours reports 256 */
    printf("GPU: %s, Vulkan %u.%u; max framebuffer %ux%u, %u layers used; dynamicRendering %u, shaderOutputLayer %u, "
           "fragmentStoresAndAtomics %u\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
           fw, fh, fl, drf.dynamicRendering, f12.shaderOutputLayer, f2.features.fragmentStoresAndAtomics);
    if (!drf.dynamicRendering || !f12.shaderOutputLayer || !f2.features.fragmentStoresAndAtomics || fl < 2 || fw < 1300) {
        printf("FAIL: the device lacks a feature this check needs (not a pass: run it on a Vulkan 1.3 profile)\n");
        return 1;
    }
    if (vrs_mode && !fsr.attachmentFragmentShadingRate) {
        printf("FAIL: --vrs needs VK_KHR_fragment_shading_rate with attachmentFragmentShadingRate (not a pass: RADV with a profile that shows it)\n");
        return 1;
    }
    VkExtent2D texel = {8, 8};
    if (vrs_mode) {
        VkPhysicalDeviceFragmentShadingRatePropertiesKHR fp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &fp};
        vkGetPhysicalDeviceProperties2(pd, &p2);
        texel = fp.minFragmentShadingRateAttachmentTexelSize;
        if (!texel.width || !texel.height) texel = (VkExtent2D){8, 8};
        printf("VRS mode %s: shading-rate texel %ux%u\n", vrs_mode == 2 ? "view" : "null", texel.width, texel.height);
    }
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceVulkan12Features e12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    e12.shaderOutputLayer = VK_TRUE;
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR efsr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    efsr.attachmentFragmentShadingRate = VK_TRUE;
    e12.pNext = vrs_mode ? &efsr : NULL;
    VkPhysicalDeviceDynamicRenderingFeatures edr = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, &e12, VK_TRUE};
    VkPhysicalDeviceFeatures ef = {0};
    ef.fragmentStoresAndAtomics = VK_TRUE;
    ef.occlusionQueryPrecise = f2.features.occlusionQueryPrecise;
    ef.inheritedQueries = f2.features.inheritedQueries;
    ef.pipelineStatisticsQuery = f2.features.pipelineStatisticsQuery;
    const char *exts[2];
    uint32_t next = 0;
    if (!core13) exts[next++] = "VK_KHR_dynamic_rendering";
    if (vrs_mode) exts[next++] = "VK_KHR_fragment_shading_rate";
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &edr, 0, 1, &qci, 0, NULL, next, exts, &ef};
    VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
    if (r) { printf("FAIL: vkCreateDevice %d\n", r); return 1; }
#define D(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    D(vkGetDeviceQueue); D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer);
    D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory);
    D(vkBindBufferMemory); D(vkMapMemory); D(vkCreateShaderModule); D(vkCreatePipelineLayout); D(vkCreateGraphicsPipelines);
    D(vkCmdBindPipeline); D(vkCmdDraw); D(vkCmdPipelineBarrier); D(vkCmdSetViewport); D(vkCmdSetScissor); D(vkCmdPushConstants);
    D(vkCmdBindDescriptorSets); D(vkCreateDescriptorSetLayout); D(vkCreateDescriptorPool); D(vkAllocateDescriptorSets);
    D(vkUpdateDescriptorSets); D(vkCreateQueryPool); D(vkCmdResetQueryPool); D(vkCmdBeginQuery); D(vkCmdEndQuery);
    D(vkGetQueryPoolResults); D(vkDestroyDevice); D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkBindImageMemory);
    D(vkCreateImageView); D(vkCmdClearColorImage); D(vkCmdExecuteCommands);
#undef D
    vkCmdBeginRendering = (PFN_vkCmdBeginRendering)vkGetDeviceProcAddr(dev, core13 ? "vkCmdBeginRendering" : "vkCmdBeginRenderingKHR");
    vkCmdEndRendering = (PFN_vkCmdEndRendering)vkGetDeviceProcAddr(dev, core13 ? "vkCmdEndRendering" : "vkCmdEndRenderingKHR");
    if (!vkCmdBeginRendering || !vkCmdEndRendering) { printf("FAIL: no vkCmdBeginRendering\n"); return 1; }
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);

    /* the counts buffer */
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer buf;
    vkCreateBuffer(dev, &bci, NULL, &buf);
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory mem;
    uint32_t *counts = NULL;
    if (vkAllocateMemory(dev, &mai, NULL, &mem) || vkBindBufferMemory(dev, buf, mem, 0) || vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&counts)) {
        printf("FAIL: counts buffer\n");
        return 1;
    }
    memset(counts, 0, 64);
    VkDescriptorSetLayoutBinding b0 = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b0};
    VkDescriptorSetLayout dsl;
    vkCreateDescriptorSetLayout(dev, &dli, NULL, &dsl);
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
    vkCreatePipelineLayout(dev, &pli, NULL, &layout);
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    vkCreateDescriptorPool(dev, &dpi, NULL, &dp);
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl};
    vkAllocateDescriptorSets(dev, &dai, &set);
    VkDescriptorBufferInfo dbi = {buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi, NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);

    if (vrs_mode == 2) pflags = 0x00200000; /* VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR */
    VkShaderModule vs = shader(spv_vert, sizeof(spv_vert)), vl = shader(spv_layer, sizeof(spv_layer)), fs = shader(spv_frag, sizeof(spv_frag));
    VkPipeline P = pipeline(vs, fs, 0), Lp = pipeline(vl, fs, 0), S = pipeline(vs, fs, 1), Dp = discard_pipeline(vs, fs);
    if (!P || !Lp || !S || !Dp) { printf("FAIL: pipelines\n"); return 1; }
    VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_OCCLUSION, 4, 0};
    VkQueryPool qp;
    vkCreateQueryPool(dev, &qpi, NULL, &qp);

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    vkCreateCommandPool(dev, &cpi, NULL, &pool);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &cbi);
    vkCmdResetQueryPool(cb, qp, 0, 4);
    VkQueryPool sp = VK_NULL_HANDLE;
    if (ef.pipelineStatisticsQuery) {
        VkQueryPoolCreateInfo spi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_PIPELINE_STATISTICS, 1,
                                     VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT};
        vkCreateQueryPool(dev, &spi, NULL, &sp);
        if (sp) vkCmdResetQueryPool(cb, sp, 0, 1);
    }
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    /* the app's rendering: vkd3d's for a draw with no RTV and no DSV */
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, {{0, 0}, {fw, fh}}, fl, 0, 0, NULL, NULL, NULL};
    VkRenderingFragmentShadingRateAttachmentInfoKHR vrs = {VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR, NULL,
                                                           VK_NULL_HANDLE, VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR, texel};
    if (vrs_mode == 2) { /* a shading-rate image covering the area, every texel 0 = a 1x1 rate */
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8_UINT,
                                {(fw + texel.width - 1) / texel.width, (fh + texel.height - 1) / texel.height, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage img;
        VkMemoryRequirements ir;
        VkDeviceMemory im;
        VkImageView iv;
        if (vkCreateImage(dev, &ii, NULL, &img)) { printf("FAIL: shading-rate image\n"); return 1; }
        vkGetImageMemoryRequirements(dev, img, &ir);
        VkMemoryAllocateInfo iai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, ir.size, find_type(ir.memoryTypeBits, 0)};
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8_UINT, {0},
                                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkAllocateMemory(dev, &iai, NULL, &im) || vkBindImageMemory(dev, img, im, 0) || vkCreateImageView(dev, &vci, NULL, &iv)) {
            printf("FAIL: shading-rate image memory/view\n");
            return 1;
        }
        VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier b1 = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rng};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
        VkClearColorValue zero = {{0}};
        vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rng);
        VkImageMemoryBarrier b2 = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rng};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR, 0, 0, NULL, 0, NULL, 1, &b2);
        vrs.imageView = iv;
    }
    if (vrs_mode) ri.pNext = &vrs;
    /* A */
    viewport(0, 0, 256, 256);
    scissor(0, 0, 64, 64);
    vkCmdBeginRendering(cb, &ri);
    draw(P, 0);
    scissor(0, 0, 128, 128);
    draw(P, 1);
    draw(Lp, 2);
    draw(S, 3);
    vkCmdEndRendering(cb);
    /* B */
    viewport(1000, 1000, 64, 64);
    scissor(1000, 1000, 32, 32);
    vkCmdBeginRendering(cb, &ri);
    draw(P, 4);
    vkCmdEndRendering(cb);
    /* C */
    viewport(0, 0, 256, 256);
    scissor(0, 0, 16, 16);
    vkCmdBeginRendering(cb, &ri);
    vkCmdBeginQuery(cb, qp, 0, ef.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    draw(P, 5);
    scissor(0, 0, 32, 32);
    draw(P, 5);
    vkCmdEndQuery(cb, qp, 0);
    vkCmdEndRendering(cb);
    /* D-G: the rendering's contents in secondaries (VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT, DXVK's form: Overwatch on
     * the G720 tablet, 16384x16384 passes ~60 ms each); the secondaries set their own viewport and scissor (state is not inherited) */
    VkRenderingInfo rs = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT, {{0, 0}, {fw, fh}}, fl, 0, 0,
                          NULL, NULL, NULL};
    VkCommandBuffer s[8];
    s[0] = secondary(P, 6, 100, 100, 64, 64, 0);  /* D: one vkCmdExecuteCommands of two: union (100,100)-(332,232) = 232x132 */
    s[1] = secondary(P, 7, 300, 200, 32, 32, 0);
    s[2] = secondary(P, 8, 0, 0, 16, 16, 0);      /* E: two vkCmdExecuteCommands, the second grows the area */
    s[3] = secondary(P, 8, 0, 0, 48, 48, 0);
    s[4] = secondary(Lp, 9, 0, 0, 64, 64, 0);     /* F: a secondary whose pipeline writes Layer 1 */
    int iq = ef.inheritedQueries;                 /* lavapipe has no inheritedQueries: G without the query there */
    s[5] = secondary(P, 10, 0, 0, 16, 16, iq);    /* G: under an occlusion query begun outside the rendering, grown between them */
    s[6] = secondary(P, 10, 0, 0, 32, 32, iq);
    s[7] = secondary(P, 11, 0, 0, 16, 16, iq);    /* H: an occlusion query begun in the primary INSIDE the rendering */
    VkCommandBuffer s8 = secondary(P, 11, 0, 0, 32, 32, iq);
    if (!s8) { printf("FAIL: secondaries\n"); return 1; }
    for (int i = 0; i < 8; i++)
        if (!s[i]) { printf("FAIL: secondaries\n"); return 1; }
    vkCmdBeginRendering(cb, &rs); /* D */
    vkCmdExecuteCommands(cb, 2, s);
    vkCmdEndRendering(cb);
    vkCmdBeginRendering(cb, &rs); /* E */
    vkCmdExecuteCommands(cb, 1, &s[2]);
    vkCmdExecuteCommands(cb, 1, &s[3]);
    vkCmdEndRendering(cb);
    vkCmdBeginRendering(cb, &rs); /* F */
    vkCmdExecuteCommands(cb, 1, &s[4]);
    vkCmdEndRendering(cb);
    if (iq) vkCmdBeginQuery(cb, qp, 1, 0); /* G */
    vkCmdBeginRendering(cb, &rs);
    vkCmdExecuteCommands(cb, 1, &s[5]);
    vkCmdExecuteCommands(cb, 1, &s[6]);
    vkCmdEndRendering(cb);
    if (iq) vkCmdEndQuery(cb, qp, 1);
    vkCmdBeginRendering(cb, &rs); /* H */
    if (iq) vkCmdBeginQuery(cb, qp, 2, ef.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    vkCmdExecuteCommands(cb, 1, &s[7]);
    vkCmdExecuteCommands(cb, 1, &s8);
    if (iq) vkCmdEndQuery(cb, qp, 2);
    vkCmdEndRendering(cb);
    /* I: DXVK's stream-output-only form: a secondary with only a rasterizer-discard pipeline, an occlusion query begun in the primary */
    VkCommandBuffer s9 = discard_secondary(Dp, 12, sp, iq);
    if (!s9) { printf("FAIL: discard secondary\n"); return 1; }
    vkCmdBeginRendering(cb, &rs);
    if (iq) vkCmdBeginQuery(cb, qp, 3, 0);
    vkCmdExecuteCommands(cb, 1, &s9);
    if (iq) vkCmdEndQuery(cb, qp, 3);
    vkCmdEndRendering(cb);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    if (!r) r = vkQueueWaitIdle(queue);
    if (r) { printf("FAIL: submit/wait %d\n", r); return 1; }
    uint64_t q = 0, q2 = 0, q3 = 0, q4 = 0, vsi = 0;
    VkResult qr = vkGetQueryPoolResults(dev, qp, 0, 1, sizeof(q), &q, sizeof(q), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    VkResult qr2 = iq ? vkGetQueryPoolResults(dev, qp, 1, 1, sizeof(q2), &q2, sizeof(q2), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
                      : VK_SUCCESS;
    VkResult qr4 = iq ? vkGetQueryPoolResults(dev, qp, 3, 1, sizeof(q4), &q4, sizeof(q4), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
                      : VK_SUCCESS;
    VkResult qr5 = sp ? vkGetQueryPoolResults(dev, sp, 0, 1, sizeof(vsi), &vsi, sizeof(vsi), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
                      : VK_SUCCESS;
    VkResult qr3 = iq ? vkGetQueryPoolResults(dev, qp, 2, 1, sizeof(q3), &q3, sizeof(q3), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
                      : VK_SUCCESS;

    static const struct { const char *name; uint32_t want; } cases[13] = {
        {"A-scissor64", 4096}, {"A-scissor-grown-128", 16384}, {"A-layer1-pipeline", 16384}, {"A-static-scissor-200", 40000},
        {"B-offset-1000", 1024}, {"C-query-grown", 1280}, {"D-secondary-64-at-100", 4096}, {"D-secondary-32-at-300,200", 1024},
        {"E-secondary-grown-48", 2560}, {"F-secondary-layer1-pipeline", 4096}, {"G-secondary-query-grown", 1280},
        {"H-primary-occlusion-query-inside", 1280}, {"I-discard-pipeline-no-fragments", 0}};
    for (int i = 0; i < 13; i++) {
        char d[96];
        printf("RESULT %s %u %u\n", cases[i].name, counts[i], cases[i].want);
        snprintf(d, sizeof(d), "%u fragments, want %u", counts[i], cases[i].want);
        check(counts[i] == cases[i].want, cases[i].name, d);
    }
    char d[64];
    snprintf(d, sizeof(d), "VkResult %d, %llu samples", qr, (unsigned long long)q);
    printf("RESULT C-query %llu >0\n", (unsigned long long)q);
    check(qr == VK_SUCCESS && q > 0, "occlusion query across the grown scissor", d);
    snprintf(d, sizeof(d), "VkResult %d, %llu samples", qr2, (unsigned long long)q2);
    printf("RESULT G-query %llu >0\n", (unsigned long long)q2);
    if (iq)
        check(qr2 == VK_SUCCESS && q2 > 0, "occlusion query over secondaries, area grown between them", d);
    else
        printf("SKIP occlusion query over secondaries: the device has no inheritedQueries (G ran without the query)\n");
    /* H: the query's samples = the fragments (precise: exactly 256 + 1024), whatever area the rendering reached the driver at */
    snprintf(d, sizeof(d), "VkResult %d, %llu samples, precise %u", qr3, (unsigned long long)q3, ef.occlusionQueryPrecise);
    printf("RESULT H-query %llu %s\n", (unsigned long long)q3, ef.occlusionQueryPrecise ? "1280" : ">0");
    if (iq)
        check(qr3 == VK_SUCCESS && (ef.occlusionQueryPrecise ? q3 == 1280 : q3 > 0), "occlusion query begun in the primary inside secondary contents", d);
    else
        printf("SKIP occlusion query begun in the primary inside secondary contents: no inheritedQueries (H ran without the query)\n");
    /* I: no sample passes (discard), and the draw did run (its vertex shader invocations counted inside the secondary) */
    snprintf(d, sizeof(d), "occlusion %d/%llu, vs invocations %d/%llu", qr4, (unsigned long long)q4, qr5, (unsigned long long)vsi);
    printf("RESULT I-queries occlusion %llu vs %llu\n", (unsigned long long)q4, (unsigned long long)vsi);
    check(qr4 == VK_SUCCESS && q4 == 0 && qr5 == VK_SUCCESS && (!sp || vsi >= 3), "discard secondary: no samples, the draw ran", d);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    if (failures) { printf("FAIL: %d of %d checks failed\n", failures, checks); return 1; }
    printf("OK: %d of %d checks passed\n", checks, checks);
    return 0;
}
