/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * cubefold_check: single-pass cube-map geometry shaders (Unreal Engine's one-pass point-light shadows as DXVK compiles them: Lies of P's
 * D3D11 title on a Mali-G925 tablet spent 86 % of the GPU's time in them) drawn through the bridge. Whatever the bridge makes of them
 * (server_cubefold.c: a multiview vertex shader in place of the geometry stage), every layer's depth and colour must be what the
 * geometry stage gives. Cases, each into its own 64x64 x 6-layer target:
 *   A  inline rendering, the cube shadow pipeline (per-face matrices from a geometry-only UBO, per-face frustum cull), an instanced draw
 *      with a per-instance offset, then an indirect draw;
 *   B  the same from a SECONDARY command buffer in a rendering with secondary contents (DXVK 3's tiler mode), the depth cleared with
 *      vkCmdClearAttachments over the 6 layers inside the secondary;
 *   C  one rendering executing two secondaries: the cube pipeline, then a plain pipeline (no geometry stage) drawing a quad on layer 0;
 *   D  the same triangle into all 6 layers with the face as a flat output written to an R32_UINT colour target (+ depth);
 *   E  the cube pipeline with depth clamp on (its cull tests the z planes: must stay as it is);
 *   F  a cube shader whose face condition also culls back faces (not a frustum cull: must stay as it is);
 *   G  the flat-face geometry stage with a fragment shader that reads gl_Layer (written to a second R32_UINT target);
 *   H  the cube pipeline with depth clipping as dynamic state (VK_EXT_extended_dynamic_state3), set on at the draw: folded;
 *   I  the same pipeline with depth clipping set off at the draw: drawn with its geometry stage (the culls test z planes).
 * --race: a second thread records command buffers (a rendering, binds, a draw) in a loop on a connection of its own while the
 * first folded pipeline is made (for host/cubefold_race_tsan.sh: the server's two threads must not race).
 * --bench N: no geometry pipelines; one command buffer of a rendering with N (bind, draw) pairs recorded 7 times, the server's
 * replay timed at vkEndCommandBuffer; prints "BENCH <ns> ns per command (median of 7)" (the hooks' cost when nothing folds).
 * --out FILE writes every target's texels; --ref FILE compares with such a file (a run with the fold off) and prints
 * "DIFF <case> layer <l>: <n> texels, max <d>". Prints "LAYER <case> <l> covered <n>" (texels the draws touched), PASS/FAIL lines and
 * "OK: n of n checks passed" / "FAIL: ..." last. Shaders: tests/shaders/cubefold/ (glslc -O --target-env=vulkan1.3 -mfmt=num).
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

static const uint32_t spv_cube_vert[] = {
#include "cubefold_cube_vert.inc"
};
static const uint32_t spv_cube_geom[] = {
#include "cubefold_cube_geom.inc"
};
static const uint32_t spv_cube_frag[] = {
#include "cubefold_cube_frag.inc"
};
static const uint32_t spv_flat_vert[] = {
#include "cubefold_flat_vert.inc"
};
static const uint32_t spv_flat_geom[] = {
#include "cubefold_flat_geom.inc"
};
static const uint32_t spv_flat_frag[] = {
#include "cubefold_flat_frag.inc"
};
static const uint32_t spv_plain_vert[] = {
#include "cubefold_plain_vert.inc"
};
static const uint32_t spv_plain_frag[] = {
#include "cubefold_plain_frag.inc"
};
static const uint32_t spv_flatlayer_frag[] = {
#include "cubefold_flatlayer_frag.inc"
};
static const uint32_t spv_badcull_geom[] = {
#include "cubefold_badcull_geom.inc"
};

#define W 64
#define H 64
#define LAYERS 6
#define NCASE 9

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static int failures, checks;
static VkPhysicalDeviceMemoryProperties mp;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceFeatures2);
I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer);
I(vkQueueSubmit); I(vkQueueWaitIdle); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory); I(vkBindBufferMemory);
I(vkMapMemory); I(vkCreateShaderModule); I(vkCreatePipelineLayout); I(vkCreateGraphicsPipelines); I(vkCmdBindPipeline); I(vkCmdDraw);
I(vkCmdDrawIndirect); I(vkCmdPipelineBarrier); I(vkCmdBeginRendering); I(vkCmdEndRendering); I(vkCmdBindDescriptorSets);
I(vkCmdBindVertexBuffers); I(vkCreateDescriptorSetLayout); I(vkCreateDescriptorPool); I(vkAllocateDescriptorSets);
I(vkUpdateDescriptorSets); I(vkDestroyDevice); I(vkDestroyInstance); I(vkCreateImage); I(vkGetImageMemoryRequirements);
I(vkBindImageMemory); I(vkCreateImageView); I(vkCmdCopyImageToBuffer); I(vkCmdExecuteCommands); I(vkCmdClearAttachments);
I(vkCmdSetDepthClipEnableEXT);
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

static VkBuffer buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map)
{
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage};
    VkBuffer b = VK_NULL_HANDLE;
    vkCreateBuffer(dev, &ci, NULL, &b);
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                               find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory m = VK_NULL_HANDLE;
    vkAllocateMemory(dev, &ai, NULL, &m);
    vkBindBufferMemory(dev, b, m, 0);
    vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map);
    return b;
}

typedef struct target {
    VkImage img;
    VkImageView view;
    VkFormat fmt;
    VkImageAspectFlags aspect;
} target;

static target image(VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    target t = {VK_NULL_HANDLE, VK_NULL_HANDLE, fmt, aspect};
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, VK_IMAGE_TYPE_2D, fmt, {W, H, 1}, 1,
                            LAYERS, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    vkCreateImage(dev, &ci, NULL, &t.img);
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, t.img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = find_type(mr.memoryTypeBits, 0);
    VkDeviceMemory m = VK_NULL_HANDLE;
    vkAllocateMemory(dev, &ai, NULL, &m);
    vkBindImageMemory(dev, t.img, m, 0);
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, t.img, VK_IMAGE_VIEW_TYPE_2D_ARRAY, fmt, {0}, {aspect, 0, 1, 0, LAYERS}};
    vkCreateImageView(dev, &vi, NULL, &t.view);
    return t;
}

static VkPipelineLayout layout;

/* --race: the second thread's loop */
typedef struct race_arg {
    VkPipeline p;
    VkImageView view;
    VkBuffer vb;
    volatile int stop;
    int loops;
} race_arg;

/* vertex input: binding 0 positions (vec3), binding 1 per-instance offsets (vec3) when inst */
static VkPipeline pipeline(VkShaderModule vs, VkShaderModule gs, VkShaderModule fs, int inst, VkFormat color, int clamp)
{
    VkPipelineShaderStageCreateInfo st[3];
    uint32_t ns = 0;
    st[ns++] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL};
    if (gs) st[ns++] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_GEOMETRY_BIT, gs, "main", NULL};
    st[ns++] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL};
    VkVertexInputBindingDescription bd[2] = {{0, 12, VK_VERTEX_INPUT_RATE_VERTEX}, {1, 12, VK_VERTEX_INPUT_RATE_INSTANCE}};
    VkVertexInputAttributeDescription ad[2] = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0}, {1, 1, VK_FORMAT_R32G32B32_SFLOAT, 0}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, inst ? 2u : 1u, bd, inst ? 2u : 1u, ad};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vp = {0, 0, W, H, 0, 1};
    VkRect2D sc = {{0, 0}, {W, H}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.depthClampEnable = clamp == 1 ? VK_TRUE : VK_FALSE;
    VkDynamicState dclip = VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT;
    VkPipelineDynamicStateCreateInfo dyn = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 1, &dclip};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, VK_TRUE, VK_TRUE, VK_COMPARE_OP_LESS};
    VkPipelineColorBlendAttachmentState ba = {VK_FALSE};
    ba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY,
                                               color ? 1u : 0u, &ba};
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, color ? 1u : 0u, &color, VK_FORMAT_D16_UNORM,
                                         VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pri, 0, ns, st, &vi, &ia, NULL, &vps, &rs, &ms,
                                       &ds, &cbs, clamp == 2 ? &dyn : NULL, layout, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p);
    if (r) printf("vkCreateGraphicsPipelines: %d\n", r);
    return p;
}

/* cube face view-projections (light at the origin), column-major for the shader */
static void face_matrices(float *out)
{
    static const float fwd[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    static const float upv[6][3] = {{0, -1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}, {0, -1, 0}, {0, -1, 0}};
    const float n = 0.1f, f = 10.0f, A = f / (n - f), B = n * f / (n - f);
    for (int k = 0; k < 6; k++) {
        const float *F = fwd[k], *U = upv[k];
        float s[3] = {F[1] * U[2] - F[2] * U[1], F[2] * U[0] - F[0] * U[2], F[0] * U[1] - F[1] * U[0]};
        float u[3] = {s[1] * F[2] - s[2] * F[1], s[2] * F[0] - s[0] * F[2], s[0] * F[1] - s[1] * F[0]};
        float V[4][4] = {{s[0], s[1], s[2], 0}, {u[0], u[1], u[2], 0}, {-F[0], -F[1], -F[2], 0}, {0, 0, 0, 1}}; /* rows */
        float P[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, A, B}, {0, 0, -1, 0}};
        float M[4][4];
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) {
                M[r][c] = 0;
                for (int q = 0; q < 4; q++) M[r][c] += P[r][q] * V[q][c];
            }
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 4; r++) out[k * 16 + c * 4 + r] = M[r][c];
    }
}

static VkCommandPool pool;

static VkCommandBuffer alloc_cb(VkCommandBufferLevel level)
{
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, level, 1};
    VkCommandBuffer c = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &ai, &c);
    return c;
}

static VkRenderingAttachmentInfo att(VkImageView v, VkImageLayout l, VkAttachmentLoadOp load, VkClearValue cv)
{
    VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, v, l};
    a.loadOp = load;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.clearValue = cv;
    return a;
}

static void barrier(VkCommandBuffer c, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                              from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {aspect, 0, 1, 0, LAYERS}};
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void *race_loop(void *arg)
{
    race_arg *a = arg;
    VkCommandPool rp;
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    if (vkCreateCommandPool(dev, &cpci, NULL, &rp)) return NULL;
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, rp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer c;
    if (vkAllocateCommandBuffers(dev, &ai, &c)) return NULL;
    VkDeviceSize zo = 0;
    while (!a->stop && a->loops < 100000) {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(c, &bi);
        VkRenderingAttachmentInfo da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, a->view, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL};
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, {{0, 0}, {W, H}}, LAYERS, 0, 0, NULL, &da, NULL};
        vkCmdBeginRendering(c, &ri);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, a->p);
        vkCmdBindVertexBuffers(c, 0, 1, &a->vb, &zo);
        vkCmdDraw(c, 6, 1, 0, 0);
        vkCmdEndRendering(c);
        vkEndCommandBuffer(c); /* recorded, never submitted: the server replays it at the end */
        a->loops++;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const char *out_path = NULL, *ref_path = NULL;
    int race = 0, bench = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--race")) race = 1;
        if (!strcmp(argv[i], "--bench") && i + 1 < argc) bench = atoi(argv[i + 1]);
    }
    for (int i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--out")) out_path = argv[++i];
        else if (!strcmp(argv[i], "--ref")) ref_path = argv[++i];
    }
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL: no libvulkan\n");
        return 1;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "cubefold_check", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL: vkCreateInstance\n");
        return 1;
    }
#define IL(name) name = (PFN_##name)gipa(inst, #name)
    IL(vkEnumeratePhysicalDevices); IL(vkGetPhysicalDeviceProperties); IL(vkGetPhysicalDeviceFeatures2); IL(vkGetPhysicalDeviceQueueFamilyProperties);
    IL(vkGetPhysicalDeviceMemoryProperties); IL(vkCreateDevice); IL(vkGetDeviceProcAddr); IL(vkDestroyInstance);
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) {
        printf("FAIL: no GPU\n");
        return 1;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT f3 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceDepthClipEnableFeaturesEXT fc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, &f3};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &fc};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    printf("GPU: %s, Vulkan %u.%u; geometryShader %u, depthClamp %u, dynamicRendering %u\n", props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
           VK_VERSION_MINOR(props.apiVersion), f2.features.geometryShader, f2.features.depthClamp, f13.dynamicRendering);
    if (props.apiVersion < VK_API_VERSION_1_3 || !f2.features.geometryShader || !f2.features.depthClamp || !f13.dynamicRendering ||
        !fc.depthClipEnable || !f3.extendedDynamicState3DepthClipEnable) {
        printf("FAIL: needs geometryShader, depthClamp, dynamicRendering, depthClipEnable and dynamic depth clip (EDS3)\n");
        return 1;
    }
    uint32_t nq = 8;
    VkQueueFamilyProperties qp[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq && !(qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT); qfam++) {}
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT e3 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    e3.extendedDynamicState3DepthClipEnable = VK_TRUE;
    VkPhysicalDeviceDepthClipEnableFeaturesEXT ec = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, &e3};
    ec.depthClipEnable = VK_TRUE;
    VkPhysicalDeviceVulkan13Features e13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &ec};
    e13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceFeatures2 e2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &e13}; /* multiview NOT asked: the bridge turns it on */
    e2.features.geometryShader = VK_TRUE;
    e2.features.depthClamp = VK_TRUE;
    const char *dexts[2] = {"VK_EXT_extended_dynamic_state3", "VK_EXT_depth_clip_enable"};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e2, 0, 1, &qci, 0, NULL, 2, dexts};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAIL: vkCreateDevice\n");
        return 1;
    }
#define DL(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    DL(vkGetDeviceQueue); DL(vkCreateCommandPool); DL(vkAllocateCommandBuffers); DL(vkBeginCommandBuffer); DL(vkEndCommandBuffer); DL(vkQueueSubmit);
    DL(vkQueueWaitIdle); DL(vkCreateBuffer); DL(vkGetBufferMemoryRequirements); DL(vkAllocateMemory); DL(vkBindBufferMemory); DL(vkMapMemory);
    DL(vkCreateShaderModule); DL(vkCreatePipelineLayout); DL(vkCreateGraphicsPipelines); DL(vkCmdBindPipeline); DL(vkCmdDraw); DL(vkCmdDrawIndirect);
    DL(vkCmdPipelineBarrier); DL(vkCmdBeginRendering); DL(vkCmdEndRendering); DL(vkCmdBindDescriptorSets); DL(vkCmdBindVertexBuffers);
    DL(vkCreateDescriptorSetLayout); DL(vkCreateDescriptorPool); DL(vkAllocateDescriptorSets); DL(vkUpdateDescriptorSets); DL(vkDestroyDevice);
    DL(vkCreateImage); DL(vkGetImageMemoryRequirements); DL(vkBindImageMemory); DL(vkCreateImageView); DL(vkCmdCopyImageToBuffer);
    DL(vkCmdExecuteCommands); DL(vkCmdClearAttachments); DL(vkCmdSetDepthClipEnableEXT);
    if (!vkCmdBeginRendering || !vkCmdEndRendering || !vkCmdExecuteCommands || !vkCmdClearAttachments || !vkCmdSetDepthClipEnableEXT) {
        printf("FAIL: the device has no vkCmdBeginRendering (Vulkan 1.3 hidden?)\n");
        return 1;
    }
    vkGetDeviceQueue(dev, qfam, 0, &queue);

    /* the faces' UBO, visible to the geometry stage only (as DXVK lays a GS constant buffer out) */
    void *umap;
    VkBuffer ubo = buffer(6 * 64, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &umap);
    face_matrices(umap);
    VkDescriptorSetLayoutBinding lb = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_GEOMETRY_BIT};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &lb};
    VkDescriptorSetLayout dsl;
    vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl);
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl};
    vkCreatePipelineLayout(dev, &plci, NULL, &layout);
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    vkCreateDescriptorPool(dev, &dpci, NULL, &dp);
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl};
    VkDescriptorSet set;
    vkAllocateDescriptorSets(dev, &dsai, &set);
    VkDescriptorBufferInfo dbi = {ubo, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wds = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &dbi};
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

    /* geometry: a triangle in front of every face, one across the +X/+Z edge, one behind the light's near plane on +Y */
    static const float fwd[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    float verts[64 * 3];
    uint32_t nv = 0;
    for (int k = 0; k < 6; k++) {
        float a[3] = {fwd[k][1], fwd[k][2], fwd[k][0]}, b[3] = {fwd[k][2], fwd[k][0], fwd[k][1]};
        float d = 1.5f + 0.25f * (float)k;
        for (int v = 0; v < 3; v++) {
            float s = v == 0 ? -0.9f : 0.9f, t = v == 2 ? 0.9f : -0.6f;
            for (int c = 0; c < 3; c++) verts[nv * 3 + c] = d * fwd[k][c] + s * a[c] + t * b[c] + (v == 1 ? 0.3f : 0.0f) * fwd[k][c];
            nv++;
        }
    }
    static const float edge[9] = {2.0f, -0.4f, -0.6f, 0.6f, 0.2f, 2.0f, 2.2f, 1.4f, 2.1f};
    memcpy(verts + nv * 3, edge, sizeof(edge));
    nv += 3;
    static const float quad[18] = {-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0};
    void *vmap, *imap, *qmap, *ndmap;
    VkBuffer vb = buffer(sizeof(verts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vmap);
    memcpy(vmap, verts, nv * 12);
    static const float offs[6] = {0, 0, 0, 0.12f, 0.17f, -0.07f};
    VkBuffer ib = buffer(sizeof(offs), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &imap);
    memcpy(imap, offs, sizeof(offs));
    VkBuffer qb = buffer(sizeof(quad), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &qmap);
    memcpy(qmap, quad, sizeof(quad));
    VkDrawIndirectCommand ind = {3, 1, 3, 1}; /* the second triangle again, instance 1 */
    VkBuffer indb = buffer(sizeof(ind), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, &ndmap);
    memcpy(ndmap, &ind, sizeof(ind));

    VkShaderModule cv = shader(spv_cube_vert, sizeof(spv_cube_vert)), cg = shader(spv_cube_geom, sizeof(spv_cube_geom)),
                   cf = shader(spv_cube_frag, sizeof(spv_cube_frag)), fv = shader(spv_flat_vert, sizeof(spv_flat_vert)),
                   fg = shader(spv_flat_geom, sizeof(spv_flat_geom)), ff = shader(spv_flat_frag, sizeof(spv_flat_frag)),
                   pv = shader(spv_plain_vert, sizeof(spv_plain_vert)), pf = shader(spv_plain_frag, sizeof(spv_plain_frag)),
                   bg = shader(spv_badcull_geom, sizeof(spv_badcull_geom));
    VkPipeline p_plain = pipeline(pv, VK_NULL_HANDLE, pf, 0, VK_FORMAT_UNDEFINED, 0);
    if (bench > 0) {
        target bt = image(VK_FORMAT_D16_UNORM, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkCommandPoolCreateInfo bpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
        vkCreateCommandPool(dev, &bpci, NULL, &pool);
        VkCommandBuffer bc = alloc_cb(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        double ns[7];
        VkDeviceSize z0 = 0;
        for (int rep = 0; rep < 7; rep++) {
            VkCommandBufferBeginInfo bbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            vkBeginCommandBuffer(bc, &bbi);
            VkRenderingAttachmentInfo bda = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, bt.view, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL};
            bda.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            bda.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo bri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, {{0, 0}, {W, H}}, LAYERS, 0, 0, NULL, &bda, NULL};
            vkCmdBeginRendering(bc, &bri);
            vkCmdBindVertexBuffers(bc, 0, 1, &qb, &z0);
            for (int k = 0; k < bench; k++) {
                vkCmdBindPipeline(bc, VK_PIPELINE_BIND_POINT_GRAPHICS, p_plain);
                vkCmdDraw(bc, 6, 1, 0, 0);
            }
            vkCmdEndRendering(bc);
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            vkEndCommandBuffer(bc);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            ns[rep] = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / (2.0 * bench + 3);
        }
        for (int i = 0; i < 7; i++)
            for (int j = i + 1; j < 7; j++)
                if (ns[j] < ns[i]) {
                    double t = ns[i];
                    ns[i] = ns[j];
                    ns[j] = t;
                }
        printf("BENCH %.1f ns per command (median of 7; min %.1f max %.1f; %d binds + draws)\n", ns[3], ns[0], ns[6], bench);
        vkDestroyDevice(dev, NULL);
        vkDestroyInstance(inst, NULL);
        return 0;
    }
    pthread_t rt;
    race_arg ra = {p_plain, VK_NULL_HANDLE, qb, 0, 0};
    target rtarget;
    if (race) {
        rtarget = image(VK_FORMAT_D16_UNORM, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
        ra.view = rtarget.view;
        pthread_create(&rt, NULL, race_loop, &ra);
        struct timespec ts = {0, 200 * 1000 * 1000};
        nanosleep(&ts, NULL); /* the loop is running when the first fold comes */
    }
    VkPipeline p_cube = pipeline(cv, cg, cf, 1, VK_FORMAT_UNDEFINED, 0), p_flat = pipeline(fv, fg, ff, 0, VK_FORMAT_R32_UINT, 0),
               p_clamp = pipeline(cv, cg, cf, 1, VK_FORMAT_UNDEFINED, 1),
               p_bad = pipeline(cv, bg, cf, 1, VK_FORMAT_UNDEFINED, 0),
               p_flatlayer = pipeline(fv, fg, shader(spv_flatlayer_frag, sizeof(spv_flatlayer_frag)), 0, VK_FORMAT_R32_UINT, 0),
               p_dyn = pipeline(cv, cg, cf, 1, VK_FORMAT_UNDEFINED, 2);
    if (race) {
        struct timespec ts = {0, 200 * 1000 * 1000};
        nanosleep(&ts, NULL);
        ra.stop = 1;
        pthread_join(rt, NULL);
        char d0[64];
        snprintf(d0, sizeof(d0), "%d command buffers recorded", ra.loops);
        check(ra.loops > 0, "second thread recorded while the pipelines were made", d0);
    }
    check(p_cube && p_flat && p_plain && p_clamp && p_bad && p_flatlayer && p_dyn, "pipelines made", NULL);

    target dt[NCASE], col = image(VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT),
                      col2 = image(VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    for (int c = 0; c < NCASE; c++) dt[c] = image(VK_FORMAT_D16_UNORM, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    vkCreateCommandPool(dev, &cpci, NULL, &pool);
    VkClearValue one = {.depthStencil = {1.0f, 0}}, zero = {.color = {.uint32 = {0, 0, 0, 0}}};
    VkDeviceSize zo[2] = {0, 0};
    VkBuffer vbs[2] = {vb, ib};
    VkFormat dfmt = VK_FORMAT_D16_UNORM;

    /* secondaries: B (clear + cube), C1 (cube), C2 (plain quad on layer 0) */
    VkCommandBufferInheritanceRenderingInfo iri = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, NULL, 0, 0, 0, NULL, dfmt,
                                                   VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT};
    VkCommandBufferInheritanceInfo ii = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, &iri};
    VkCommandBufferBeginInfo sbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &ii};
    VkCommandBuffer sb = alloc_cb(VK_COMMAND_BUFFER_LEVEL_SECONDARY), sc1 = alloc_cb(VK_COMMAND_BUFFER_LEVEL_SECONDARY),
                    sc2 = alloc_cb(VK_COMMAND_BUFFER_LEVEL_SECONDARY);
    vkBeginCommandBuffer(sb, &sbi);
    VkClearAttachment ca = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, one};
    VkClearRect cr = {{{0, 0}, {W, H}}, 0, LAYERS};
    vkCmdClearAttachments(sb, 1, &ca, 1, &cr);
    vkCmdBindPipeline(sb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_cube);
    vkCmdBindDescriptorSets(sb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    vkCmdBindVertexBuffers(sb, 0, 2, vbs, zo);
    vkCmdDraw(sb, nv, 2, 0, 0);
    vkEndCommandBuffer(sb);
    vkBeginCommandBuffer(sc1, &sbi);
    vkCmdBindPipeline(sc1, VK_PIPELINE_BIND_POINT_GRAPHICS, p_cube);
    vkCmdBindDescriptorSets(sc1, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    vkCmdBindVertexBuffers(sc1, 0, 2, vbs, zo);
    vkCmdDraw(sc1, nv, 2, 0, 0);
    vkEndCommandBuffer(sc1);
    vkBeginCommandBuffer(sc2, &sbi);
    vkCmdBindPipeline(sc2, VK_PIPELINE_BIND_POINT_GRAPHICS, p_plain);
    vkCmdBindVertexBuffers(sc2, 0, 1, &qb, zo);
    vkCmdDraw(sc2, 6, 1, 0, 0);
    vkEndCommandBuffer(sc2);

    VkCommandBuffer cb = alloc_cb(VK_COMMAND_BUFFER_LEVEL_PRIMARY);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    for (int c = 0; c < NCASE; c++) barrier(cb, dt[c].img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
    barrier(cb, col.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    barrier(cb, col2.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, {{0, 0}, {W, H}}, LAYERS, 0, 0, NULL, NULL, NULL};
    VkRenderingAttachmentInfo da;
    /* A, E, F: inline */
    VkPipeline inl[3] = {p_cube, p_clamp, p_bad};
    int inl_case[3] = {0, 4, 5};
    for (int k = 0; k < 3; k++) {
        da = att(dt[inl_case[k]].view, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR, one);
        ri.pDepthAttachment = &da;
        ri.flags = 0;
        vkCmdBeginRendering(cb, &ri);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, inl[k]);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
        vkCmdBindVertexBuffers(cb, 0, 2, vbs, zo);
        vkCmdDraw(cb, nv, 2, 0, 0);
        if (k == 0) vkCmdDrawIndirect(cb, indb, 0, 1, sizeof(ind));
        vkCmdEndRendering(cb);
    }
    /* B: secondary contents, cleared inside */
    da = att(dt[1].view, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_DONT_CARE, one);
    ri.pDepthAttachment = &da;
    ri.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
    vkCmdBeginRendering(cb, &ri);
    vkCmdExecuteCommands(cb, 1, &sb);
    vkCmdEndRendering(cb);
    /* C: two secondaries, folded then plain */
    da = att(dt[2].view, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR, one);
    vkCmdBeginRendering(cb, &ri);
    VkCommandBuffer two[2] = {sc1, sc2};
    vkCmdExecuteCommands(cb, 2, two);
    vkCmdEndRendering(cb);
    /* D: flat face output to colour */
    da = att(dt[3].view, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR, one);
    VkRenderingAttachmentInfo cat = att(col.view, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR, zero);
    ri.flags = 0;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &cat;
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_flat);
    vkCmdBindVertexBuffers(cb, 0, 1, &vb, zo);
    vkCmdDraw(cb, 9, 1, 0, 0);
    vkCmdEndRendering(cb);
    /* G: the face read from gl_Layer */
    da = att(dt[6].view, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR, one);
    VkRenderingAttachmentInfo cat2 = att(col2.view, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR, zero);
    ri.pColorAttachments = &cat2;
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_flatlayer);
    vkCmdBindVertexBuffers(cb, 0, 1, &vb, zo);
    vkCmdDraw(cb, 9, 1, 0, 0);
    vkCmdEndRendering(cb);
    /* H, I: depth clipping as dynamic state, on, then off */
    ri.colorAttachmentCount = 0;
    ri.pColorAttachments = NULL;
    for (int k = 0; k < 2; k++) {
        da = att(dt[7 + k].view, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR, one);
        vkCmdBeginRendering(cb, &ri);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_dyn);
        vkCmdSetDepthClipEnableEXT(cb, k == 0 ? VK_TRUE : VK_FALSE);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
        vkCmdBindVertexBuffers(cb, 0, 2, vbs, zo);
        vkCmdDraw(cb, nv, 2, 0, 0);
        vkCmdEndRendering(cb);
    }
    /* read back: 6 depth targets (2 bytes a texel), then the colour target (4 bytes) */
    size_t dbytes = (size_t)W * H * LAYERS * 2, cbytes = (size_t)W * H * LAYERS * 4, total = dbytes * NCASE + 2 * cbytes;
    void *rmap;
    VkBuffer rb = buffer(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rmap);
    for (int c = 0; c < NCASE; c++) {
        barrier(cb, dt[c].img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy r = {dbytes * c, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, LAYERS}, {0, 0, 0}, {W, H, 1}};
        vkCmdCopyImageToBuffer(cb, dt[c].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &r);
    }
    barrier(cb, col.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy r = {dbytes * NCASE, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, LAYERS}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cb, col.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &r);
    barrier(cb, col2.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    r.bufferOffset = dbytes * NCASE + cbytes;
    vkCmdCopyImageToBuffer(cb, col2.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &r);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
    VkResult sr = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    VkResult wr = vkQueueWaitIdle(queue);
    char d[160];
    snprintf(d, sizeof(d), "submit %d, wait %d", sr, wr);
    check(sr == VK_SUCCESS && wr == VK_SUCCESS, "frame drawn", d);

    /* what the draws covered, per case and layer */
    static const char cname[NCASE + 1] = "ABCDEFGHI";
    const uint16_t *dd = rmap;
    const uint32_t *cc = (const uint32_t *)((const uint8_t *)rmap + dbytes * NCASE);
    int empty_a = 0, empty_d = 0;
    for (int c = 0; c < NCASE; c++)
        for (int l = 0; l < LAYERS; l++) {
            uint32_t cov = 0;
            for (int t = 0; t < W * H; t++) cov += dd[(size_t)c * W * H * LAYERS + (size_t)l * W * H + t] != 0xffff;
            printf("LAYER %c %d covered %u\n", cname[c], l, cov);
            if (c == 0 && !cov) empty_a++;
        }
    for (int l = 0; l < LAYERS; l++) {
        uint32_t cov = 0, right = 0;
        for (int t = 0; t < W * H; t++) {
            uint32_t v = cc[(size_t)l * W * H + t];
            cov += v != 0;
            right += v == 0 || v == (uint32_t)l * 16u + 3u;
        }
        printf("LAYER D-colour %d covered %u right %u\n", l, cov, right);
        if (!cov || right != W * H) empty_d++;
    }
    check(!empty_a, "case A: every face drew something", NULL);
    check(!empty_d, "case D: every layer has its face's value", NULL);
    const uint32_t *cc2 = cc + (size_t)W * H * LAYERS;
    int empty_g = 0;
    for (int l = 0; l < LAYERS; l++) {
        uint32_t cov = 0, right = 0;
        for (int t = 0; t < W * H; t++) {
            uint32_t v = cc2[(size_t)l * W * H + t];
            cov += v != 0;
            right += v == 0 || v == (uint32_t)l * 16u + 5u;
        }
        printf("LAYER G-colour %d covered %u right %u\n", l, cov, right);
        if (!cov || right != W * H) empty_g++;
    }
    check(!empty_g, "case G: every layer read its face from gl_Layer", NULL);
    if (out_path) {
        FILE *f = fopen(out_path, "wb");
        check(f && fwrite(rmap, 1, total, f) == total, "texels written", out_path);
        if (f) fclose(f);
    }
    if (ref_path) {
        uint8_t *ref = malloc(total);
        FILE *f = fopen(ref_path, "rb");
        int got = f && ref && fread(ref, 1, total, f) == total;
        if (f) fclose(f);
        check(got, "reference read", ref_path);
        int bad = 0;
        for (int c = 0; got && c <= NCASE + 1; c++)
            for (int l = 0; l < LAYERS; l++) {
                uint32_t diff = 0, maxd = 0;
                for (int t = 0; t < W * H; t++) {
                    uint32_t a, b;
                    if (c < NCASE) {
                        a = dd[(size_t)c * W * H * LAYERS + (size_t)l * W * H + t];
                        b = ((const uint16_t *)ref)[(size_t)c * W * H * LAYERS + (size_t)l * W * H + t];
                    } else {
                        size_t o = (size_t)(c - NCASE) * W * H * LAYERS + (size_t)l * W * H + t;
                        a = cc[o];
                        b = ((const uint32_t *)(ref + dbytes * NCASE))[o];
                    }
                    if (a != b) {
                        diff++;
                        uint32_t dv = a > b ? a - b : b - a;
                        if (dv > maxd) maxd = dv;
                    }
                }
                if (diff) {
                    printf("DIFF %s layer %d: %u texels, max %u\n", c < NCASE ? (char[2]){cname[c], 0} : c == NCASE ? "D-colour" : "G-colour", l, diff, maxd);
                    bad++;
                }
            }
        check(got && !bad, "every layer of every case equals the reference", NULL);
        free(ref);
    }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    if (failures) printf("FAIL: %d of %d checks failed\n", failures, checks);
    else printf("OK: %d of %d checks passed\n", checks, checks);
    return failures ? 1 : 0;
}
