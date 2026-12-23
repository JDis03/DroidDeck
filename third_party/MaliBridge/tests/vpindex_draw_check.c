/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * vpindex_draw_check (fix/t89-r3vp's vpindex_check, renamed: tests/vpindex_check.c is MK-50's feature check): does the driver honour ViewportIndex written by the VERTEX shader? (GitHub #72: on
 * a Mali-G615 r44p1 native driver a vertex shader writing gl_ViewportIndex landed every draw in
 * viewport 0, which breaks Blender EEVEE's multi-viewport path.) Our own minimal check, no
 * bridge involved: it talks to whatever libvulkan the process finds (libvulkan.so.1 on a desktop,
 * libvulkan.so on Android), so run on a tablet from `adb shell` it tests the NATIVE driver.
 *
 * A 32x32 R32_UINT target is split into four 16x16 viewports (2x2, all positive heights, no
 * negative-viewport erratum involved). One oversized triangle is drawn per instance; the vertex
 * shader sets gl_ViewportIndex = gl_InstanceIndex and the fragment shader writes instance + 1.
 * Every viewport's quadrant must hold exactly its own tag, the others none (tests/vpindex.vert).
 * Cases: all four viewports in one draw with static viewports, the same with dynamic viewports
 * (vkCmdSetViewport count 4), and one draw per viewport (firstInstance = k, one instance).
 * Output: per-viewport line "vp k: expected N px of tag t, got G (stray S)"; PASS/FAIL per case.
 *
 *   vpindex_draw_check [--force-vp0]
 *       --force-vp0  the vertex shader writes viewport 0 whatever the instance: the erratum
 *                    imitated in the shader, every case with more than viewport 0 must FAIL
 * Geometry-stage cases (GitHub #72: "GS write -> vkCreateGraphicsPipelines -3" on a G615): a
 * pass-through vertex shader and a geometry shader (triangles in, one triangle out, max_vertices 3)
 * that writes gl_ViewportIndex = 0, and a variant that writes gl_Layer = 0. One viewport (the
 * top-left quadrant) is set, so index 0 is legal even with maxViewports 1 and no multiViewport. The
 * VkResult of vkCreateGraphicsPipelines is printed for each ("GS ViewportIndex pipeline: ...");
 * a pipeline that is created is drawn and its pixels must land in viewport 0 only. Only the
 * geometryShader feature is enabled for these (multiViewport / shaderOutputViewportIndex only when
 * advertised). Note: a GS writing ViewportIndex needs SPIR-V capability MultiViewport.
 *   --no-multi       report multiViewport / shaderOutputViewportIndex absent and do not enable them
 *                    (a G720-like device: VS cases skipped, the GS cases still run)
 *   --force-gs-miss  the GS moves its triangle off screen: the pixel check must FAIL
 *   --more           (GitHub #72 replay, the bridge's vpreplay) more VS cases, all four viewports in one draw each: an indexed
 *                    draw, an indirect draw, an indexed indirect-count draw (drawIndirectCount), viewports set with
 *                    vkCmdSetViewportWithCount (Vulkan 1.3), the draw inside an occlusion query (its samples must be 4 x 256:
 *                    a replay must not count a viewport's pixels more than once), and inside a pipeline-statistics query
 *                    (input-assembly primitives must be 4, not 16: a draw under such a query must not be replayed; its
 *                    pixels are not judged, the picture is the driver's or the bridge's index-0 fallback)
 * Exit: 0 all pass, 1 a pixel case failed, 2 setup error, 3 feature absent or nothing tested (VS
 * cases: multiViewport or shaderOutputViewportIndex / VK_EXT_shader_viewport_index_layer not
 * advertised, which is the answer for Blender's VS path), 4 a GS pipeline was not created
 * (1 wins over 4, 4 over 3).
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t spv_vert[] =
#include "vpindex_vert.inc"
;
static const uint32_t spv_pt[] =
#include "vpindex_pt.inc"
;
static const uint32_t spv_gs_vi[] =
#include "vpindex_gs_vi.inc"
;
static const uint32_t spv_gs_layer[] =
#include "vpindex_gs_layer.inc"
;
static const uint32_t spv_frag[] =
#include "vpindex_frag.inc"
;

#define W 32
#define H 32
#define NV 4

static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr gdpa;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mp;
static int failures, checks;
static uint32_t force0;
static int no_multi, more;
enum { K_DRAW, K_INDEXED, K_INDIRECT, K_INDEXED_INDIRECT_COUNT };
static int g_kind;                 /* how draw_read draws (K_*) */
static VkQueryPool g_query;        /* a query around the draw, or none */
static int g_query_precise;
static VkBuffer g_ibuf, g_indbuf;  /* index buffer (0, 1, 2); indirect commands at 0 (draw), 32 (indexed), count at 64 */
static VkShaderStageFlags pc_stages = VK_SHADER_STAGE_VERTEX_BIT;

#define I(n) static PFN_##n n
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceProperties2);
I(vkGetPhysicalDeviceFeatures2); I(vkEnumerateDeviceExtensionProperties); I(vkGetPhysicalDeviceQueueFamilyProperties);
I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice);
I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer);
I(vkQueueSubmit); I(vkQueueWaitIdle); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory); I(vkBindBufferMemory);
I(vkMapMemory); I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkBindImageMemory); I(vkCreateImageView); I(vkCreateRenderPass);
I(vkCreateFramebuffer); I(vkCreateShaderModule); I(vkCreatePipelineLayout); I(vkCreateGraphicsPipelines); I(vkCmdBeginRenderPass);
I(vkCmdEndRenderPass); I(vkCmdBindPipeline); I(vkCmdPushConstants); I(vkCmdDraw); I(vkCmdSetViewport); I(vkCmdSetScissor);
I(vkCmdCopyImageToBuffer); I(vkCmdPipelineBarrier);
I(vkCmdBindIndexBuffer); I(vkCmdDrawIndexed); I(vkCmdDrawIndirect); I(vkCmdDrawIndexedIndirectCount); I(vkCmdSetViewportWithCount);
I(vkCmdSetScissorWithCount); I(vkCreateQueryPool); I(vkCmdBeginQuery); I(vkCmdEndQuery); I(vkCmdResetQueryPool); I(vkGetQueryPoolResults);
#undef I

static uint32_t find_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkViewport vp_of(int k) { return (VkViewport){(float)(k & 1) * 16, (float)(k >> 1) * 16, 16, 16, 0, 1}; }

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static VkImage img;
static VkRenderPass rp;
static VkFramebuffer fb;
static VkPipelineLayout pl;
static VkBuffer rbuf;
static uint32_t *rb;
static VkCommandPool cpool;

#define VK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL setup: %s = %d\n", #x, r_); exit(2); } } while (0)

static VkResult make_pipe(VkPipeline *out, VkShaderModule vs, VkShaderModule gs, VkShaderModule fs, int dynamic, uint32_t nvp)
{
    VkPipelineShaderStageCreateInfo st[3] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL}};
    if (gs) st[1] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_GEOMETRY_BIT, gs, "main", NULL};
    if (gs) st[2] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL};
    if (!gs) st[1] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport v[NV];
    VkRect2D s[NV];
    for (int k = 0; k < NV; k++) v[k] = vp_of(k), s[k] = (VkRect2D){{0, 0}, {W, H}};
    VkPipelineViewportStateCreateInfo vs_ = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, dynamic == 2 ? 0 : nvp,
                                             dynamic ? NULL : v, dynamic == 2 ? 0 : nvp, dynamic ? NULL : s};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL, rs.cullMode = VK_CULL_MODE_NONE, rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    if (dynamic == 2) dyn[0] = VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, dyn[1] = VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT;
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, dynamic ? 2u : 0u, dyn};
    VkGraphicsPipelineCreateInfo gp = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.stageCount = gs ? 3 : 2, gp.pStages = st, gp.pVertexInputState = &vi, gp.pInputAssemblyState = &ia, gp.pViewportState = &vs_;
    gp.pRasterizationState = &rs, gp.pMultisampleState = &ms, gp.pColorBlendState = &cb, gp.pDynamicState = &ds;
    gp.layout = pl, gp.renderPass = rp;
    *out = VK_NULL_HANDLE;
    return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, out);
}

/* draw instances [first, first + count) with pipe p (dynamic: set the four viewports), read the target back */
static void draw_read(VkPipeline p, int dynamic, uint32_t first, uint32_t count)
{
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VK(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(cb, &bi));
    if (g_query) vkCmdResetQueryPool(cb, g_query, 0, 1);
    VkClearValue cv = {.color = {.uint32 = {0, 0, 0, 0}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {W, H}}, 1, &cv};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    if (dynamic) {
        VkViewport v[NV];
        VkRect2D s[NV];
        for (int k = 0; k < NV; k++) v[k] = vp_of(k), s[k] = (VkRect2D){{0, 0}, {W, H}};
        if (dynamic == 2) {
            vkCmdSetViewportWithCount(cb, NV, v);
            vkCmdSetScissorWithCount(cb, NV, s);
        } else {
            vkCmdSetViewport(cb, 0, NV, v);
            vkCmdSetScissor(cb, 0, NV, s);
        }
    }
    vkCmdPushConstants(cb, pl, pc_stages, 0, 4, &force0);
    if (g_query) vkCmdBeginQuery(cb, g_query, 0, g_query_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    if (g_kind == K_INDEXED || g_kind == K_INDEXED_INDIRECT_COUNT) vkCmdBindIndexBuffer(cb, g_ibuf, 0, VK_INDEX_TYPE_UINT16);
    if (g_kind == K_INDEXED) vkCmdDrawIndexed(cb, 3, count, 0, 0, first);
    else if (g_kind == K_INDIRECT) vkCmdDrawIndirect(cb, g_indbuf, 0, 1, 16);
    else if (g_kind == K_INDEXED_INDIRECT_COUNT) vkCmdDrawIndexedIndirectCount(cb, g_indbuf, 32, g_indbuf, 64, 4, 20);
    else vkCmdDraw(cb, 3, count, 0, first);
    if (g_query) vkCmdEndQuery(cb, g_query, 0);
    vkCmdEndRenderPass(cb);
    VkBufferImageCopy cp = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &cp);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    memset(rb, 0xee, W * H * 4);
    VK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(queue));
}

/* the picture against: viewports [first, first + count) each hold their own tag (k + 1) over their quadrant, the rest 0 */
static void judge(const char *what, uint32_t first, uint32_t count)
{
    int ok = 1;
    char lines[NV][160];
    for (int k = 0; k < NV; k++) {
        int in = k >= (int)first && k < (int)(first + count);
        int want_n = in ? 256 : 0, got = 0, stray = 0;
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 16; x++) {
                uint32_t v = rb[((k >> 1) * 16 + y) * W + (k & 1) * 16 + x];
                if (v == (uint32_t)k + 1 && in) got++;
                else if (v != 0) stray++;
            }
        if (got != want_n || stray) ok = 0;
        snprintf(lines[k], sizeof(lines[k]), "  vp %d: expected %3d px of tag %d, got %3d (stray: %d px of other values%s)", k, want_n, in ? k + 1 : 0,
                 got, stray, got != want_n || stray ? "  <-- WRONG" : "");
    }
    checks++;
    if (!ok) failures++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    for (int k = 0; k < NV; k++) printf("%s\n", lines[k]);
    fflush(stdout);
}

static VkBuffer host_buffer(VkBufferUsageFlags usage, VkDeviceSize size, void **map)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b;
    VK(vkCreateBuffer(dev, &bci, NULL, &b));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b, &mr);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory m;
    VK(vkAllocateMemory(dev, &mai, NULL, &m));
    VK(vkBindBufferMemory(dev, b, m, 0));
    VK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map));
    return b;
}

static uint64_t query_result(void)
{
    uint64_t v = 0;
    VK(vkGetQueryPoolResults(dev, g_query, 0, 1, sizeof(v), &v, sizeof(v), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    return v;
}

/* --more: every draw kind with all four viewports in one draw, viewports set with a count, and the draw inside queries */
static void more_cases(VkPipeline pipe_static, VkPipeline pipe_dyn, VkShaderModule vs, VkShaderModule fs, int dic, int stats, int wc, int precise)
{
    void *m;
    g_ibuf = host_buffer(VK_BUFFER_USAGE_INDEX_BUFFER_BIT, 64, &m);
    uint16_t idx[4] = {0, 1, 2, 0};
    memcpy(m, idx, sizeof(idx));
    g_indbuf = host_buffer(VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, 128, &m);
    uint32_t *w = m;
    memset(w, 0, 128);
    w[0] = 3, w[1] = NV;                  /* VkDrawIndirectCommand at 0 */
    w[8] = 3, w[9] = NV;                  /* VkDrawIndexedIndirectCommand at 32 */
    w[16] = 1;                            /* the count at 64 */
    g_kind = K_INDEXED;
    draw_read(pipe_dyn, 1, 0, NV);
    judge("indexed draw (vkCmdDrawIndexed), dynamic viewports, all four in one draw", 0, NV);
    g_kind = K_INDIRECT;
    draw_read(pipe_static, 0, 0, NV);
    judge("indirect draw (vkCmdDrawIndirect), static viewports, all four in one draw", 0, NV);
    if (dic) {
        g_kind = K_INDEXED_INDIRECT_COUNT;
        draw_read(pipe_dyn, 1, 0, NV);
        judge("indexed indirect-count draw (vkCmdDrawIndexedIndirectCount), dynamic viewports, all four", 0, NV);
    } else {
        printf("SKIP indexed indirect-count draw: no drawIndirectCount\n");
    }
    g_kind = K_DRAW;
    if (wc) {
        VkPipeline pc;
        VK(make_pipe(&pc, vs, VK_NULL_HANDLE, fs, 2, NV));
        draw_read(pc, 2, 0, NV);
        judge("viewports and scissors set with vkCmdSetViewportWithCount / vkCmdSetScissorWithCount (count 4), all four", 0, NV);
    } else {
        printf("SKIP viewports with a count: device below Vulkan 1.3\n");
    }
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_OCCLUSION, 1, 0};
    VK(vkCreateQueryPool(dev, &qi, NULL, &g_query));
    g_query_precise = precise;
    draw_read(pipe_static, 0, 0, NV);
    uint64_t samples = query_result();
    judge("static viewports, all four in one draw inside an occlusion query", 0, NV);
    checks++;
    int ok = precise ? samples == NV * 256 : samples != 0;
    if (!ok) failures++;
    printf("%s occlusion query around the draw: %llu samples (want %d%s)\n", ok ? "PASS" : "FAIL", (unsigned long long)samples, NV * 256,
           precise ? "" : "; not precise: any nonzero");
    g_query = VK_NULL_HANDLE, g_query_precise = 0;
    if (stats) {
        qi.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
        qi.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT;
        VK(vkCreateQueryPool(dev, &qi, NULL, &g_query));
        draw_read(pipe_static, 0, 0, NV);
        uint64_t prims = query_result();
        checks++;
        ok = prims == NV;
        if (!ok) failures++;
        printf("%s pipeline-statistics query around the draw: %llu input-assembly primitives (want %d: the draw is not replayed under it)\n",
               ok ? "PASS" : "FAIL", (unsigned long long)prims, NV);
        g_query = VK_NULL_HANDLE;
    } else {
        printf("SKIP pipeline-statistics query: no pipelineStatisticsQuery\n");
    }
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--force-vp0")) force0 |= 1;
        else if (!strcmp(argv[i], "--force-gs-miss")) force0 |= 2;
        else if (!strcmp(argv[i], "--no-multi")) no_multi = 1;
        else if (!strcmp(argv[i], "--more")) more = 1;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    const char *libname = "libvulkan.so.1";
    if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW), libname = "libvulkan.so";
    if (!lib) {
        printf("FAIL no libvulkan (dlopen libvulkan.so.1 / libvulkan.so): %s\n", dlerror());
        return 2;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vpindex_draw_check", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    VK(vkCreateInstance(&ici, NULL, &inst));
#define L(n) n = (PFN_##n)gipa(inst, #n)
    L(vkEnumeratePhysicalDevices); L(vkGetPhysicalDeviceProperties); L(vkGetPhysicalDeviceProperties2); L(vkGetPhysicalDeviceFeatures2);
    L(vkEnumerateDeviceExtensionProperties); L(vkGetPhysicalDeviceQueueFamilyProperties); L(vkGetPhysicalDeviceMemoryProperties);
    L(vkCreateDevice);
    gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
#undef L
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAIL no GPU\n");
        return 2;
    }
    VkPhysicalDeviceVulkan12Properties p12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, NULL};
    vkGetPhysicalDeviceProperties(pd, &p2.properties);
    uint32_t api = p2.properties.apiVersion;
    if (api >= VK_API_VERSION_1_2) p2.pNext = &p12, vkGetPhysicalDeviceProperties2(pd, &p2);
    printf("vpindex_draw_check (loader %s%s)\n", libname, force0 & 1 ? "; --force-vp0: the vertex shader writes viewport 0 only" : force0 & 2 ? "; --force-gs-miss: the GS draws off screen" : "");
    printf("device: %s, Vulkan %u.%u.%u, driverVersion 0x%x", p2.properties.deviceName, VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api),
           VK_API_VERSION_PATCH(api), p2.properties.driverVersion);
    if (api >= VK_API_VERSION_1_2) printf(", driver \"%s\" info \"%s\"", p12.driverName, p12.driverInfo);
    printf(", maxViewports %u\n", p2.properties.limits.maxViewports);
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ext = calloc(ne ? ne : 1, sizeof(*ext));
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ext);
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, api >= VK_API_VERSION_1_2 ? (void *)&f12 : NULL};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    int multi = f2.features.multiViewport, sovi = api >= VK_API_VERSION_1_2 && f12.shaderOutputViewportIndex;
    if (no_multi) multi = sovi = 0;
    int ext_vil = !no_multi && has_ext(ext, ne, "VK_EXT_shader_viewport_index_layer");
    int geom = f2.features.geometryShader;
    printf("features: geometryShader %s, multiViewport %s, shaderOutputViewportIndex %s, VK_EXT_shader_viewport_index_layer %s\n",
           geom ? "yes" : "NO", multi ? "yes" : "NO", sovi ? "yes" : "NO", ext_vil ? "yes" : "NO");
    int vs_ok = multi && (sovi || ext_vil) && p2.properties.limits.maxViewports >= NV;
    if (api < VK_API_VERSION_1_2) {
        printf("SKIP: device below Vulkan 1.2, the test shaders need the 1.2 capability\nRESULT: not tested\n");
        return 3;
    }
    if (!vs_ok)
        printf("VS ViewportIndex: feature absent (%s): a vertex shader cannot write ViewportIndex on this driver, VS cases skipped\n",
               !multi ? "multiViewport not advertised" : !(sovi || ext_vil) ? "no shaderOutputViewportIndex / VK_EXT_shader_viewport_index_layer" : "maxViewports < 4");
    if (!vs_ok && !geom) {
        printf("RESULT: feature absent (no ViewportIndex from the vertex shader, no geometryShader), nothing to test\n");
        return 3;
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t qfam = 0;
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceVulkan12Features e12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    e12.shaderOutputViewportIndex = sovi;
    VkPhysicalDeviceFeatures2 ef = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &e12};
    ef.features.multiViewport = multi;
    ef.features.geometryShader = geom;
    int dic = more && f12.drawIndirectCount, stats = more && f2.features.pipelineStatisticsQuery, wc = more && api >= VK_API_VERSION_1_3;
    e12.drawIndirectCount = dic;
    ef.features.pipelineStatisticsQuery = stats;
    ef.features.occlusionQueryPrecise = more && f2.features.occlusionQueryPrecise;
    if (geom) pc_stages |= VK_SHADER_STAGE_GEOMETRY_BIT;
    const char *names[1] = {"VK_EXT_shader_viewport_index_layer"};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &ef, 0, 1, &qci, 0, NULL, vs_ok && !sovi && ext_vil ? 1u : 0u, names, NULL};
    VK(vkCreateDevice(pd, &dci, NULL, &dev));
#define D(n) n = (PFN_##n)gdpa(dev, #n)
    D(vkGetDeviceQueue); D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer);
    D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory); D(vkBindBufferMemory);
    D(vkMapMemory); D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkBindImageMemory); D(vkCreateImageView); D(vkCreateRenderPass);
    D(vkCreateFramebuffer); D(vkCreateShaderModule); D(vkCreatePipelineLayout); D(vkCreateGraphicsPipelines); D(vkCmdBeginRenderPass);
    D(vkCmdEndRenderPass); D(vkCmdBindPipeline); D(vkCmdPushConstants); D(vkCmdDraw); D(vkCmdSetViewport); D(vkCmdSetScissor);
    D(vkCmdCopyImageToBuffer); D(vkCmdPipelineBarrier);
    D(vkCmdBindIndexBuffer); D(vkCmdDrawIndexed); D(vkCmdDrawIndirect); D(vkCreateQueryPool); D(vkCmdBeginQuery); D(vkCmdEndQuery);
    D(vkCmdResetQueryPool); D(vkGetQueryPoolResults);
    if (dic) D(vkCmdDrawIndexedIndirectCount);
    if (wc) D(vkCmdSetViewportWithCount), D(vkCmdSetScissorWithCount);
#undef D
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    VK(vkCreateCommandPool(dev, &cpi, NULL, &cpool));

    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R32_UINT, {W, H, 1}, 1, 1,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                            VK_IMAGE_LAYOUT_UNDEFINED};
    VK(vkCreateImage(dev, &ii, NULL, &img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    VkDeviceMemory im;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VK(vkAllocateMemory(dev, &mai, NULL, &im));
    VK(vkBindImageMemory(dev, img, im, 0));
    VkImageView iv;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32_UINT,
                                 {0, 0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VK(vkCreateImageView(dev, &vci, NULL, &iv));
    VkAttachmentDescription ad = {0, VK_FORMAT_R32_UINT, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sd = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar};
    /* the attachment write made visible to the copy that reads it back, and the previous copy's read done before the clear
     * (without them Mali's tiler copied the image before the pass resolved: every case read the previous draw, G720 tablet 11-23) */
    VkSubpassDependency dep[2] = {
        {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_TRANSFER_READ_BIT,
         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         VK_ACCESS_TRANSFER_READ_BIT, 0}};
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &ad, 1, &sd, 2, dep};
    VK(vkCreateRenderPass(dev, &rpi, NULL, &rp));
    VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &iv, W, H, 1};
    VK(vkCreateFramebuffer(dev, &fci, NULL, &fb));
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VK(vkCreateBuffer(dev, &bci, NULL, &rbuf));
    vkGetBufferMemoryRequirements(dev, rbuf, &mr);
    VkDeviceMemory bm;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkAllocateMemory(dev, &mai, NULL, &bm));
    VK(vkBindBufferMemory(dev, rbuf, bm, 0));
    VK(vkMapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, (void **)&rb));
    VkPushConstantRange pcr = {pc_stages, 0, 4};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
    VK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
    VkShaderModule vs, fs, pt, gsm[2];
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_vert), spv_vert};
    VK(vkCreateShaderModule(dev, &smi, NULL, &vs));
    smi.codeSize = sizeof(spv_frag), smi.pCode = spv_frag;
    VK(vkCreateShaderModule(dev, &smi, NULL, &fs));
    smi.codeSize = sizeof(spv_pt), smi.pCode = spv_pt;
    VK(vkCreateShaderModule(dev, &smi, NULL, &pt));
    int gs_failed = 0;
    if (vs_ok) {
        VkPipeline pipe_static, pipe_dyn;
        VK(make_pipe(&pipe_static, vs, VK_NULL_HANDLE, fs, 0, NV));
        VK(make_pipe(&pipe_dyn, vs, VK_NULL_HANDLE, fs, 1, NV));
        draw_read(pipe_static, 0, 0, NV);
        judge("static viewports, all four viewports in one draw (instance k -> viewport k)", 0, NV);
        draw_read(pipe_dyn, 1, 0, NV);
        judge("dynamic viewports (vkCmdSetViewport count 4), all four in one draw", 0, NV);
        for (uint32_t k = 0; k < NV; k++) {
            char w[96];
            snprintf(w, sizeof(w), "static viewports, one draw, only instance %u (must land in viewport %u alone)", k, k);
            draw_read(pipe_static, 0, k, 1);
            judge(w, k, 1);
        }
        if (more) more_cases(pipe_static, pipe_dyn, vs, fs, dic, stats, wc, ef.features.occlusionQueryPrecise);
    }
    if (geom) {
        smi.codeSize = sizeof(spv_gs_vi), smi.pCode = spv_gs_vi;
        VK(vkCreateShaderModule(dev, &smi, NULL, &gsm[0]));
        smi.codeSize = sizeof(spv_gs_layer), smi.pCode = spv_gs_layer;
        VK(vkCreateShaderModule(dev, &smi, NULL, &gsm[1]));
        static const char *label[2] = {"GS ViewportIndex", "GS Layer"};
        for (int g = 0; g < 2; g++) {
            VkPipeline gp;
            VkResult r = make_pipe(&gp, pt, gsm[g], fs, 0, 1);
            if (r) {
                gs_failed = 1;
                printf("%s pipeline: FAILED, vkCreateGraphicsPipelines VkResult %d\n", label[g], r);
                continue;
            }
            printf("%s pipeline: created (VkResult 0)\n", label[g]);
            char w[96];
            snprintf(w, sizeof(w), "%s = 0 from the geometry stage, one viewport: lands in viewport 0 alone", label[g]);
            draw_read(gp, 0, 0, 1);
            judge(w, 0, 1);
        }
    } else {
        printf("GS cases: feature absent (geometryShader not advertised)\n");
    }
    printf("%d checks, %d failed\n", checks, failures);
    if (failures) {
        printf("RESULT: FAIL: a pixel case failed (draws land in the wrong viewport / not at all)%s\n", gs_failed ? "; a GS pipeline was also not created" : "");
        return 1;
    }
    if (gs_failed) {
        printf("RESULT: GS pipeline creation failed (see the VkResult lines above)%s\n", vs_ok ? "; the VS cases passed" : "");
        return 4;
    }
    printf("RESULT: PASS: every case that could run passed%s%s\n", vs_ok ? "" : " (VS ViewportIndex cases: feature absent)",
           geom ? "" : " (GS cases: feature absent)");
    return vs_ok ? 0 : 3;
}
