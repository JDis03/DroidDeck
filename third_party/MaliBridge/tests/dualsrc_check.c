/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * dualsrc_check: dual-source blending (D3D's SRC1 factors, GL's ARB_blend_func_extended). A GPU
 * without dualSrcBlend (Mali up to r44) gets it reported by the bridge (DXVK and Zink's GL 3.3 need
 * it) and drawn by server_emu_dualsrc.c. Each case clears a 64x64 RGBA8 target to an "outside"
 * colour (0.8, 0.6, 0.4, 1.0), draws one quad whose fragment shader writes source 0 at
 * (location 0, index 0) and source 1 at (location 0, index 1), and reads the middle back:
 *
 *   - glass: colour = src0 * ONE + dst * SRC1_COLOR (a tinted window: what is behind it,
 *     multiplied by the tint, plus a faint reflection). Taking the second source's factor from the
 *     first source (the old approximation) turns what is behind into near black.
 *   - text: colour = src0 * ONE + dst * (1 - SRC1_COLOR) (sub-pixel text, Chromium's/Skia's shape)
 *   - alpha only: colour plain (ONE, ZERO), alpha = src0.a + dst.a * (1 - SRC1_ALPHA)
 *   - subtract: colour = src0 * ONE - dst * SRC1_COLOR ... reverse: dst * SRC1_COLOR - src0
 *   - two draws in a row with the pipeline bound once (each is drawn whole)
 *   - a plain blend (SRC_ALPHA, ONE_MINUS_SRC_ALPHA) after a dual-source draw: unchanged
 *   - alpha forms: Unreal's coloured transmittance (dst * SRC1_COLOR, alpha dst * SRC1_ALPHA),
 *     dst * (1 - SRC1_ALPHA) in both groups, reverse subtract with dst * SRC1_ALPHA
 *   - a colour write mask (blue and alpha kept), blend constants with a second-source factor,
 *     MAX with second-source factors (ignored)
 *   - depth and stencil (a D/S attachment, depth cleared to 1, stencil to 0): the depth write on
 *     with LESS, static and set at record time (VK_EXT_extended_dynamic_state, DXVK's way); a
 *     stencil op set at record time (increment, EQUAL 0), with the write mask static and dynamic:
 *     each draw must blend whole, write depth / increment the stencil once (a probe after it)
 *   - occlusion queries: a visible glass counts samples, a hidden one counts none (a precise count
 *     is printed: a draw split in two passes counts twice, a known difference)
 *   - dynamic rendering, and the draw recorded in a secondary command buffer
 * Args: none, "eds3" (dualSrcBlend is reported but only a split can draw it: the guest must not be offered
 * VK_EXT_extended_dynamic_state3's colorBlendEquation, whose dynamic blend state skips the split; nothing else
 * is drawn), or "fallbacks": pipelines the bridge must leave to its approximation (a first-source
 * factor that uses the second source, a colour factor reading the destination alpha with the
 * alpha multiplied by the second source, alpha to coverage, a fragment shader with a storage
 * write); they are made and drawn once, nothing is checked on the pixels.
 * Prints PASS/FAIL per case and "N of M checks failed" / "all M checks passed" last.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* glslc -O --target-env=vulkan1.1 -mfmt=num of tests/dualsrc.vert and tests/dualsrc.frag */
static const uint32_t spv_vert[] = {
#include "dualsrc_vert.inc"
};
static const uint32_t spv_frag[] = {
#include "dualsrc_frag.inc"
};
/* tests/dualsrc_store.frag (the same outputs plus an atomicAdd on a storage buffer) */
static const uint32_t spv_store[] = {
#include "dualsrc_store_frag.inc"
};

#define W 64
#define H 64

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static int failures, checks;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceFeatures);
I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkBeginCommandBuffer); I(vkEndCommandBuffer);
I(vkQueueSubmit); I(vkQueueWaitIdle); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory);
I(vkBindBufferMemory); I(vkMapMemory); I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkBindImageMemory);
I(vkCreateImageView); I(vkCreateRenderPass); I(vkCreateFramebuffer); I(vkCreateShaderModule); I(vkCreatePipelineLayout);
I(vkCreateGraphicsPipelines); I(vkCmdBeginRenderPass); I(vkCmdEndRenderPass); I(vkCmdBindPipeline); I(vkCmdDraw);
I(vkCmdCopyImageToBuffer); I(vkCmdPushConstants); I(vkResetCommandBuffer); I(vkDestroyDevice); I(vkDestroyInstance);
I(vkEnumerateDeviceExtensionProperties); I(vkGetPhysicalDeviceFeatures2); I(vkGetPhysicalDeviceFormatProperties);
I(vkCreateQueryPool); I(vkCmdBeginQuery); I(vkCmdEndQuery); I(vkCmdResetQueryPool); I(vkGetQueryPoolResults);
I(vkCmdExecuteCommands); I(vkCmdPipelineBarrier); I(vkCmdBeginRendering); I(vkCmdEndRendering);
I(vkCmdSetDepthWriteEnable); I(vkCmdSetStencilOp); I(vkCmdSetStencilWriteMask); I(vkCreateDescriptorSetLayout);
#undef I

static void check(int ok, const char *what, const char *detail)
{
    checks++;
    if (!ok) failures++;
    printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail && *detail ? ": " : "", detail ? detail : "");
    fflush(stdout);
}

static VkPhysicalDeviceMemoryProperties mp;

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

static VkRenderPass rp;
static VkFramebuffer fb;
static VkPipelineLayout pl;
static VkCommandBuffer cmd;
static VkBuffer rbuf;
static uint8_t *pixels;
static VkImage img;
static VkPipelineShaderStageCreateInfo st[2];

typedef struct { float s0[4], s1[4], rect[4]; } pc_t;

/* What a pipeline differs in from make()'s: all zero = make()'s. */
typedef struct {
    VkColorComponentFlags mask;   /* 0: all four */
    const float *consts;          /* blend constants */
    const VkPipelineDepthStencilStateCreateInfo *ds;
    const VkDynamicState *dyn;
    uint32_t ndyn;
    VkRenderPass rp;              /* 0: the colour-only pass */
    int dynrend;                  /* VkPipelineRenderingCreateInfo, no render pass */
    int a2c;                      /* alpha to coverage */
    int blend_off;                /* no blending */
    VkPipelineLayout layout;      /* 0: the push-constant layout */
    const VkPipelineShaderStageCreateInfo *stages;
} popts;

static VkPipeline make_ex(VkBlendFactor cs, VkBlendFactor cd, VkBlendOp cop, VkBlendFactor as, VkBlendFactor ad, VkBlendOp aop,
                          const popts *o);

static VkPipeline make(VkBlendFactor cs, VkBlendFactor cd, VkBlendOp cop, VkBlendFactor as, VkBlendFactor ad, VkBlendOp aop)
{
    popts o = {0};
    return make_ex(cs, cd, cop, as, ad, aop, &o);
}

static VkPipeline make_ex(VkBlendFactor cs, VkBlendFactor cd, VkBlendOp cop, VkBlendFactor as, VkBlendFactor ad, VkBlendOp aop,
                          const popts *o)
{
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkViewport vp = {0, 0, W, H, 0, 1};
    VkRect2D sc = {{0, 0}, {W, H}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    ms.alphaToCoverageEnable = o->a2c ? VK_TRUE : VK_FALSE;
    VkPipelineColorBlendAttachmentState cba = {o->blend_off ? VK_FALSE : VK_TRUE, cs, cd, cop, as, ad, aop, o->mask ? o->mask : 0xF};
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0}};
    if (o->consts) memcpy(cbs.blendConstants, o->consts, sizeof(cbs.blendConstants));
    VkPipelineDynamicStateCreateInfo dys = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, o->ndyn, o->dyn};
    static const VkFormat cfmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &cfmt, VK_FORMAT_UNDEFINED,
                                         VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, o->dynrend ? &pri : NULL, 0, 2,
                                         o->stages ? o->stages : st, &vi, &ia, NULL, &vps, &rs, &ms, o->ds, &cbs,
                                         o->ndyn ? &dys : NULL, o->layout ? o->layout : pl,
                                         o->dynrend ? VK_NULL_HANDLE : (o->rp ? o->rp : rp), 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &p);
    if (r) {
        char m[64];
        snprintf(m, sizeof(m), "VkResult %d", r);
        check(0, "vkCreateGraphicsPipelines", m);
    }
    return p;
}

/* One render pass: clear, then each draw {pipeline (or none: keep), s0, s1, rect}; the picture is read back. */
typedef struct { VkPipeline p; pc_t pc; } draw_t;

static int render(const draw_t *d, int n)
{
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cmd, &bi);
    VkClearValue cv = {.color = {{0.8f, 0.6f, 0.4f, 1.0f}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {W, H}}, 1, &cv};
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    for (int i = 0; i < n; i++) {
        if (d[i].p) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d[i].p);
        vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc_t), &d[i].pc);
        vkCmdDraw(cmd, 6, 1, 0, 0);
    }
    vkCmdEndRenderPass(cmd);
    VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
    if (vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) || vkQueueWaitIdle(queue)) return 0;
    return 1;
}

/* Pixel (x, y) against the expected colour in 0..1 (within 3/255 per channel). */
static int px_is(int x, int y, const float *want, char *msg, size_t len)
{
    const uint8_t *p = pixels + (y * W + x) * 4;
    int ok = 1;
    for (int c = 0; c < 4; c++)
        if (fabsf(p[c] - want[c] * 255.0f) > 3.5f) ok = 0;
    snprintf(msg, len, "(%d,%d) = %u %u %u %u, expected %.0f %.0f %.0f %.0f", x, y, p[0], p[1], p[2], p[3], want[0] * 255, want[1] * 255,
             want[2] * 255, want[3] * 255);
    return ok;
}

#define FULL {-1, -1, 1, 1}
#define LEFT {-1, -1, 0, 1}
#define RIGHT {0, -1, 1, 1}

/* ------------------------------------------------------------ depth / stencil, queries, dynamic rendering, secondaries */

static VkFormat dsfmt;
static VkRenderPass rp_ds;
static VkFramebuffer fb_ds;
static VkQueryPool qpool;
static VkCommandPool cpool;
static int have_eds, have_dr, have_precise;

/* Records one draw's dynamic state before it: bit 0 depth write on, bit 1 stencil op increment on
 * pass / EQUAL, bit 2 stencil write mask 0xff; bit 3 depth write off. */
typedef struct { VkPipeline p; pc_t pc; int dyn; int query; /* 1 + index: a query around it; 0x100 precise */ } dsdraw_t;

static void record_dyn(int dyn)
{
    if (dyn & 1) vkCmdSetDepthWriteEnable(cmd, VK_TRUE);
    if (dyn & 8) vkCmdSetDepthWriteEnable(cmd, VK_FALSE);
    if (dyn & 4) vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
    if (dyn & 2)
        vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_KEEP,
                          VK_COMPARE_OP_EQUAL);
}

static int submit(void)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL};
    return !vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) && !vkQueueWaitIdle(queue);
}

/* The colour + depth/stencil pass: clear (depth 1, stencil 0), the draws (queries reset first), read back. */
static int render_ds(const dsdraw_t *d, int n)
{
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cmd, &bi);
    if (qpool) vkCmdResetQueryPool(cmd, qpool, 0, 4);
    VkClearValue cv[2] = {{.color = {{0.8f, 0.6f, 0.4f, 1.0f}}}, {.depthStencil = {1.0f, 0}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp_ds, fb_ds, {{0, 0}, {W, H}}, 2, cv};
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    for (int i = 0; i < n; i++) {
        if (d[i].p) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d[i].p);
        record_dyn(d[i].dyn);
        vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc_t), &d[i].pc);
        if (d[i].query) vkCmdBeginQuery(cmd, qpool, (d[i].query & 0xff) - 1, (d[i].query & 0x100) ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
        vkCmdDraw(cmd, 6, 1, 0, 0);
        if (d[i].query) vkCmdEndQuery(cmd, qpool, (d[i].query & 0xff) - 1);
    }
    vkCmdEndRenderPass(cmd);
    VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);
    vkEndCommandBuffer(cmd);
    return submit();
}

/* The colour-only pass with the draw recorded in a secondary command buffer. */
static int render_secondary(VkPipeline p, const pc_t *pc)
{
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_SECONDARY, 1};
    static VkCommandBuffer sec;
    if (!sec && vkAllocateCommandBuffers(dev, &cai, &sec)) return 0;
    VkCommandBufferInheritanceInfo ii = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, NULL, rp, 0, fb, VK_FALSE, 0, 0};
    VkCommandBufferBeginInfo sbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &ii};
    vkResetCommandBuffer(sec, 0);
    vkBeginCommandBuffer(sec, &sbi);
    vkCmdBindPipeline(sec, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdPushConstants(sec, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc_t), pc);
    vkCmdDraw(sec, 6, 1, 0, 0);
    vkEndCommandBuffer(sec);
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cmd, &bi);
    VkClearValue cv = {.color = {{0.8f, 0.6f, 0.4f, 1.0f}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {W, H}}, 1, &cv};
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
    vkCmdExecuteCommands(cmd, 1, &sec);
    vkCmdEndRenderPass(cmd);
    VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);
    vkEndCommandBuffer(cmd);
    return submit();
}

/* Dynamic rendering into the same image (cleared by the rendering), then read back. */
static int render_dynrend(VkPipeline p, const pc_t *pc, VkImageView view)
{
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cmd, &bi);
    VkImageMemoryBarrier b0 = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                               {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, view, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                    VK_ATTACHMENT_STORE_OP_STORE, {.color = {{0.8f, 0.6f, 0.4f, 1.0f}}}};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, {{0, 0}, {W, H}}, 1, 0, 1, &ca, NULL, NULL};
    vkCmdBeginRendering(cmd, &ri);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc_t), pc);
    vkCmdDraw(cmd, 6, 1, 0, 0);
    vkCmdEndRendering(cmd);
    VkImageMemoryBarrier b1 = b0;
    b1.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b1.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
    VkBufferImageCopy bic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);
    vkEndCommandBuffer(cmd);
    return submit();
}

int main(int argc, char **argv)
{
    int fallbacks = argc > 1 && !strcmp(argv[1], "fallbacks");
    int eds3 = argc > 1 && !strcmp(argv[1], "eds3");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAIL no libvulkan\n"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "dualsrc_check", 1, "DXVK", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) { printf("FAIL vkCreateInstance\n"); return 1; }
#define L(name) name = (PFN_##name)gipa(inst, #name)
    L(vkEnumeratePhysicalDevices); L(vkGetPhysicalDeviceProperties); L(vkGetPhysicalDeviceFeatures);
    L(vkGetPhysicalDeviceQueueFamilyProperties); L(vkGetPhysicalDeviceMemoryProperties); L(vkCreateDevice); L(vkGetDeviceProcAddr);
    L(vkDestroyInstance); L(vkEnumerateDeviceExtensionProperties); L(vkGetPhysicalDeviceFeatures2); L(vkGetPhysicalDeviceFormatProperties);
#undef L
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) { printf("FAIL no GPU\n"); return 1; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("GPU: %s\n", props.deviceName);
    char msg[256];
    VkPhysicalDeviceFeatures have;
    vkGetPhysicalDeviceFeatures(pd, &have);
    check(have.dualSrcBlend, "dualSrcBlend reported", NULL);
    if (!have.dualSrcBlend) goto out;
    if (eds3) {
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT e3 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 q2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &e3};
        vkGetPhysicalDeviceFeatures2(pd, &q2);
        snprintf(msg, sizeof(msg), "extendedDynamicState3ColorBlendEquation %d, ...ColorBlendEnable %d", e3.extendedDynamicState3ColorBlendEquation,
                 e3.extendedDynamicState3ColorBlendEnable);
        check(!e3.extendedDynamicState3ColorBlendEquation, "dynamic colour blend equation not offered with the split's dual-source blending", msg);
        goto out;
    }

    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t qfam = 0;
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    /* dynamic depth/stencil state (core 1.3 or VK_EXT_extended_dynamic_state), dynamic rendering (1.3 or the KHR one) */
    int core13 = props.apiVersion >= VK_API_VERSION_1_3;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne + 1, sizeof(*ep));
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
    int x_eds = 0, x_dr = 0;
    for (uint32_t i = 0; i < ne; i++) {
        x_eds |= !strcmp(ep[i].extensionName, "VK_EXT_extended_dynamic_state");
        x_dr |= !strcmp(ep[i].extensionName, "VK_KHR_dynamic_rendering");
    }
    free(ep);
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT edsf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceDynamicRenderingFeatures drf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, &edsf};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &drf};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    have_eds = core13 || (x_eds && edsf.extendedDynamicState);
    have_dr = (core13 || x_dr) && drf.dynamicRendering;
    have_precise = have.occlusionQueryPrecise;
    printf("Vulkan %u.%u, dynamic depth/stencil state %s, dynamic rendering %s, precise occlusion %s\n", VK_API_VERSION_MAJOR(props.apiVersion),
           VK_API_VERSION_MINOR(props.apiVersion), have_eds ? "yes" : "no", have_dr ? "yes" : "no", have_precise ? "yes" : "no");
    const char *exts[2];
    uint32_t nx = 0;
    if (!core13 && have_eds) exts[nx++] = "VK_EXT_extended_dynamic_state";
    if (!core13 && have_dr) exts[nx++] = "VK_KHR_dynamic_rendering";
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT edse = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, NULL,
                                                            VK_TRUE};
    VkPhysicalDeviceDynamicRenderingFeatures dre = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, NULL, VK_TRUE};
    void *chain = NULL;
    if (have_dr) dre.pNext = chain, chain = &dre;
    if (!core13 && have_eds) edse.pNext = chain, chain = &edse;
    VkPhysicalDeviceFeatures en = {0};
    en.dualSrcBlend = VK_TRUE;
    en.occlusionQueryPrecise = have.occlusionQueryPrecise;
    en.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, chain, 0, 1, &qci, 0, NULL, nx, exts, &en};
    VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
    snprintf(msg, sizeof(msg), "VkResult %d", r);
    check(r == VK_SUCCESS, "vkCreateDevice with dualSrcBlend", msg);
    if (r) goto out;
#define D(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    D(vkGetDeviceQueue); D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer);
    D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory);
    D(vkBindBufferMemory); D(vkMapMemory); D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkBindImageMemory);
    D(vkCreateImageView); D(vkCreateRenderPass); D(vkCreateFramebuffer); D(vkCreateShaderModule); D(vkCreatePipelineLayout);
    D(vkCreateGraphicsPipelines); D(vkCmdBeginRenderPass); D(vkCmdEndRenderPass); D(vkCmdBindPipeline); D(vkCmdDraw);
    D(vkCmdCopyImageToBuffer); D(vkCmdPushConstants); D(vkResetCommandBuffer); D(vkDestroyDevice);
    D(vkCreateQueryPool); D(vkCmdBeginQuery); D(vkCmdEndQuery); D(vkCmdResetQueryPool); D(vkGetQueryPoolResults);
    D(vkCmdExecuteCommands); D(vkCmdPipelineBarrier); D(vkCmdSetStencilWriteMask); D(vkCreateDescriptorSetLayout);
#undef D
    if (core13) {
        vkCmdSetDepthWriteEnable = (PFN_vkCmdSetDepthWriteEnable)vkGetDeviceProcAddr(dev, "vkCmdSetDepthWriteEnable");
        vkCmdSetStencilOp = (PFN_vkCmdSetStencilOp)vkGetDeviceProcAddr(dev, "vkCmdSetStencilOp");
        vkCmdBeginRendering = (PFN_vkCmdBeginRendering)vkGetDeviceProcAddr(dev, "vkCmdBeginRendering");
        vkCmdEndRendering = (PFN_vkCmdEndRendering)vkGetDeviceProcAddr(dev, "vkCmdEndRendering");
    } else {
        if (have_eds) vkCmdSetDepthWriteEnable = (PFN_vkCmdSetDepthWriteEnable)vkGetDeviceProcAddr(dev, "vkCmdSetDepthWriteEnableEXT");
        if (have_eds) vkCmdSetStencilOp = (PFN_vkCmdSetStencilOp)vkGetDeviceProcAddr(dev, "vkCmdSetStencilOpEXT");
        if (have_dr) vkCmdBeginRendering = (PFN_vkCmdBeginRendering)vkGetDeviceProcAddr(dev, "vkCmdBeginRenderingKHR");
        if (have_dr) vkCmdEndRendering = (PFN_vkCmdEndRendering)vkGetDeviceProcAddr(dev, "vkCmdEndRenderingKHR");
    }
    have_eds = have_eds && vkCmdSetDepthWriteEnable && vkCmdSetStencilOp;
    have_dr = have_dr && vkCmdBeginRendering && vkCmdEndRendering;
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);

    /* ---- target, render pass, readback */
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageCreateInfo imci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, fmt, {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkMemoryRequirements mr;
    VkDeviceMemory imem;
    if (vkCreateImage(dev, &imci, NULL, &img)) { check(0, "setup", "image"); goto out; }
    vkGetImageMemoryRequirements(dev, img, &mr);
    uint32_t t = find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) t = find_type(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
    if (vkAllocateMemory(dev, &mai, NULL, &imem) || vkBindImageMemory(dev, img, imem, 0)) { check(0, "setup", "image memory"); goto out; }
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, fmt, {0},
                                 {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    vkCreateImageView(dev, &vci, NULL, &view);
    VkAttachmentDescription att = {0, fmt, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                   VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ref, NULL, NULL, 0, NULL};
    VkSubpassDependency dep = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &sub, 1, &dep};
    vkCreateRenderPass(dev, &rpci, NULL, &rp);
    VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &view, W, H, 1};
    vkCreateFramebuffer(dev, &fci, NULL, &fb);
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc_t)};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
    vkCreatePipelineLayout(dev, &plci, NULL, &pl);
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkDeviceMemory rmem;
    if (vkCreateBuffer(dev, &bci, NULL, &rbuf)) { check(0, "setup", "buffer"); goto out; }
    vkGetBufferMemoryRequirements(dev, rbuf, &mr);
    t = find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo rai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
    if (t == UINT32_MAX || vkAllocateMemory(dev, &rai, NULL, &rmem) || vkBindBufferMemory(dev, rbuf, rmem, 0) ||
        vkMapMemory(dev, rmem, 0, VK_WHOLE_SIZE, 0, (void **)&pixels)) {
        check(0, "setup", "readback memory");
        goto out;
    }
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (vkCreateCommandPool(dev, &cpci, NULL, &cpool)) { check(0, "setup", "command pool"); goto out; }
    cai.commandPool = cpool;
    if (vkAllocateCommandBuffers(dev, &cai, &cmd)) { check(0, "setup", "command buffer"); goto out; }
    st[0] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT,
                                              shader(spv_vert, sizeof(spv_vert)), "main", NULL};
    st[1] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
                                              shader(spv_frag, sizeof(spv_frag)), "main", NULL};

    const VkBlendOp ADD = VK_BLEND_OP_ADD;
    if (fallbacks) {
        /* left to the approximation: made and drawn once each; the pixels are not checked */
        VkDescriptorSetLayoutBinding lb = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &lb};
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        vkCreateDescriptorSetLayout(dev, &dl, NULL, &dsl);
        VkPipelineLayoutCreateInfo splci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
        VkPipelineLayout spl = VK_NULL_HANDLE;
        vkCreatePipelineLayout(dev, &splci, NULL, &spl);
        VkPipelineShaderStageCreateInfo sst[2] = {st[0], st[1]};
        sst[1].module = shader(spv_store, sizeof(spv_store));
        popts a2c = {0}, sto = {0};
        a2c.a2c = 1;
        sto.layout = spl;
        sto.stages = sst;
        VkPipeline f_src = make(VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD);
        VkPipeline f_cross = make(VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ZERO, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_ALPHA, ADD);
        VkPipeline f_a2c = make_ex(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD, &a2c);
        VkPipeline f_store = have.fragmentStoresAndAtomics && spl
                                 ? make_ex(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD, &sto)
                                 : VK_NULL_HANDLE;
        check(f_src && f_cross && f_a2c, "fallbacks: pipelines made", NULL);
        check(f_store != VK_NULL_HANDLE, "fallbacks: a fragment shader with a storage write: pipeline made", NULL);
        draw_t d[] = {{f_src, {{0.1f, 0.2f, 0.3f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, LEFT}},
                      {f_cross, {{0.1f, 0.2f, 0.3f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, RIGHT}},
                      {f_a2c, {{0.1f, 0.2f, 0.3f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, FULL}}};
        check(render(d, 3), "fallbacks: drawn", NULL);
        goto out;
    }
    VkPipeline glass = make(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD);
    VkPipeline text = make(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, ADD, VK_BLEND_FACTOR_ONE,
                           VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, ADD);
    VkPipeline aonly = make(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, ADD);
    VkPipeline sub_ = make(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_OP_SUBTRACT, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD);
    VkPipeline rsub = make(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_FACTOR_ZERO,
                           VK_BLEND_FACTOR_ONE, ADD);
    VkPipeline plain = make(VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD);
    if (!glass || !text || !aonly || !sub_ || !rsub || !plain) goto out;


    /* glass: 0.05 + D * 0.5 = (0.45, 0.35, 0.25); alpha src0.a = 1 */
    {
        draw_t d[] = {{glass, {{0.05f, 0.05f, 0.05f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, FULL}}};
        const float want[4] = {0.45f, 0.35f, 0.25f, 1.0f};
        int ok = render(d, 1) && px_is(32, 32, want, msg, sizeof(msg));
        check(ok, "glass: src0 + dst * SRC1_COLOR", msg);
    }
    /* text: s0 + D * (1 - s1): (0.3 + 0.8*0.75, 0.2 + 0.6*0.5, 0.1 + 0.4*0.25) = (0.9, 0.5, 0.2); alpha 0.5 + 1 * (1 - 1) = 0.5 */
    {
        draw_t d[] = {{text, {{0.3f, 0.2f, 0.1f, 0.5f}, {0.25f, 0.5f, 0.75f, 1.0f}, FULL}}};
        const float want[4] = {0.9f, 0.5f, 0.2f, 0.5f};
        int ok = render(d, 1) && px_is(32, 32, want, msg, sizeof(msg));
        check(ok, "text: src0 + dst * (1 - SRC1_COLOR), alpha with (1 - SRC1_ALPHA)", msg);
    }
    /* alpha only: colour = s0; alpha = 0.25 + 1 * (1 - 0.5) = 0.75 */
    {
        draw_t d[] = {{aonly, {{0.1f, 0.2f, 0.3f, 0.25f}, {0.9f, 0.9f, 0.9f, 0.5f}, FULL}}};
        const float want[4] = {0.1f, 0.2f, 0.3f, 0.75f};
        int ok = render(d, 1) && px_is(32, 32, want, msg, sizeof(msg));
        check(ok, "alpha only: dst alpha * (1 - SRC1_ALPHA)", msg);
    }
    /* subtract: s0 - D * s1 = (0.6 - 0.8*0.5, 0.5 - 0.6*0.5, 0.4 - 0.4*0.5) = (0.2, 0.2, 0.2); alpha 1 */
    {
        draw_t d[] = {{sub_, {{0.6f, 0.5f, 0.4f, 1}, {0.5f, 0.5f, 0.5f, 0}, FULL}}};
        const float want[4] = {0.2f, 0.2f, 0.2f, 1.0f};
        int ok = render(d, 1) && px_is(32, 32, want, msg, sizeof(msg));
        check(ok, "subtract: src0 - dst * SRC1_COLOR", msg);
    }
    /* reverse subtract: D * s1 - s0 = (0.8*0.5 - 0.1, 0.6*0.5 - 0.1, 0.4*0.5 - 0.1) = (0.3, 0.2, 0.1); alpha kept 1 */
    {
        draw_t d[] = {{rsub, {{0.1f, 0.1f, 0.1f, 0}, {0.5f, 0.5f, 0.5f, 0}, FULL}}};
        const float want[4] = {0.3f, 0.2f, 0.1f, 1.0f};
        int ok = render(d, 1) && px_is(32, 32, want, msg, sizeof(msg));
        check(ok, "reverse subtract: dst * SRC1_COLOR - src0", msg);
    }
    /* two draws, the pipeline bound once: left and right glass, then a plain blend over the middle band */
    {
        draw_t d[] = {{glass, {{0.05f, 0.05f, 0.05f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, LEFT}},
                      {VK_NULL_HANDLE, {{0.0f, 0.1f, 0.0f, 1}, {0.25f, 0.25f, 0.25f, 0.5f}, RIGHT}},
                      {plain, {{1, 0, 0, 0.5f}, {0, 0, 0, 0}, {-1, -0.25f, 1, 0.25f}}}};
        const float wl[4] = {0.45f, 0.35f, 0.25f, 1.0f}, wr[4] = {0.2f, 0.25f, 0.1f, 1.0f};
        /* the band: 0.5 * red + 0.5 * the glass below; alpha: plain writes src.a * 1 + 0 = 0.5 */
        const float wbl[4] = {0.725f, 0.175f, 0.125f, 0.5f};
        int ok = render(d, 3);
        char m2[256], m3[256];
        int a = ok && px_is(16, 8, wl, msg, sizeof(msg));
        int b = ok && px_is(48, 8, wr, m2, sizeof(m2));
        int c = ok && px_is(16, 32, wbl, m3, sizeof(m3));
        check(a, "two draws, one bind: first (left)", msg);
        check(b, "two draws, one bind: second (right)", m2);
        check(c, "a plain blend after them: unchanged", m3);
    }

    /* ---- alpha forms, write mask, constants, MIN/MAX */
    {
        VkPipeline ue = make(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_ALPHA, ADD);
        VkPipeline cov = make(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, ADD, VK_BLEND_FACTOR_ONE,
                              VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, ADD);
        VkPipeline ra = make(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_FACTOR_ZERO,
                             VK_BLEND_FACTOR_SRC1_ALPHA, ADD);
        popts om = {0}, oc = {0};
        om.mask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT;
        static const float k[4] = {0.5f, 0.5f, 0.5f, 0.5f};
        oc.consts = k;
        VkPipeline wm = make_ex(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD, &om);
        VkPipeline kc = make_ex(VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_SRC1_COLOR, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD,
                                &oc);
        VkPipeline mx = make(VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_OP_MAX, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO,
                             ADD);
        struct { VkPipeline p; pc_t pc; float want[4]; const char *what; } c[] = {
            /* (0.1 + 0.8*0.5, 0.1 + 0.6*0.25, 0.1 + 0.4*0.5); alpha 0.2 + 1*0.5 */
            {ue, {{0.1f, 0.1f, 0.1f, 0.2f}, {0.5f, 0.25f, 0.5f, 0.5f}, FULL}, {0.5f, 0.25f, 0.3f, 0.7f},
             "Unreal's coloured transmittance: src0 + dst * SRC1_COLOR, alpha src0.a + dst.a * SRC1_ALPHA"},
            /* s0 + dst * (1 - 0.75): (0.2 + 0.2, 0.1 + 0.15, 0 + 0.1); alpha 0.25 + 0.25 */
            {cov, {{0.2f, 0.1f, 0.0f, 0.25f}, {0, 0, 0, 0.75f}, FULL}, {0.4f, 0.25f, 0.1f, 0.5f},
             "src0 + dst * (1 - SRC1_ALPHA) in colour and alpha"},
            /* dst * 0.5 - s0: (0.3, 0.2, 0.1); alpha 0 + 1 * 0.5 */
            {ra, {{0.1f, 0.1f, 0.1f, 0}, {0, 0, 0, 0.5f}, FULL}, {0.3f, 0.2f, 0.1f, 0.5f}, "reverse subtract: dst * SRC1_ALPHA - src0"},
            /* glass in red and green only; blue and alpha keep the clear */
            {wm, {{0.05f, 0.05f, 0.05f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, FULL}, {0.45f, 0.35f, 0.4f, 1.0f}, "write mask R|G: glass"},
            /* s0 * 0.5 + dst * 0.5 = (0.1 + 0.4, 0.1 + 0.3, 0.1 + 0.2) */
            {kc, {{0.2f, 0.2f, 0.2f, 1}, {0.5f, 0.5f, 0.5f, 1}, FULL}, {0.5f, 0.4f, 0.3f, 1.0f}, "blend constants: src0 * CONSTANT + dst * SRC1_COLOR"},
            /* max(s0, dst) whatever the factors */
            {mx, {{0.9f, 0.1f, 0.5f, 1}, {0.1f, 0.1f, 0.1f, 0.1f}, FULL}, {0.9f, 0.6f, 0.5f, 1.0f}, "MAX with SRC1 factors (ignored)"},
        };
        for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
            draw_t d[] = {{c[i].p, c[i].pc}};
            int ok = c[i].p && render(d, 1) && px_is(32, 32, c[i].want, msg, sizeof(msg));
            check(ok, c[i].what, msg);
        }
    }

    /* ---- secondary command buffer */
    {
        pc_t pc = {{0.05f, 0.05f, 0.05f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, FULL};
        const float want[4] = {0.45f, 0.35f, 0.25f, 1.0f};
        int ok = render_secondary(glass, &pc) && px_is(32, 32, want, msg, sizeof(msg));
        check(ok, "glass recorded in a secondary command buffer", msg);
    }

    /* ---- dynamic rendering */
    if (have_dr) {
        popts od = {0};
        od.dynrend = 1;
        VkPipeline gdr = make_ex(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, ADD, &od);
        pc_t pc = {{0.05f, 0.05f, 0.05f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, FULL};
        const float want[4] = {0.45f, 0.35f, 0.25f, 1.0f};
        int ok = gdr && render_dynrend(gdr, &pc, view) && px_is(32, 32, want, msg, sizeof(msg));
        check(ok, "glass with dynamic rendering", msg);
    } else {
        printf("SKIP glass with dynamic rendering (not offered)\n");
    }

    /* ---- depth, stencil, queries: a colour + depth/stencil pass */
    {
        const VkFormat cand[] = {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D16_UNORM_S8_UINT};
        for (unsigned i = 0; i < 3 && !dsfmt; i++) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(pd, cand[i], &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) dsfmt = cand[i];
        }
        VkImageCreateInfo dci2 = imci;
        dci2.format = dsfmt;
        dci2.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        VkImage dimg;
        VkDeviceMemory dmem;
        VkImageView dview;
        int ok = dsfmt && !vkCreateImage(dev, &dci2, NULL, &dimg);
        if (ok) {
            vkGetImageMemoryRequirements(dev, dimg, &mr);
            VkMemoryAllocateInfo dai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, find_type(mr.memoryTypeBits, 0)};
            ok = !vkAllocateMemory(dev, &dai, NULL, &dmem) && !vkBindImageMemory(dev, dimg, dmem, 0);
        }
        if (ok) {
            VkImageViewCreateInfo dvci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, dimg, VK_IMAGE_VIEW_TYPE_2D, dsfmt, {0},
                                          {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1}};
            ok = !vkCreateImageView(dev, &dvci, NULL, &dview);
        }
        if (ok) {
            VkAttachmentDescription a2[2] = {att, {0, dsfmt, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                                   VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                                   VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
            VkAttachmentReference dref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
            VkSubpassDescription sub2 = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ref, NULL, &dref, 0, NULL};
            VkRenderPassCreateInfo rp2 = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 2, a2, 1, &sub2, 1, &dep};
            VkImageView v2[2] = {view, dview};
            VkFramebufferCreateInfo f2c = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, VK_NULL_HANDLE, 2, v2, W, H, 1};
            ok = !vkCreateRenderPass(dev, &rp2, NULL, &rp_ds) && (f2c.renderPass = rp_ds, !vkCreateFramebuffer(dev, &f2c, NULL, &fb_ds));
            VkQueryPoolCreateInfo qci2 = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_OCCLUSION, 4, 0};
            ok = ok && !vkCreateQueryPool(dev, &qci2, NULL, &qpool);
        }
        check(ok, "depth/stencil target, pass and query pool", NULL);
        if (!ok) goto out;
        const VkStencilOpState sk = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xff, 0xff, 0};
        /* depth LESS with the write on (static, or dynamic: its static value off); stencil off */
        VkPipelineDepthStencilStateCreateInfo dz = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, VK_TRUE, VK_TRUE,
                                                    VK_COMPARE_OP_LESS, VK_FALSE, VK_FALSE, sk, sk, 0, 1};
        VkPipelineDepthStencilStateCreateInfo dzd = dz;
        dzd.depthWriteEnable = VK_FALSE;
        /* stencil EQUAL 0, increment on pass (static ops KEEP: dynamic), write mask 0xff; depth test off */
        VkStencilOpState se = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_EQUAL, 0xff, 0xff, 0};
        VkPipelineDepthStencilStateCreateInfo ds_s = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE,
                                                      VK_COMPARE_OP_ALWAYS, VK_FALSE, VK_TRUE, se, se, 0, 1};
        VkPipelineDepthStencilStateCreateInfo ds_sw = ds_s;
        ds_sw.front.writeMask = ds_sw.back.writeMask = 0; /* dynamic: set 0xff at record time */
        /* probes: opaque red where depth LESS passes / where the stencil is 1 */
        VkStencilOpState s1 = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_EQUAL, 0xff, 0, 1};
        VkPipelineDepthStencilStateCreateInfo dprobe = dz;
        dprobe.depthWriteEnable = VK_FALSE;
        VkPipelineDepthStencilStateCreateInfo sprobe = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE,
                                                        VK_COMPARE_OP_ALWAYS, VK_FALSE, VK_TRUE, s1, s1, 0, 1};
        static const VkDynamicState d_dw[] = {VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE};
        static const VkDynamicState d_so[] = {VK_DYNAMIC_STATE_STENCIL_OP};
        static const VkDynamicState d_sow[] = {VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
        popts o_dz = {0}, o_dzd = {0}, o_s = {0}, o_sw = {0}, o_dp = {0}, o_sp = {0}, o_nodepth = {0};
        o_dz.ds = &dz, o_dz.rp = rp_ds;
        o_dzd.ds = &dzd, o_dzd.rp = rp_ds, o_dzd.dyn = d_dw, o_dzd.ndyn = 1;
        o_s.ds = &ds_s, o_s.rp = rp_ds, o_s.dyn = d_so, o_s.ndyn = 1;
        o_sw.ds = &ds_sw, o_sw.rp = rp_ds, o_sw.dyn = d_sow, o_sw.ndyn = 2;
        o_dp.ds = &dprobe, o_dp.rp = rp_ds, o_dp.blend_off = 1;
        o_sp.ds = &sprobe, o_sp.rp = rp_ds, o_sp.blend_off = 1;
        VkPipelineDepthStencilStateCreateInfo dnone = dprobe;
        dnone.depthTestEnable = VK_FALSE;
        o_nodepth.ds = &dnone, o_nodepth.rp = rp_ds;
        const VkBlendFactor ONE = VK_BLEND_FACTOR_ONE, ZERO = VK_BLEND_FACTOR_ZERO, S1C = VK_BLEND_FACTOR_SRC1_COLOR;
        VkPipeline g_dz = make_ex(ONE, S1C, ADD, ONE, ZERO, ADD, &o_dz);
        VkPipeline g_nod = make_ex(ONE, S1C, ADD, ONE, ZERO, ADD, &o_nodepth);
        VkPipeline p_dp = make_ex(ONE, ZERO, ADD, ONE, ZERO, ADD, &o_dp);
        VkPipeline p_sp = make_ex(ONE, ZERO, ADD, ONE, ZERO, ADD, &o_sp);
        VkPipeline g_dzd = have_eds ? make_ex(ONE, S1C, ADD, ONE, ZERO, ADD, &o_dzd) : VK_NULL_HANDLE;
        VkPipeline g_s = have_eds ? make_ex(ONE, S1C, ADD, ONE, ZERO, ADD, &o_s) : VK_NULL_HANDLE;
        VkPipeline g_sw = have_eds ? make_ex(ONE, S1C, ADD, ONE, ZERO, ADD, &o_sw) : VK_NULL_HANDLE;
        const pc_t gl = {{0.05f, 0.05f, 0.05f, 1}, {0.5f, 0.5f, 0.5f, 0.5f}, FULL};
        const pc_t red_full = {{1, 0, 0, 1}, {0, 0, 0, 0}, FULL}, red_left = {{1, 0, 0, 1}, {0, 0, 0, 0}, LEFT};
        const float wglass[4] = {0.45f, 0.35f, 0.25f, 1.0f}, wred[4] = {1, 0, 0, 1};
        /* depth: the glass blends whole and writes its depth once (a red probe at the same depth, LESS, fails) */
        {
            dsdraw_t d[] = {{g_dz, gl, 0, 0}, {p_dp, red_full, 0, 0}};
            int r1 = g_dz && p_dp && render_ds(d, 2) && px_is(32, 32, wglass, msg, sizeof(msg));
            check(r1, "depth LESS, write on (static): glass whole, depth written", msg);
        }
        if (have_eds) {
            dsdraw_t d[] = {{g_dzd, gl, 1, 0}, {p_dp, red_full, 0, 0}};
            int r1 = g_dzd && render_ds(d, 2) && px_is(32, 32, wglass, msg, sizeof(msg));
            check(r1, "depth LESS, write on set at record time: glass whole, depth written", msg);
            /* stencil EQUAL 0, increment on pass: glass whole (right), the stencil is 1 after it (left: the probe draws red) */
            dsdraw_t e1[] = {{g_s, gl, 2, 0}, {p_sp, red_left, 0, 0}};
            char m2[256];
            int r2 = g_s && render_ds(e1, 2);
            int a = r2 && px_is(48, 32, wglass, msg, sizeof(msg)), b = r2 && px_is(16, 32, wred, m2, sizeof(m2));
            check(a, "stencil op set at record time (increment, EQUAL 0): glass whole", msg);
            check(b, "stencil op set at record time: incremented once (probe EQUAL 1 draws)", m2);
            dsdraw_t e2[] = {{g_sw, gl, 2 | 4, 0}, {p_sp, red_left, 0, 0}};
            r2 = g_sw && render_ds(e2, 2);
            a = r2 && px_is(48, 32, wglass, msg, sizeof(msg)), b = r2 && px_is(16, 32, wred, m2, sizeof(m2));
            check(a, "stencil op and write mask set at record time: glass whole", msg);
            check(b, "stencil op and write mask set at record time: incremented once", m2);
        } else {
            printf("SKIP depth write / stencil op set at record time (no dynamic depth/stencil state)\n");
        }
        /* occlusion: the glass counts samples; the same glass again, behind its own depth, counts none */
        {
            dsdraw_t d[] = {{g_dz, gl, 0, 1}, {VK_NULL_HANDLE, gl, 0, 2}};
            uint64_t q[2] = {0, 0};
            int r1 = render_ds(d, 2) &&
                     vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof(q), q, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) ==
                         VK_SUCCESS;
            char m2[128];
            snprintf(m2, sizeof(m2), "visible %llu, hidden %llu", (unsigned long long)q[0], (unsigned long long)q[1]);
            check(r1 && q[0] > 0 && q[1] == 0 && px_is(32, 32, wglass, msg, sizeof(msg)), "occlusion: visible glass counts, hidden glass none",
                  m2);
            if (have_precise) {
                dsdraw_t p1[] = {{g_nod, gl, 0, 1 | 0x100}};
                q[0] = 0;
                if (render_ds(p1, 1) &&
                    vkGetQueryPoolResults(dev, qpool, 0, 1, sizeof(uint64_t), q, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) ==
                        VK_SUCCESS)
                    printf("INFO precise occlusion: %llu samples for %d pixels (a draw split in two passes counts twice)\n",
                           (unsigned long long)q[0], W * H);
            }
        }
    }
out:
    /* the server counts the split pipelines and draws at vkDestroyDevice */
    if (dev) {
        vkQueueWaitIdle(queue);
        vkDestroyDevice(dev, NULL);
    }
    if (inst) vkDestroyInstance(inst, NULL);
    if (failures) printf("%d of %d checks failed\n", failures, checks);
    else printf("all %d checks passed\n", checks);
    return failures ? 1 : 0;
}
