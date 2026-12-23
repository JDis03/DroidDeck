/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * crash_contain_check: a driver crash inside pipeline compilation fails that call, not the
 * session (server_guard.c; ULTRAKILL's SIGSEGV 0x40 in vkCreateGraphicsPipelines took it down).
 * Needs a server started with VKBRIDGE_TEST_CRASH_PIPELINE=1, which faults on purpose (a write to
 * 0x40) inside the guarded call when a stage carries the marker specialization constant. Checks:
 *   device A: marked graphics + compute pipelines fail with VK_ERROR_INITIALIZATION_FAILED and
 *             null handles; the connection lives; a normal pipeline still draws (two strikes);
 *             the third crash poisons A: a normal pipeline then gets VK_ERROR_DEVICE_LOST;
 *             --unbound (the server's replay, a player log): a draw with no pipeline bound, a bind of
 *             VK_NULL_HANDLE and its draw, a dispatch with no pipeline: left out, nothing drawn
 *   device B: (new) compute dispatch and draw correct
 * Three contained crashes per run: the server's process ceiling (64) allows twenty-one runs per server.
 *
 *   cc -O2 -Wall -Ithird_party/Vulkan-Headers-1.4.341/include -Icommon -Icommon/gen -Itests \
 *      -o host/out/crash_contain_check tests/crash_contain_check.c -ldl
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "smoke_spv.h"
#include "icbdyn_spv.h"

#define TEST_CRASH_SPEC_ID 0x7E57C0DEu /* server_guard.c */
#define W 64
#define H 32

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkPhysicalDeviceMemoryProperties mp;
static uint32_t qfam;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static int failures, checks;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties);
I(vkGetPhysicalDeviceProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr); I(vkDestroyInstance);
I(vkDestroyDevice); I(vkDeviceWaitIdle); I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers);
I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkQueueSubmit); I(vkCreateFence); I(vkWaitForFences); I(vkCreateBuffer);
I(vkGetBufferMemoryRequirements); I(vkAllocateMemory); I(vkBindBufferMemory); I(vkMapMemory); I(vkInvalidateMappedMemoryRanges);
I(vkCreateShaderModule); I(vkDestroyShaderModule); I(vkDestroyPipeline); I(vkCreateDescriptorSetLayout); I(vkCreatePipelineLayout); I(vkCreateComputePipelines);
I(vkCreateGraphicsPipelines); I(vkCreateDescriptorPool); I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets);
I(vkCmdBindPipeline); I(vkCmdBindDescriptorSets); I(vkCmdPushConstants); I(vkCmdDispatch); I(vkCmdPipelineBarrier);
I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkBindImageMemory); I(vkCreateImageView); I(vkCreateRenderPass);
I(vkCreateFramebuffer); I(vkCmdBeginRenderPass); I(vkCmdEndRenderPass); I(vkCmdDraw); I(vkCmdSetViewport); I(vkCmdSetScissor);
I(vkCmdCopyImageToBuffer); I(vkGetFenceStatus);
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

static int open_device(void)
{
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return 0;
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkDestroyDevice); G(vkDeviceWaitIdle); G(vkGetDeviceQueue); G(vkCreateCommandPool); G(vkAllocateCommandBuffers);
    G(vkBeginCommandBuffer); G(vkEndCommandBuffer); G(vkQueueSubmit); G(vkCreateFence); G(vkWaitForFences); G(vkCreateBuffer);
    G(vkGetBufferMemoryRequirements); G(vkAllocateMemory); G(vkBindBufferMemory); G(vkMapMemory); G(vkInvalidateMappedMemoryRanges);
    G(vkCreateShaderModule); G(vkDestroyShaderModule); G(vkDestroyPipeline); G(vkCreateDescriptorSetLayout); G(vkCreatePipelineLayout); G(vkCreateComputePipelines);
    G(vkCreateGraphicsPipelines); G(vkCreateDescriptorPool); G(vkAllocateDescriptorSets); G(vkUpdateDescriptorSets);
    G(vkCmdBindPipeline); G(vkCmdBindDescriptorSets); G(vkCmdPushConstants); G(vkCmdDispatch); G(vkCmdPipelineBarrier);
    G(vkCreateImage); G(vkGetImageMemoryRequirements); G(vkBindImageMemory); G(vkCreateImageView); G(vkCreateRenderPass);
    G(vkCreateFramebuffer); G(vkCmdBeginRenderPass); G(vkCmdEndRenderPass); G(vkCmdDraw); G(vkCmdSetViewport); G(vkCmdSetScissor);
    G(vkCmdCopyImageToBuffer); G(vkGetFenceStatus);
#undef G
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    return vkCreateCommandPool(dev, &pci, NULL, &pool) == VK_SUCCESS;
}

static int make_buffer(VkBuffer *b, void **ptr, VkDeviceMemory *mem, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    if (vkCreateBuffer(dev, &ci, NULL, b)) return 0;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, *b, &r);
    uint32_t t = find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    return t != UINT32_MAX && !vkAllocateMemory(dev, &ai, NULL, mem) && !vkBindBufferMemory(dev, *b, *mem, 0) &&
           !vkMapMemory(dev, *mem, 0, VK_WHOLE_SIZE, 0, ptr);
}

static void read_back(VkDeviceMemory mem)
{
    VkMappedMemoryRange r = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, mem, 0, VK_WHOLE_SIZE};
    vkInvalidateMappedMemoryRanges(dev, 1, &r);
}

static VkCommandBuffer begin(void)
{
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &ai, &cb);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

static int submit(VkCommandBuffer cb)
{
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    if (vkEndCommandBuffer(cb)) return 0;
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f;
    vkCreateFence(dev, &fci, NULL, &f);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    return !vkQueueSubmit(queue, 1, &si, f) && !vkWaitForFences(dev, 1, &f, VK_TRUE, 10000000000ull);
}

static VkResult last_module_r; /* the last failed module create's result (a refused or device-lost module fails its pipeline with it) */
static VkShaderModule shader(const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule m = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(dev, &ci, NULL, &m);
    if (r != VK_SUCCESS || !m) last_module_r = r != VK_SUCCESS ? r : VK_ERROR_INITIALIZATION_FAILED;
    return m;
}

/* The marker: a specialization constant ID no shader uses (legal, ignored by drivers). */
static const VkSpecializationMapEntry marker_entry = {TEST_CRASH_SPEC_ID, 0, 4};
static const uint32_t marker_value = 1;
static const VkSpecializationInfo marker = {1, &marker_entry, 4, &marker_value};
/* The same marker with another value: to the server's stuck list, another pipeline (--standin2) */
static const uint32_t marker_value2 = 2;
static const VkSpecializationInfo marker2 = {1, &marker_entry, 4, &marker_value2};

/* ------------------------------------------------------------------ compute */

static VkDescriptorSetLayout c_dsl;
static VkPipelineLayout c_pl;

static VkResult compute_pipeline(int marked, VkPipeline *pipe)
{
    if (!c_pl) {
        VkDescriptorSetLayoutBinding binds[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                                 {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, binds};
        vkCreateDescriptorSetLayout(dev, &lci, NULL, &c_dsl);
        VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
        VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &c_dsl, 1, &pcr};
        vkCreatePipelineLayout(dev, &plci, NULL, &c_pl);
    }
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                                                 shader(spv_smoke_comp, sizeof(spv_smoke_comp)), "main", marked ? &marker : NULL};
    ci.layout = c_pl;
    *pipe = (VkPipeline)(uintptr_t)0xBAD;
    if (!ci.stage.module) { /* a refused module: as above */
        *pipe = VK_NULL_HANDLE;
        return last_module_r;
    }
    return vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, pipe);
}

/* 1: the dispatch wrote what the test shader writes; 2: it ran (submitted, no fault) and wrote nothing (a stand-in);
 * 0: no submission */
static int dispatch_res(VkPipeline pipe)
{
    const uint32_t n = 1024;
    VkBuffer in, out;
    VkDeviceMemory min, mout;
    uint32_t *pin, *pout;
    if (!make_buffer(&in, (void **)&pin, &min, n * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !make_buffer(&out, (void **)&pout, &mout, n * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
        return 0;
    for (uint32_t i = 0; i < n; i++) pin[i] = i, pout[i] = 0xCDCDCDCDu;
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    vkCreateDescriptorPool(dev, &dpci, NULL, &dp);
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &c_dsl};
    VkDescriptorSet set;
    vkAllocateDescriptorSets(dev, &dsai, &set);
    VkDescriptorBufferInfo bi[2] = {{in, 0, VK_WHOLE_SIZE}, {out, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    VkCommandBuffer cb = begin();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c_pl, 0, 1, &set, 0, NULL);
    uint32_t pc[2] = {5, 11};
    vkCmdPushConstants(cb, c_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
    vkCmdDispatch(cb, n / 64, 1, 1);
    if (!submit(cb)) return 0;
    read_back(mout);
    uint32_t right = 0, untouched = 0;
    for (uint32_t i = 0; i < n; i++) right += pout[i] == i * 5 + 11, untouched += pout[i] == 0xCDCDCDCDu;
    return right == n ? 1 : untouched == n ? 2 : 0;
}

static int dispatch_ok(VkPipeline pipe) { return dispatch_res(pipe) == 1; }

/* ------------------------------------------------------------------ graphics */

static VkRenderPass g_rp;
static VkPipelineLayout g_pl;

/* --pair: the vertex shader's SPIR-V with another generator word (header word 2): another module and code hash, the same
 * program (a game pairing one fragment shader with many vertex shaders) */
static int alt_vs;
static uint32_t alt_vs_code[sizeof(spv_smoke_vert) / 4];

static VkResult graphics_pipeline(int marked, VkPipeline *pipe)
{
    if (!g_pl) {
        VkAttachmentDescription att = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                       VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
        VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ref, NULL, NULL, 0, NULL};
        /* The copy after the pass reads what it stored (see smoke.c's draw check). */
        VkSubpassDependency dep = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0};
        VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &sub, 1, &dep};
        vkCreateRenderPass(dev, &rpci, NULL, &g_rp);
        VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
        vkCreatePipelineLayout(dev, &plci, NULL, &g_pl);
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT,
         alt_vs ? (memcpy(alt_vs_code, spv_smoke_vert, sizeof(alt_vs_code)), alt_vs_code[2] ^= 1u, shader(alt_vs_code, sizeof(alt_vs_code)))
                : shader(spv_smoke_vert, sizeof(spv_smoke_vert)),
         "main", marked ? &marker : NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, shader(spv_smoke_frag, sizeof(spv_smoke_frag)),
         "main", marked == 2 ? &marker : marked == 3 ? &marker2 : NULL}};
    if (marked >= 2) st[0].pSpecializationInfo = NULL; /* 2, 3: the fragment stage carries the marker */
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0}};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, st, &vi, &ia, NULL, &vp, &rs, &ms, NULL, &cbs, &ds,
                                       g_pl, g_rp, 0, VK_NULL_HANDLE, -1};
    *pipe = (VkPipeline)(uintptr_t)0xBAD;
    /* a refused module (the server's stuck list) fails the pipeline as an app would; a pipeline with a null module is invalid
     * usage (RADV built one anyway and drew nothing: stuck_retry_test step 5 read it as 'standin') */
    if (!st[0].module || !st[1].module) {
        *pipe = VK_NULL_HANDLE;
        return last_module_r; /* e.g. -4 on a poisoned device, as the pipeline call would answer */
    }
    VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, pipe);
    /* CC_DESTROY_MODULES=1: the modules go right after the create returns, as DXVK and vkd3d-proton do (host/compthread_test.sh) */
    const char *dm = getenv("CC_DESTROY_MODULES");
    if (dm && *dm == '1') {
        vkDestroyShaderModule(dev, st[0].module, NULL);
        vkDestroyShaderModule(dev, st[1].module, NULL);
    }
    return r;
}

/* how: 0 binds pipe; 1 binds nothing (No Man's Sky after its pipelines failed, a player log); 2 binds VK_NULL_HANDLE.
 * Returns 1 when the left half is magenta and the right half black; 2 when the whole image is the
 * clear's black (the draw left out); 0 otherwise. */
static int draw_as(VkPipeline pipe, int how);
static int draw_ok(VkPipeline pipe) { return draw_as(pipe, 0) == 1; }

static int draw_as(VkPipeline pipe, int how)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {W, H, 1}, 1, 1,
                             VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                             VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ici, NULL, &img)) return 0;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(dev, img, &r);
    uint32_t t = find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) t = find_type(r.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    VkDeviceMemory im;
    if (vkAllocateMemory(dev, &ai, NULL, &im) || vkBindImageMemory(dev, img, im, 0)) return 0;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {0},
                                 {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    vkCreateImageView(dev, &vci, NULL, &view);
    VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, g_rp, 1, &view, W, H, 1};
    VkFramebuffer fb;
    vkCreateFramebuffer(dev, &fci, NULL, &fb);
    VkBuffer rb;
    VkDeviceMemory rm;
    uint32_t *p;
    if (!make_buffer(&rb, (void **)&p, &rm, W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return 0;
    VkCommandBuffer cb = begin();
    VkClearValue clear = {.color = {.float32 = {0, 0, 0, 1}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, g_rp, fb, {{0, 0}, {W, H}}, 1, &clear};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    if (how != 1) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, how == 2 ? VK_NULL_HANDLE : pipe);
    VkViewport v = {0, 0, (float)W, (float)H, 0, 1};
    VkRect2D sc = {{0, 0}, {W / 2, H}};
    vkCmdSetViewport(cb, 0, 1, &v);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float color[4] = {1.0f, 0.0f, 1.0f, 1.0f};
    vkCmdPushConstants(cb, g_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, color);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    VkImageMemoryBarrier done = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                 VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &done);
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &c);
    if (!submit(cb)) return 0;
    read_back(rm);
    int drawn = 1, clear_only = 1;
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            if (p[y * W + x] != (x < W / 2 ? 0xFFFF00FFu : 0xFF000000u)) drawn = 0; /* RGBA: magenta left, black right */
            if (p[y * W + x] != 0xFF000000u) clear_only = 0;
        }
    return drawn ? 1 : clear_only ? 2 : 0;
}

/* A dispatch with no compute pipeline bound: the submit completes (the dispatch left out). */
static int dispatch_unbound(void)
{
    VkCommandBuffer cb = begin();
    vkCmdDispatch(cb, 1, 1, 1);
    return submit(cb);
}

/* ------------------------------------------------------------------ */

static void expect_contained(VkResult r, VkPipeline pipe, const char *what)
{
    char d[160];
    snprintf(d, sizeof(d), "result %d, handle %llx (want %d, 0)%s", r, (unsigned long long)(uintptr_t)pipe, VK_ERROR_INITIALIZATION_FAILED,
             r == VK_ERROR_DEVICE_LOST ? " - connection lost or device poisoned too early" :
             r == VK_SUCCESS ? " - server not started with VKBRIDGE_TEST_CRASH_PIPELINE=1?" : "");
    check(r == VK_ERROR_INITIALIZATION_FAILED && pipe == VK_NULL_HANDLE, what, d);
}

static int alive(void)
{
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
    VkFence f;
    return vkCreateFence(dev, &fci, NULL, &f) == VK_SUCCESS && vkGetFenceStatus(dev, f) == VK_SUCCESS;
}

#include <time.h>
static double secs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* --spin: the server runs with VKBRIDGE_TEST_CRASH_PIPELINE=spin and a short
 * VKBRIDGE_COMPILE_TIMEOUT_S: marked pipelines spin in the guarded call (the Mali-G925's compiler
 * did, for ever) and the compile watchdog interrupts them. */
static int spin_mode(int fc2)
{
    VkPipeline pipe;
    char d[96];
    double t0, el;
    VkResult r;
    if (fc2) {
        /* spinfc2: the compile spins until float_controls2 is stripped (the first fallback that applies) */
        r = graphics_pipeline(1, &pipe);
        check(r == VK_SUCCESS && pipe && draw_ok(pipe), "spinfc2: a never-ending compile is rebuilt with float_controls2 stripped and draws",
              r ? "creation failed" : "");
        t0 = secs();
        r = graphics_pipeline(1, &pipe);
        el = secs() - t0;
        snprintf(d, sizeof(d), "%.2f s", el);
        check(r == VK_SUCCESS && el < 1.0 && draw_ok(pipe), "spinfc2: ... asked again: the remembered fallback at once", d);
        r = compute_pipeline(1, &pipe);
        check(r == VK_SUCCESS && pipe && dispatch_ok(pipe), "spinfc2: a never-ending compute compile is rebuilt and dispatches", r ? "creation failed" : "");
    } else {
        t0 = secs();
        r = graphics_pipeline(1, &pipe);
        el = secs() - t0;
        snprintf(d, sizeof(d), "%.1f s", el);
        expect_contained(r, pipe, "spin: a never-ending vertex compile with no fallback that helps fails");
        check(el < 60, "spin: ... within the timeouts", d);
        check(alive(), "spin: connection alive after the interrupted compiles", "");
        r = graphics_pipeline(0, &pipe);
        check(r == VK_SUCCESS && draw_ok(pipe), "spin: normal pipeline draws afterwards", r ? "creation failed" : "");
        t0 = secs();
        r = graphics_pipeline(1, &pipe);
        el = secs() - t0;
        snprintf(d, sizeof(d), "%.2f s", el);
        expect_contained(r, pipe, "spin: the same pipeline again fails");
        check(el < 1.0, "spin: ... at once (remembered)", d);
        r = graphics_pipeline(2, &pipe);
        check(r == VK_SUCCESS && pipe != VK_NULL_HANDLE, "spin: a never-ending fragment compile gets the stand-in fragment shader", r ? "creation failed" : "");
        r = compute_pipeline(1, &pipe);
        expect_contained(r, pipe, "spin: a never-ending compute compile is interrupted");
        r = compute_pipeline(0, &pipe);
        check(r == VK_SUCCESS && dispatch_ok(pipe), "spin: no poisoning: compute still dispatches", r ? "creation failed" : "");
    }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    printf("%s: %d of %d checks passed\n", failures ? "FAILED" : "OK", checks - failures, checks);
    return failures ? 1 : 0;
}

/* --slow: the server runs with VKBRIDGE_TEST_CRASH_PIPELINE=slow: the marked compute pipeline takes
 * a few seconds; asked for twice, each outcome on a "RESULT" line (compile_watchdog_test.sh judges
 * them run by run: interrupted, then tried again with a longer limit, then built with it). */
static int slow_mode(void)
{
    for (int i = 0; i < 2; i++) {
        VkPipeline pipe = VK_NULL_HANDLE;
        double t0 = secs();
        VkResult r = compute_pipeline(1, &pipe);
        printf("RESULT %d %s %.1f s\n", i, r == VK_SUCCESS && pipe && dispatch_ok(pipe) ? "built" : "failed", secs() - t0);
    }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return 0;
}

/* A dispatch of pipe on fresh buffers: 1 when every element is i*5+11, 2 when the output kept its fill (the dispatch left
 * out: a stand-in still compiling), 0 otherwise. */
static int dispatch_state(VkPipeline pipe)
{
    const uint32_t n = 1024;
    VkBuffer in, out;
    VkDeviceMemory min, mout;
    uint32_t *pin, *pout;
    if (!make_buffer(&in, (void **)&pin, &min, n * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !make_buffer(&out, (void **)&pout, &mout, n * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))
        return 0;
    for (uint32_t i = 0; i < n; i++) pin[i] = i, pout[i] = 0xdeadbeefu;
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    vkCreateDescriptorPool(dev, &dpci, NULL, &dp);
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &c_dsl};
    VkDescriptorSet set;
    vkAllocateDescriptorSets(dev, &dsai, &set);
    VkDescriptorBufferInfo bi[2] = {{in, 0, VK_WHOLE_SIZE}, {out, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    VkCommandBuffer cb = begin();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c_pl, 0, 1, &set, 0, NULL);
    uint32_t pc[2] = {5, 11};
    vkCmdPushConstants(cb, c_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
    vkCmdDispatch(cb, n / 64, 1, 1);
    if (!submit(cb)) return 0;
    read_back(mout);
    int all_ok = 1, all_fill = 1;
    for (uint32_t i = 0; i < n; i++) {
        all_ok &= pout[i] == i * 5 + 11;
        all_fill &= pout[i] == 0xdeadbeefu;
    }
    return all_ok ? 1 : all_fill ? 2 : 0;
}

static const char *const dstate[3] = {"wrong", "ran", "dropped"};

/* --late: the server runs with VKBRIDGE_LATE_COMPILE=1 and a marked stage that compiles slowly (=slow) or never (=spin):
 * a marked compute and a marked graphics pipeline, each created once, used at once and again after CC_LATE_USE_S seconds,
 * plus an unmarked compute pipeline. RESULT lines: create (ok/failed + seconds), each use (ran/dropped/wrong for the
 * dispatch; real/dropped/standin/wrong for the draw). host/latecompile_test.sh judges them. */
static int late_mode(void)
{
    const char *u = getenv("CC_LATE_USE_S");
    double use2 = u && *u ? atof(u) : 6.0;
    VkPipeline cp = VK_NULL_HANDLE, gp = VK_NULL_HANDLE, plain = VK_NULL_HANDLE;
    double t0 = secs();
    VkResult r = compute_pipeline(1, &cp);
    printf("RESULT compute-create %s %.1f s\n", r == VK_SUCCESS && cp ? "ok" : "failed", secs() - t0);
    if (r == VK_SUCCESS && cp) printf("RESULT compute-use1 %s %.1f s\n", dstate[dispatch_state(cp)], secs() - t0);
    double t1 = secs();
    r = graphics_pipeline(2, &gp);
    printf("RESULT graphics-create %s %.1f s\n", r == VK_SUCCESS && gp ? "ok" : "failed", secs() - t1);
    static const char *const gstate[3] = {"wrong", "real", "dropped"};
    if (r == VK_SUCCESS && gp) printf("RESULT graphics-use1 %s %.1f s\n", gstate[draw_as(gp, 0)], secs() - t1);
    double t2 = secs();
    r = compute_pipeline(0, &plain);
    printf("RESULT plain-create %s %.1f s\n", r == VK_SUCCESS && plain ? "ok" : "failed", secs() - t2);
    if (r == VK_SUCCESS && plain) printf("RESULT plain-use %s\n", dstate[dispatch_state(plain)]);
    while (secs() - t1 < use2) {
        struct timespec ts = {0, 100000000};
        nanosleep(&ts, NULL);
    }
    if (cp) printf("RESULT compute-use2 %s %.1f s\n", dstate[dispatch_state(cp)], secs() - t0);
    if (gp) printf("RESULT graphics-use2 %s %.1f s\n", gstate[draw_as(gp, 0)], secs() - t1);
    if (cp) vkDestroyPipeline(dev, cp, NULL);
    if (gp) vkDestroyPipeline(dev, gp, NULL);
    if (plain) vkDestroyPipeline(dev, plain, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return 0;
}

/* --pclate: ONE marked compute pipeline (the server's slow compile, cut at its limit: the create fails at the limit and the driver
 * keeps compiling on the runner), then CC_PCLATE_S seconds (default 9) with the device alive before it is destroyed: the compile
 * ends in that time, after the server's pipeline-cache saver has been through (host/pclate_test.sh). RESULT line: the create. */
static int pclate_mode(void)
{
    const char *u = getenv("CC_PCLATE_S");
    double wait = u && *u ? atof(u) : 9.0;
    VkPipeline cp = VK_NULL_HANDLE;
    double t0 = secs();
    VkResult r = compute_pipeline(1, &cp);
    printf("RESULT compute-create %s %.1f s\n", r == VK_SUCCESS && cp ? "ok" : "failed", secs() - t0);
    while (secs() - t0 < wait) {
        struct timespec ts = {0, 100000000};
        nanosleep(&ts, NULL);
    }
    if (cp && r == VK_SUCCESS) vkDestroyPipeline(dev, cp, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return 0;
}

/* --late-exit: a marked compute pipeline (the server spins it, late compile on) comes back as a stand-in; the device is
 * destroyed right away, while that compile is still in the driver. RESULT lines: the create, and how long vkDestroyDevice
 * took (host/latecompile_test.sh: no longer than the watchdog's own bound for an interrupted compile). */
static int late_exit_mode(void)
{
    VkPipeline cp = VK_NULL_HANDLE;
    double t0 = secs();
    VkResult r = compute_pipeline(1, &cp);
    printf("RESULT exit-create %s %.1f s\n", r == VK_SUCCESS && cp ? "ok" : "failed", secs() - t0);
    if (cp) vkDestroyPipeline(dev, cp, NULL);
    double t1 = secs();
    vkDestroyDevice(dev, NULL);
    printf("RESULT exit-destroy done %.1f s\n", secs() - t1);
    vkDestroyInstance(inst, NULL);
    return 0;
}

/* --again: the marked vertex pipeline asked for twice, each outcome on a "RESULT" line; with the
 * server's VKBRIDGE_TEST_CRASH_PIPELINE=spin it hangs (and goes in stuck-pipelines), without it
 * the driver builds it (compile_watchdog_test.sh: a later run asks the driver again, once) */
static int again_mode(void)
{
    for (int i = 0; i < 2; i++) {
        VkPipeline pipe = VK_NULL_HANDLE;
        double t0 = secs();
        VkResult r = graphics_pipeline(1, &pipe);
        printf("RESULT %d %s %.1f s\n", i, r == VK_SUCCESS && pipe && draw_ok(pipe) ? "built" : "failed", secs() - t0);
    }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return 0;
}

/* --standin: the pipeline whose fragment stage is marked, asked for twice, each outcome on a "RESULT"
 * line: real (the program's own fragment shader drew), standin (the bridge's constant colour drew) or
 * failed (stuck_retry_test.sh judges them run by run: a compile the watchdog cut off that would have
 * finished gets the real pipeline back in a later run). --standin2: a second such pipeline too. */
/* --familye (host/familye_test.sh): a contained compute crash under vkd3d-proton (CRASH_CHECK_ENGINE=vkd3d) gets the
 * guard's empty compute stand-in: VK_SUCCESS, a pipeline whose dispatch runs and writes nothing; twice (Mega Man Star
 * Force, GitHub #78: two compute shaders crash the driver every launch), and the device is NOT poisoned: a normal
 * compute pipeline after them builds and computes right. Any other engine: both fail as before. */
static int familye_mode(int vkd3d)
{
    VkPipeline p1 = VK_NULL_HANDLE, p2 = VK_NULL_HANDLE, p3 = VK_NULL_HANDLE;
    VkResult r1 = compute_pipeline(1, &p1), r2 = compute_pipeline(1, &p2);
    char d[160];
    const char *expect = getenv("CRASH_CHECK_EXPECT"); /* "built": a later run builds them (family E step 2: without optimisation) */
    if (vkd3d && expect && !strcmp(expect, "built")) {
        int k1 = r1 == VK_SUCCESS && p1 ? dispatch_res(p1) : -1, k2 = r2 == VK_SUCCESS && p2 ? dispatch_res(p2) : -1;
        snprintf(d, sizeof(d), "results %d %d, dispatch %d %d (want 0 0, 1 1: built, computes right)", r1, r2, k1, k2);
        check(r1 == VK_SUCCESS && r2 == VK_SUCCESS && k1 == 1 && k2 == 1, "E1 built: the crashing pipelines are built in this later run", d);
    } else if (vkd3d) {
        int k1 = r1 == VK_SUCCESS && p1 ? dispatch_res(p1) : -1, k2 = r2 == VK_SUCCESS && p2 ? dispatch_res(p2) : -1;
        snprintf(d, sizeof(d), "results %d %d, dispatch %d %d (want 0 0, 2 2: ran, wrote nothing)", r1, r2, k1, k2);
        check(r1 == VK_SUCCESS && r2 == VK_SUCCESS && k1 == 2 && k2 == 2, "E1 vkd3d: two crashing compute pipelines get the empty stand-in", d);
    } else {
        expect_contained(r1, p1, "E1 other engine: the first crashing compute pipeline fails as before");
        expect_contained(r2, p2, "E1 other engine: the second fails as before");
    }
    VkResult r3 = compute_pipeline(0, &p3);
    int k3 = r3 == VK_SUCCESS ? dispatch_res(p3) : -1;
    snprintf(d, sizeof(d), "result %d, dispatch %d (want 0, 1)", r3, k3);
    check(r3 == VK_SUCCESS && k3 == 1 && alive(), "E2 not poisoned: a normal compute pipeline after two contained crashes computes right", d);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "OK", checks, failures);
    return failures ? 1 : 0;
}

/* --standpool (host/standpool_test.sh): thread A asks for the marked compute pipeline (a server with
 * VKBRIDGE_TEST_CRASH_PIPELINE=spin interrupts it; =1 contains its crash), thread B for a normal one 0.2 s later; each
 * must come back within STANDPOOL_WAIT_S (8). A stand-in's driver compile that waits behind an interrupted compile
 * (VKBRIDGE_TEST_STANDIN_BLOCK=1, the G720 tablet's freeze) hung A, and with VKBRIDGE_COMPILE_THREADS=1 B waited at the compile
 * gate behind A's slot. Then C, a normal compute pipeline from the main thread (a slot A never gave back blocks it).
 * RESULT lines: "RESULT <A|B|C> returned <VkResult> dispatch <n> <s>" (n as dispatch_res) or "RESULT <X> hung". A hung B
 * ends the program at once; a hung A after C (exit 3; the hung thread stays in the server). */
#include <pthread.h>
#include <unistd.h>
typedef struct sp_job {
    int marked;
    double delay;
    VkPipeline pipe;
    VkResult r;
    volatile int done;
    double el;
} sp_job;

static void *sp_main(void *arg)
{
    sp_job *j = arg;
    if (j->delay > 0) usleep((useconds_t)(j->delay * 1e6));
    double t0 = secs();
    j->r = compute_pipeline(j->marked, &j->pipe);
    j->el = secs() - t0;
    __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static int sp_wait(sp_job *j, const char *name, double t0, double wait)
{
    while (!__atomic_load_n(&j->done, __ATOMIC_ACQUIRE) && secs() - t0 < wait) usleep(20000);
    if (!__atomic_load_n(&j->done, __ATOMIC_ACQUIRE)) {
        printf("RESULT %s hung (no return after %.1f s)\n", name, secs() - t0);
        fflush(stdout);
        return 0;
    }
    return 1;
}

static int standpool_mode(void)
{
    const char *w = getenv("STANDPOOL_WAIT_S");
    double wait = w && *w ? atof(w) : 8.0;
    VkPipeline p0 = VK_NULL_HANDLE;
    VkResult r0 = compute_pipeline(0, &p0); /* the layout first (compute_pipeline makes it once), and the device's first compile */
    printf("RESULT warm %s\n", r0 == VK_SUCCESS ? "ok" : "failed");
    usleep(1000000); /* the device's stand-in pool fills in the background meanwhile */
    sp_job a = {1, 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN, 0, 0}, b = {0, 0.2, VK_NULL_HANDLE, VK_ERROR_UNKNOWN, 0, 0},
           c = {0, 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN, 0, 0};
    pthread_t ta, tb, tc;
    double t0 = secs();
    pthread_create(&ta, NULL, sp_main, &a);
    pthread_create(&tb, NULL, sp_main, &b);
    int okb = sp_wait(&b, "B", t0, wait), oka = sp_wait(&a, "A", t0, wait);
    if (oka) printf("RESULT A returned %d dispatch %d %.1f s\n", a.r, a.r == VK_SUCCESS && a.pipe ? dispatch_res(a.pipe) : -1, a.el);
    if (okb) printf("RESULT B returned %d dispatch %d %.1f s\n", b.r, b.r == VK_SUCCESS && b.pipe ? dispatch_res(b.pipe) : -1, b.el);
    fflush(stdout);
    if (!okb) _exit(3);
    pthread_create(&tc, NULL, sp_main, &c); /* also when A hung: a slot A kept blocks C */
    if (!sp_wait(&c, "C", secs(), wait)) _exit(3);
    printf("RESULT C returned %d dispatch %d %.1f s\n", c.r, c.r == VK_SUCCESS && c.pipe ? dispatch_res(c.pipe) : -1, c.el);
    fflush(stdout);
    if (!oka) _exit(3);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
    pthread_join(tc, NULL);
    if (a.r == VK_SUCCESS && a.pipe) vkDestroyPipeline(dev, a.pipe, NULL); /* the stand-in is the program's: it destroys it */
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    printf("RESULT end\n");
    return 0;
}

static int standin_mode(int second)
{
    for (int i = 0; i < 2; i++) {
        for (int k = 2; k <= 2 + second; k++) {
            VkPipeline pipe = VK_NULL_HANDLE;
            double t0 = secs();
            VkResult r = graphics_pipeline(k, &pipe);
            double el = secs() - t0;
            printf("RESULT %d %s %.1f s\n", i, r != VK_SUCCESS || !pipe ? "failed" : draw_ok(pipe) ? "real" : "standin", el);
        }
    }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return 0;
}

/* --pair: 0 the pipeline whose fragment stage is marked (a server with VKBRIDGE_TEST_CRASH_PIPELINE=1 or =worker faults on
 * it), 1 its fragment shader unmarked with ANOTHER vertex shader (a player log's shape: the fragment shader that crashed the
 * driver, paired anew), 2 both shaders as in 0, unmarked (the same stages: not the shape); RESULT lines as --standin */
static int pair_mode(void)
{
    static const int mk[3] = {2, 0, 0}, alt[3] = {0, 1, 0};
    for (int i = 0; i < 3; i++) {
        VkPipeline pipe = VK_NULL_HANDLE;
        double t0 = secs();
        alt_vs = alt[i];
        VkResult r = graphics_pipeline(mk[i], &pipe);
        alt_vs = 0;
        printf("RESULT %d %s %.1f s\n", i, r != VK_SUCCESS || !pipe ? "failed" : draw_ok(pipe) ? "real" : "standin", secs() - t0);
        fflush(stdout);
    }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return 0;
}

/* --many N: N plain graphics pipelines, each destroyed after it is made; "MANY <n> <mean ms>" (the compile runners' cost per
 * create: run against a server with VKBRIDGE_COMPILE_RUNNERS=0 and one without) */
static int many_mode(int n)
{
    double sum = 0;
    int ok = 0;
    for (int i = 0; i < n; i++) {
        VkPipeline pipe = VK_NULL_HANDLE;
        double t0 = secs();
        VkResult r = graphics_pipeline(0, &pipe);
        sum += secs() - t0;
        if (r == VK_SUCCESS && pipe) {
            ok++;
            vkDestroyPipeline(dev, pipe, NULL);
        }
    }
    printf("MANY %d %.4f ms (%d built)\n", n, n ? sum * 1e3 / n : 0, ok);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return ok == n ? 0 : 1;
}

/* --spinicb / --spinicb2 (host/icbdyn_test.sh): the server runs with VKBRIDGE_TEST_CRASH_PIPELINE=spinicb, a marked compute
 * pipeline spins while its code loads from a uniform-block array by an index (Lies of P's tone-mapping shaders on the
 * Mali-G925 r49p1). Shaders tests/icbdyn/icb_float.comp (index from a float conversion: FB_ICB rewrites it) and icb_int.comp
 * (index from integer math: not rewritten). Every built pipeline's dispatch must give o[i] = m[(i % 12) / 2].
 *   --spinicb   run 1: float marked builds (after the time-out, from its select-chain copy) and dispatches right; asked again: at
 *               once; int marked fails as before (no fallback applies); int and float unmarked build and dispatch right
 *   --spinicb2  a later run (same cache): float marked builds at once (< 1 s) and dispatches right; int marked fails as before
 *               (a listed failed compute pipeline's retry with twice the limit) */
static VkDescriptorSetLayout i_dsl;
static VkPipelineLayout i_pl;

static VkResult icb_pipeline(int which, int marked, VkPipeline *pipe)
{
    if (!i_pl) {
        VkDescriptorSetLayoutBinding binds[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                                 {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, binds};
        vkCreateDescriptorSetLayout(dev, &lci, NULL, &i_dsl);
        VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &i_dsl, 0, NULL};
        vkCreatePipelineLayout(dev, &plci, NULL, &i_pl);
    }
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                                                 which ? shader(icbdyn_int, sizeof(icbdyn_int)) : shader(icbdyn_float, sizeof(icbdyn_float)),
                                                 "main", marked ? &marker : NULL};
    ci.layout = i_pl;
    *pipe = VK_NULL_HANDLE;
    if (!ci.stage.module) return last_module_r;
    return vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, pipe);
}

/* 1: o[i] == m[(i % 12) / 2] for every invocation */
static int icb_dispatch_ok(VkPipeline pipe)
{
    const uint32_t n = 768;
    VkBuffer ob, ub;
    VkDeviceMemory om, um;
    float *po, *pu;
    if (!pipe || !make_buffer(&ob, (void **)&po, &om, n * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !make_buffer(&ub, (void **)&pu, &um, 6 * 16, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT))
        return 0;
    for (uint32_t k = 0; k < 6; k++) pu[4 * k] = (float)k + 1.0f, pu[4 * k + 1] = 10.0f * (float)k, pu[4 * k + 2] = -(float)k, pu[4 * k + 3] = 0.25f * (float)k;
    for (uint32_t i = 0; i < n * 4; i++) po[i] = -7.0f;
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 2, ps};
    VkDescriptorPool dp;
    vkCreateDescriptorPool(dev, &dpci, NULL, &dp);
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &i_dsl};
    VkDescriptorSet set;
    vkAllocateDescriptorSets(dev, &dsai, &set);
    VkDescriptorBufferInfo bi[2] = {{ob, 0, VK_WHOLE_SIZE}, {ub, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &bi[1], NULL}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    VkCommandBuffer cb = begin();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, i_pl, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cb, n / 64, 1, 1);
    if (!submit(cb)) return 0;
    read_back(om);
    uint32_t right = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = (i % 12) / 2;
        right += !memcmp(&po[4 * i], &pu[4 * k], 16);
    }
    return right == n;
}

static int spinicb_mode(int later)
{
    VkPipeline pipe;
    char d[96];
    double t0 = secs();
    VkResult r = icb_pipeline(0, 1, &pipe);
    double el = secs() - t0;
    snprintf(d, sizeof(d), "result %d, %.2f s", r, el);
    if (!later) {
        check(r == VK_SUCCESS && icb_dispatch_ok(pipe), "spinicb: a never-ending compute compile (float-made uniform-array index) is built from its select-chain copy and dispatches right", d);
        t0 = secs();
        r = icb_pipeline(0, 1, &pipe);
        el = secs() - t0;
        snprintf(d, sizeof(d), "result %d, %.2f s", r, el);
        check(r == VK_SUCCESS && el < 1.0 && icb_dispatch_ok(pipe), "spinicb: ... asked again: its select-chain copy at once", d);
        t0 = secs();
        r = icb_pipeline(1, 1, &pipe);
        el = secs() - t0;
        snprintf(d, sizeof(d), "result %d, %.2f s", r, el);
        check(r != VK_SUCCESS && pipe == VK_NULL_HANDLE && el < 30, "spinicb: an integer-made index spinning: no select-chain copy, fails as before", d);
    } else {
        check(r == VK_SUCCESS && el < 1.0 && icb_dispatch_ok(pipe), "spinicb2: a later run builds the listed one from its select-chain copy at once", d);
        t0 = secs();
        r = icb_pipeline(1, 1, &pipe);
        el = secs() - t0;
        snprintf(d, sizeof(d), "result %d, %.2f s", r, el);
        check(r != VK_SUCCESS && pipe == VK_NULL_HANDLE && el < 30, "spinicb2: the listed integer-index one fails as before (its retry with twice the limit)", d);
    }
    r = icb_pipeline(1, 0, &pipe);
    check(r == VK_SUCCESS && icb_dispatch_ok(pipe), "spinicb: integer-index pipeline (not spinning) builds and dispatches right", r ? "creation failed" : "");
    r = icb_pipeline(0, 0, &pipe);
    check(r == VK_SUCCESS && icb_dispatch_ok(pipe), "spinicb: float-index pipeline (not spinning) builds and dispatches right", r ? "creation failed" : "");
    check(alive(), "spinicb: connection alive", "");
    return failures ? 1 : 0;
}

/* --race R [M] (host/fh4retry_test.sh; a server with VKBRIDGE_TEST_CRASH_PIPELINE=race): R rounds of two graphics pipelines
 * created at once on two threads, marked (M=1, the default) or not (M=0): the second marked compile to begin while the first is
 * in flight faults, as Forza Horizon 4's did on the Mali-G925 r49p1 (a player log: three such crashes on one device
 * poisoned it, the game's next ten vkCreateShaderModule were refused and it died 10 s later). Then a shader module and a plain
 * pipeline on the same device. "RESULT round <i> <a> <b>" (real / failed<code>), "RESULT module ok|failed<code>",
 * "RESULT normal real|failed<code>".
 * --broken N: N marked graphics pipelines one after another (=1: every marked compile faults, a driver truly broken), then
 * the module and the plain pipeline: "RESULT pipe <i> real|failed<code>" and the same two lines. */
typedef struct rc_job {
    int marked;
    VkPipeline pipe;
    VkResult r;
} rc_job;

static void *rc_main(void *arg)
{
    rc_job *j = arg;
    j->r = graphics_pipeline(j->marked, &j->pipe);
    return NULL;
}

static const char *rc_word(VkResult r, VkPipeline pipe, char *buf, size_t cap)
{
    if (r == VK_SUCCESS && pipe && draw_ok(pipe)) return "real";
    snprintf(buf, cap, "failed%d", (int)r);
    return buf;
}

static void rc_tail(void)
{
    VkShaderModule m = shader(spv_smoke_frag, sizeof(spv_smoke_frag));
    printf("RESULT module %s%d\n", m ? "ok" : "failed", m ? 0 : (int)last_module_r);
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = graphics_pipeline(0, &pipe);
    char b[32];
    printf("RESULT normal %s\n", rc_word(r, pipe, b, sizeof(b)));
    fflush(stdout);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
}

static int race_mode(int rounds, int marked)
{
    VkPipeline warm = VK_NULL_HANDLE;
    graphics_pipeline(0, &warm); /* the render pass and layout first (made once, not from two threads) */
    for (int i = 0; i < rounds; i++) {
        rc_job a = {marked, VK_NULL_HANDLE, VK_ERROR_UNKNOWN}, b = {marked, VK_NULL_HANDLE, VK_ERROR_UNKNOWN};
        pthread_t ta, tb;
        pthread_create(&ta, NULL, rc_main, &a);
        pthread_create(&tb, NULL, rc_main, &b);
        pthread_join(ta, NULL);
        pthread_join(tb, NULL);
        char ba[32], bb[32];
        printf("RESULT round %d %s %s\n", i + 1, rc_word(a.r, a.pipe, ba, sizeof(ba)), rc_word(b.r, b.pipe, bb, sizeof(bb)));
        fflush(stdout);
    }
    rc_tail();
    return 0;
}

static int broken_mode(int n)
{
    for (int i = 0; i < n; i++) {
        VkPipeline pipe = VK_NULL_HANDLE;
        VkResult r = graphics_pipeline(1, &pipe);
        char b[32];
        printf("RESULT pipe %d %s\n", i + 1, rc_word(r, pipe, b, sizeof(b)));
        fflush(stdout);
    }
    rc_tail();
    return 0;
}

/* --fh4vs DIR PHASE (host/vsstandin_test.sh; a server with VKBRIDGE_TEST_CRASH_PIPELINE=vshash): Forza Horizon 4's two vertex
 * shaders that crash the Mali-G925 r49p1 compiler in every pipeline they are in, the constant-colour stand-in's too (a player
 * log: their real SPIR-V, DIR/{afbac,c40aa}-{vs,fs}.spv). PHASE 1: both FH4 pipelines and two
 * innocent marked ones (300 ms compiles under =vshash) created at once on four threads, then both FH4 pipelines asked again (a
 * game asking anew), then the module and the plain pipeline. PHASE 2 (the next start, same cache): both FH4 pipelines, then a
 * new pairing (afbac's VS with c40aa's FS), then the tail. "RESULT fh4 <name> valid|failed<code>" (valid: VK_SUCCESS, a handle,
 * and a draw with it submitted), "RESULT innocent <i> real|failed<code>", then rc_tail's two lines. */
typedef struct fv_job {
    const uint32_t *vs, *fs;
    size_t vsz, fsz;
    int marked; /* an innocent: graphics_pipeline(marked) */
    VkPipeline pipe;
    VkResult r;
} fv_job;

static uint32_t *fv_load(const char *dir, const char *name, size_t *size)
{
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *p = n > 0 && !(n & 3) ? malloc((size_t)n) : NULL;
    if (p && fread(p, 1, (size_t)n, f) != (size_t)n) {
        free(p);
        p = NULL;
    }
    fclose(f);
    *size = p ? (size_t)n : 0;
    return p;
}

static VkResult fv_pipeline(fv_job *j)
{
    VkShaderModule vm = shader(j->vs, j->vsz), fm = shader(j->fs, j->fsz);
    if (!vm || !fm) {
        j->pipe = VK_NULL_HANDLE;
        return last_module_r;
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0}};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, st, &vi, &ia, NULL, &vp, &rs, &ms, NULL, &cbs, &ds,
                                       g_pl, g_rp, 0, VK_NULL_HANDLE, -1};
    j->pipe = VK_NULL_HANDLE;
    return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &j->pipe);
}

static void *fv_main(void *arg)
{
    fv_job *j = arg;
    j->r = j->vs ? fv_pipeline(j) : graphics_pipeline(j->marked, &j->pipe);
    return NULL;
}

/* valid: VK_SUCCESS and a handle a draw is submitted with, the connection alive after it (what a stand-in draws is not asked) */
static const char *fv_word(const fv_job *j, char *buf, size_t cap)
{
    if (j->r == VK_SUCCESS && j->pipe) {
        draw_as(j->pipe, 0);
        if (alive()) return "valid";
    }
    snprintf(buf, cap, "failed%d", (int)j->r);
    return buf;
}

static int fh4vs_mode(const char *dir, int phase)
{
    size_t s[4];
    uint32_t *avs = fv_load(dir, "afbac-vs.spv", &s[0]), *afs = fv_load(dir, "afbac-fs.spv", &s[1]);
    uint32_t *cvs = fv_load(dir, "c40aa-vs.spv", &s[2]), *cfs = fv_load(dir, "c40aa-fs.spv", &s[3]);
    if (!avs || !afs || !cvs || !cfs) {
        printf("FAIL fh4vs: SPIR-V files not read from %s\n", dir);
        return 1;
    }
    VkPipeline warm = VK_NULL_HANDLE;
    graphics_pipeline(0, &warm); /* the render pass and layout first (made once, not from several threads) */
    char b[4][32];
    if (phase == 1) {
        fv_job j[4] = {{NULL, NULL, 0, 0, 1, VK_NULL_HANDLE, VK_ERROR_UNKNOWN}, {NULL, NULL, 0, 0, 3, VK_NULL_HANDLE, VK_ERROR_UNKNOWN},
                       {avs, afs, s[0], s[1], 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN}, {cvs, cfs, s[2], s[3], 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN}};
        pthread_t t[4];
        for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, fv_main, &j[i]); /* the innocents in flight first */
        struct timespec ts = {0, 20 * 1000000L};
        nanosleep(&ts, NULL);
        for (int i = 2; i < 4; i++) pthread_create(&t[i], NULL, fv_main, &j[i]);
        for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
        printf("RESULT innocent 1 %s\n", rc_word(j[0].r, j[0].pipe, b[0], sizeof(b[0])));
        printf("RESULT innocent 2 %s\n", rc_word(j[1].r, j[1].pipe, b[1], sizeof(b[1])));
        printf("RESULT fh4 afbac %s\n", fv_word(&j[2], b[2], sizeof(b[2])));
        printf("RESULT fh4 c40aa %s\n", fv_word(&j[3], b[3], sizeof(b[3])));
        fflush(stdout);
        fv_job again[2] = {{avs, afs, s[0], s[1], 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN}, {cvs, cfs, s[2], s[3], 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN}};
        for (int i = 0; i < 2; i++) fv_main(&again[i]);
        printf("RESULT fh4 afbac-again %s\n", fv_word(&again[0], b[0], sizeof(b[0])));
        printf("RESULT fh4 c40aa-again %s\n", fv_word(&again[1], b[1], sizeof(b[1])));
    } else {
        fv_job j[3] = {{avs, afs, s[0], s[1], 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN}, {cvs, cfs, s[2], s[3], 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN},
                       {avs, cfs, s[0], s[3], 0, VK_NULL_HANDLE, VK_ERROR_UNKNOWN}};
        for (int i = 0; i < 3; i++) fv_main(&j[i]);
        printf("RESULT fh4 afbac %s\n", fv_word(&j[0], b[0], sizeof(b[0])));
        printf("RESULT fh4 c40aa %s\n", fv_word(&j[1], b[1], sizeof(b[1])));
        printf("RESULT fh4 afbac-vs-new-pair %s\n", fv_word(&j[2], b[2], sizeof(b[2])));
    }
    fflush(stdout);
    rc_tail();
    return 0;
}

int main(int argc, char **argv)
{
    int spin = argc > 1 && !strcmp(argv[1], "--spin"), spinfc2 = argc > 1 && !strcmp(argv[1], "--spinfc2");
    int unbound = argc > 1 && !strcmp(argv[1], "--unbound");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL loader: %s\n", dlerror());
        return 2;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    const char *eng = getenv("CRASH_CHECK_ENGINE"); /* --familye: the engine name the server keys on (vkd3d / DXVK) */
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "crash_contain_check", 1, eng && *eng ? eng : "vkbridge", 1,
                             VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL instance\n");
        return 1;
    }
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkGetPhysicalDeviceMemoryProperties);
    G(vkGetPhysicalDeviceProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr); G(vkDestroyInstance);
#undef G
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) {
        printf("FAIL no physical device\n");
        return 1;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("     %s\n", props.deviceName);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 0;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;

    /* device A */
    if (!open_device()) {
        printf("FAIL device A\n");
        return 1;
    }
    if (spin || spinfc2) return spin_mode(spinfc2);
    if (argc > 2 && !strcmp(argv[1], "--many")) return many_mode(atoi(argv[2]));
    if (argc > 1 && !strcmp(argv[1], "--slow")) return slow_mode();
    if (argc > 1 && !strcmp(argv[1], "--again")) return again_mode();
    if (argc > 1 && !strcmp(argv[1], "--late")) return late_mode();
    if (argc > 1 && !strcmp(argv[1], "--late-exit")) return late_exit_mode();
    if (argc > 1 && !strcmp(argv[1], "--pclate")) return pclate_mode();
    if (argc > 1 && !strcmp(argv[1], "--standin")) return standin_mode(0);
    if (argc > 1 && !strcmp(argv[1], "--standin2")) return standin_mode(1);
    if (argc > 1 && !strcmp(argv[1], "--pair")) return pair_mode();
    if (argc > 1 && !strcmp(argv[1], "--familye")) return familye_mode(eng && !strcmp(eng, "vkd3d"));
    if (argc > 1 && !strcmp(argv[1], "--standpool")) return standpool_mode();
    if (argc > 1 && !strcmp(argv[1], "--spinicb")) return spinicb_mode(0);
    if (argc > 1 && !strcmp(argv[1], "--spinicb2")) return spinicb_mode(1);
    if (argc > 2 && !strcmp(argv[1], "--race")) return race_mode(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 1);
    if (argc > 2 && !strcmp(argv[1], "--broken")) return broken_mode(atoi(argv[2]));
    if (argc > 3 && !strcmp(argv[1], "--fh4vs")) return fh4vs_mode(argv[2], atoi(argv[3]));
    VkPipeline pipe;
    VkResult r = graphics_pipeline(1, &pipe);
    expect_contained(r, pipe, "A: faulting graphics pipeline fails, not the connection");
    check(alive(), "A: connection alive after the contained crash", "");
    r = compute_pipeline(1, &pipe);
    expect_contained(r, pipe, "A: faulting compute pipeline fails");
    r = graphics_pipeline(0, &pipe);
    check(r == VK_SUCCESS && draw_ok(pipe), "A: normal pipeline draws after two contained crashes", r ? "creation failed" : "");
    r = graphics_pipeline(1, &pipe);
    expect_contained(r, pipe, "A: third faulting pipeline fails");
    r = compute_pipeline(0, &pipe);
    char d[96];
    snprintf(d, sizeof(d), "result %d (want %d)", r, VK_ERROR_DEVICE_LOST);
    check(r == VK_ERROR_DEVICE_LOST && pipe == VK_NULL_HANDLE, "A: poisoned after three: pipeline creation reports device lost", d);
    check(alive(), "A: other calls still work on the poisoned device (teardown possible)", "");
    /* a player log: No Man's Sky went on after its pipelines failed, skipped the bind and drew; Mali's
     * vkCmdDrawIndexed read through the missing pipeline (0x7a0) and the server died with every
     * program. A draw or dispatch with no pipeline bound in its command buffer is left out by the
     * server's replay (--unbound: host/unbound_draw_test.sh; the layer has no replay to leave it out). */
    int k = unbound ? draw_as(VK_NULL_HANDLE, 1) : 2;
    snprintf(d, sizeof(d), "draw result %d (want 2: submitted, nothing drawn)", k);
    if (unbound) {
        check(k == 2 && alive(), "A: a draw with no pipeline bound is left out; the server lives", d);
        k = draw_as(VK_NULL_HANDLE, 2);
        snprintf(d, sizeof(d), "draw result %d (want 2)", k);
        check(k == 2 && alive(), "A: a bind of VK_NULL_HANDLE and the draw after it are left out", d);
        check(dispatch_unbound() && alive(), "A: a dispatch with no pipeline bound is left out", "");
    }
    vkDestroyDevice(dev, NULL);

    /* device B */
    c_pl = VK_NULL_HANDLE;
    g_pl = VK_NULL_HANDLE;
    if (!open_device()) {
        check(0, "B: new device", "vkCreateDevice failed");
    } else {
        r = compute_pipeline(0, &pipe);
        check(r == VK_SUCCESS && dispatch_ok(pipe), "B: new device dispatches correctly", r ? "creation failed" : "");
        r = graphics_pipeline(0, &pipe);
        check(r == VK_SUCCESS && draw_ok(pipe), "B: new device draws correctly", r ? "creation failed" : "");
        vkDestroyDevice(dev, NULL);
    }
    vkDestroyInstance(inst, NULL);
    printf("%s: %d of %d checks passed\n", failures ? "FAILED" : "OK", checks - failures, checks);
    return failures ? 1 : 0;
}
