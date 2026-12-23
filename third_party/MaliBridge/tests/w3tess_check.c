/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * w3tess_check: a tessellated draw made the way vkd3d-proton makes The Witcher 3's terrain on a
 * Mali-G925 tablet (GPU profiler line 'pipeline ... 0x1:<vs> 0x2:<tcs> 0x4:<tes> 0x10:<fs> | topo
 * 10'): every stage's SPIR-V INLINE in the stage (VkShaderModuleCreateInfo in its pNext, maintenance5,
 * no vkCreateShaderModule), TCS and TES in dxil-spirv's shape (loose arrayed Position built-ins, which
 * the server's per-vertex fold rewrites on Mali), a patch list of 3 control points, an indexed draw.
 * Draws into a 16x16 RGBA8 target for VKB_W3TESS_FRAMES frames (default 30; the GPU profiler's
 * reports come between them) and reads the centre texel back:
 *   DRAWN: (255, 64, 191, 255), the fragment shader's colour
 *   UNDRAWN: the clear colour (0, 0, 0, 0) - the draw was dropped (VKBRIDGE_SKIP_SHADERS); exit 2
 *   CONSTANT: (127-128 each) - the fragment shader made constant (VKBRIDGE_TRIVIAL_FS, 0.5 per component); exit 3
 * Anything else is FAIL (exit 1). --modules makes the four stages with vkCreateShaderModule instead. --tessread uses
 * w3tess_tesc_read.spvasm as the TCS: the same plus the tess levels read back and clamped (load, NClamp 0..64, store), as
 * vkd3d-proton and DXVK make every hull shader (the shape Mali-G720 r44p1's compiler faults on; host/tesslevel_test.sh).
 * Driven by host/w3tess_test.sh. Shaders: tests/w3tess_*.spvasm (spirv-as -> w3tess_*.inc).
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t vert_spv[] = {
#include "w3tess_vert.inc"
};
static const uint32_t tesc_spv[] = {
#include "w3tess_tesc.inc"
};
static const uint32_t tesc_read_spv[] = {
#include "w3tess_tesc_read.inc"
};
static const uint32_t tese_spv[] = {
#include "w3tess_tese.inc"
};
static const uint32_t frag_spv[] = {
#include "w3tess_frag.inc"
};

#define W 16

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;
static PFN_vkAllocateMemory pAllocateMemory;

static VkDeviceMemory bind_mem(VkMemoryRequirements r, VkMemoryPropertyFlags want)
{
    uint32_t t = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((r.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) {
            t = i;
            break;
        }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    VkDeviceMemory m = VK_NULL_HANDLE;
    pAllocateMemory(dev, &ai, NULL, &m);
    return m;
}

int main(int argc, char **argv)
{
    int modules = 0, tessread = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--modules")) modules = 1;
        if (!strcmp(argv[i], "--tessread")) tessread = 1;
    }
    const char *fe = getenv("VKB_W3TESS_FRAMES");
    int frames = fe && atoi(fe) > 0 ? atoi(fe) : 30;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL: no libvulkan.so.1\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "w3tess_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkGetPhysicalDeviceFeatures);
    GI(vkEnumerateDeviceExtensionProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAIL: no physical device\n");
        return 1;
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkPhysicalDeviceFeatures have;
    vkGetPhysicalDeviceFeatures(pd, &have);
    if (!have.tessellationShader) {
        printf("SKIP: no tessellationShader\n");
        return 0;
    }
    const char *exts[1] = {VK_KHR_MAINTENANCE_5_EXTENSION_NAME};
    if (!modules) {
        uint32_t ne = 0;
        vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
        VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof(*ep));
        vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
        int has = 0;
        for (uint32_t i = 0; i < ne; i++) has |= !strcmp(ep[i].extensionName, exts[0]);
        free(ep);
        if (!has) {
            printf("SKIP: no VK_KHR_maintenance5 for inline stages\n");
            return 0;
        }
    }
    VkPhysicalDeviceMaintenance5FeaturesKHR m5 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, NULL, VK_TRUE};
    VkPhysicalDeviceFeatures want = {0};
    want.tessellationShader = VK_TRUE;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, modules ? NULL : &m5, 0, 1, &qci};
    if (!modules) dci.enabledExtensionCount = 1, dci.ppEnabledExtensionNames = exts;
    dci.pEnabledFeatures = &want;
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAIL: device\n");
        return 1;
    }
#define GD(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkGetDeviceQueue); GD(vkCreateCommandPool); GD(vkAllocateCommandBuffers); GD(vkBeginCommandBuffer);
    GD(vkEndCommandBuffer); GD(vkQueueSubmit); GD(vkQueueWaitIdle); GD(vkCreateBuffer); GD(vkGetBufferMemoryRequirements);
    GD(vkAllocateMemory); GD(vkBindBufferMemory); GD(vkMapMemory); GD(vkCreateImage); GD(vkGetImageMemoryRequirements);
    GD(vkBindImageMemory); GD(vkCreateImageView); GD(vkCreateRenderPass); GD(vkCreateFramebuffer); GD(vkCreateShaderModule);
    GD(vkCreatePipelineLayout); GD(vkCreateGraphicsPipelines); GD(vkCmdBeginRenderPass); GD(vkCmdBindPipeline);
    GD(vkCmdBindIndexBuffer); GD(vkCmdDrawIndexed); GD(vkCmdEndRenderPass); GD(vkCmdCopyImageToBuffer); GD(vkResetCommandBuffer);
    GD(vkDestroyDevice);
    pAllocateMemory = vkAllocateMemory;
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);

    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {W, W, 1}, 1, 1,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VkImage img;
    VkMemoryRequirements r;
    if (vkCreateImage(dev, &ii, NULL, &img)) {
        printf("FAIL: image\n");
        return 1;
    }
    vkGetImageMemoryRequirements(dev, img, &r);
    vkBindImageMemory(dev, img, bind_mem(r, 0), 0);
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, ii.format, {0},
                                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    vkCreateImageView(dev, &vi, NULL, &view);
    VkAttachmentDescription at = {0, ii.format, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar};
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &at, 1, &sp};
    VkRenderPass rp;
    vkCreateRenderPass(dev, &rpi, NULL, &rp);
    VkFramebufferCreateInfo fbi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &view, W, W, 1};
    VkFramebuffer fb;
    vkCreateFramebuffer(dev, &fbi, NULL, &fb);

    /* The four stages: inline (vkd3d-proton's way) or as modules */
    const uint32_t *code[4] = {vert_spv, tessread ? tesc_read_spv : tesc_spv, tese_spv, frag_spv};
    size_t size[4] = {sizeof(vert_spv), tessread ? sizeof(tesc_read_spv) : sizeof(tesc_spv), sizeof(tese_spv), sizeof(frag_spv)};
    VkShaderStageFlagBits bits[4] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                                     VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    VkShaderModuleCreateInfo smci[4];
    VkPipelineShaderStageCreateInfo st[4];
    for (int i = 0; i < 4; i++) {
        smci[i] = (VkShaderModuleCreateInfo){VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size[i], code[i]};
        VkShaderModule m = VK_NULL_HANDLE;
        if (modules && vkCreateShaderModule(dev, &smci[i], NULL, &m)) {
            printf("FAIL: module %d\n", i);
            return 1;
        }
        st[i] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, modules ? NULL : &smci[i], 0,
                                                  bits[i], m, "main", NULL};
    }
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout pl;
    vkCreatePipelineLayout(dev, &pli, NULL, &pl);
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                 VK_PRIMITIVE_TOPOLOGY_PATCH_LIST};
    VkPipelineTessellationStateCreateInfo ts = {VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, NULL, 0, 3};
    VkViewport vp = {0, 0, W, W, 0, 1};
    VkRect2D sc = {{0, 0}, {W, W}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, 0, 1, &cba};
    VkGraphicsPipelineCreateInfo gpi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 4, st, &vin, &ia, &ts, &vps, &rs, &ms, NULL,
                                        &cb, NULL, pl, rp, 0};
    VkPipeline pipe;
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &pipe)) {
        printf("FAIL: pipeline\n");
        return 1;
    }

    VkBufferCreateInfo ibi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 16, VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer ib;
    vkCreateBuffer(dev, &ibi, NULL, &ib);
    vkGetBufferMemoryRequirements(dev, ib, &r);
    VkDeviceMemory im = bind_mem(r, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    vkBindBufferMemory(dev, ib, im, 0);
    uint16_t *idx;
    vkMapMemory(dev, im, 0, 16, 0, (void **)&idx);
    idx[0] = 0, idx[1] = 1, idx[2] = 2;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, W * W * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer rb;
    vkCreateBuffer(dev, &bi, NULL, &rb);
    vkGetBufferMemoryRequirements(dev, rb, &r);
    VkDeviceMemory rm = bind_mem(r, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    vkBindBufferMemory(dev, rb, rm, 0);

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &cpi, NULL, &pool);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(dev, &cai, &cmd);
    for (int f = 0; f < frames; f++) {
        VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkResetCommandBuffer(cmd, 0);
        vkBeginCommandBuffer(cmd, &cbi);
        VkClearValue clear = {{{0, 0, 0, 0}}};
        VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {W, W}}, 1, &clear};
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindIndexBuffer(cmd, ib, 0, VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cmd, 3, 1, 0, 0, 0);
        vkCmdEndRenderPass(cmd);
        VkBufferImageCopy reg = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, W, 1}};
        vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &reg);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd};
        if (vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) || vkQueueWaitIdle(q)) {
            printf("FAIL: submit (frame %d)\n", f);
            return 1;
        }
    }
    uint8_t *px;
    vkMapMemory(dev, rm, 0, W * W * 4, 0, (void **)&px);
    const uint8_t *c = px + (W / 2 * W + W / 2) * 4;
    const char *how = modules ? (tessread ? "modules, TCS reads its tess levels back" : "modules")
                              : (tessread ? "inline stages, TCS reads its tess levels back" : "inline stages");
    int rc;
    if (c[0] == 255 && c[1] == 64 && c[2] == 191 && c[3] == 255) {
        printf("DRAWN: centre (255, 64, 191, 255), %d frames (%s)\n", frames, how);
        rc = 0;
    } else if (c[0] >= 127 && c[0] <= 128 && c[1] >= 127 && c[1] <= 128 && c[2] >= 127 && c[2] <= 128 && c[3] >= 127 && c[3] <= 128) {
        printf("CONSTANT: centre (%u, %u, %u, %u), the constant fragment shader's 0.5 (VKBRIDGE_TRIVIAL_FS), %d frames (%s)\n", c[0], c[1], c[2],
               c[3], frames, how);
        rc = 3;
    } else if (!c[0] && !c[1] && !c[2] && !c[3]) {
        printf("UNDRAWN: centre the clear colour, %d frames (%s)\n", frames, how);
        rc = 2;
    } else {
        printf("FAIL: centre (%u, %u, %u, %u) (%s)\n", c[0], c[1], c[2], c[3], how);
        rc = 1;
    }
    vkDestroyDevice(dev, NULL);
    return rc;
}
