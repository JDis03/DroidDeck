/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * afbc_check: render targets made the way vkd3d-proton makes The Witcher 3's (RT + UAV allowed: COLOR_ATTACHMENT | STORAGE |
 * SAMPLED | TRANSFER_SRC, committed: no ALIAS), for the never-UAV audit and AFBC recovery (server_afbc.c):
 *   G  64x64 RGBA8, only ever a render target (its view carries VkImageViewUsageCreateInfo COLOR_ATTACHMENT, as vkd3d's do)
 *   M  64x32 RGBA8 with MUTABLE_FORMAT (vkd3d's Witcher 3 SIMULTANEOUS workaround), a render target of its own format only
 *   U  32x32 RGBA8, written by a compute shader through a STORAGE view (a UAV)
 * G and M: a clear and a triangle (smoke shaders, push-constant colour), copied out, CRC-32 of the bytes. U: texel (1,1).
 *   afbc_check run    prints "RESULT g=<crc> m=<crc> u=r,g,b,a late=none"
 *   afbc_check late   also asks a STORAGE view of G after its render-target view: late=<the VkResult>
 *   afbc_check other  also asks an SRGB view of M: other=<the VkResult>
 * host/afbc_test.sh judges it against the server's log and the learned file.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "smoke_spv.h"

static const uint32_t write_spv[] = {
#include "pvbgra_write_comp.inc"
};

#define FAIL(...) (printf("FAIL: " __VA_ARGS__), printf("\n"), 1)

static PFN_vkGetDeviceProcAddr gdpa;
static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;
#define D(name) static PFN_##name name;
D(vkCreateImage) D(vkGetImageMemoryRequirements) D(vkAllocateMemory) D(vkBindImageMemory) D(vkCreateImageView) D(vkCreateBuffer)
D(vkGetBufferMemoryRequirements) D(vkBindBufferMemory) D(vkMapMemory) D(vkCreateRenderPass) D(vkCreateFramebuffer) D(vkCreateShaderModule)
D(vkCreatePipelineLayout) D(vkCreateGraphicsPipelines) D(vkCreateComputePipelines) D(vkCreateDescriptorSetLayout) D(vkCreateDescriptorPool)
D(vkAllocateDescriptorSets) D(vkUpdateDescriptorSets) D(vkCreateCommandPool) D(vkAllocateCommandBuffers) D(vkBeginCommandBuffer)
D(vkEndCommandBuffer) D(vkCmdBeginRenderPass) D(vkCmdEndRenderPass) D(vkCmdBindPipeline) D(vkCmdPushConstants) D(vkCmdDraw)
D(vkCmdCopyImageToBuffer) D(vkCmdPipelineBarrier) D(vkCmdBindDescriptorSets) D(vkCmdDispatch) D(vkGetDeviceQueue) D(vkQueueSubmit)
D(vkQueueWaitIdle) D(vkDestroyDevice) D(vkDeviceWaitIdle) D(vkDestroyImage) D(vkDestroyImageView)
#undef D

static uint32_t mtype(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkImage mkimage(uint32_t w, uint32_t h, VkImageCreateFlags flags)
{
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, flags, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {w, h, 1}, 1, 1,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ci, NULL, &img)) return VK_NULL_HANDLE;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = mtype(mr.memoryTypeBits, 0);
    VkDeviceMemory m;
    if (vkAllocateMemory(dev, &ai, NULL, &m) || vkBindImageMemory(dev, img, m, 0)) return VK_NULL_HANDLE;
    return img;
}

static VkResult mkview(VkImage img, VkFormat f, VkImageUsageFlags usage, VkImageView *out)
{
    VkImageViewUsageCreateInfo u = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL, usage};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &u, 0, img, VK_IMAGE_VIEW_TYPE_2D, f, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vkCreateImageView(dev, &vi, NULL, out);
}

static VkBuffer hostbuf(VkDeviceSize size, void **map)
{
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b;
    if (vkCreateBuffer(dev, &bi, NULL, &b)) return VK_NULL_HANDLE;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                               mtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory m;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b, m, 0) ||
        vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map))
        return VK_NULL_HANDLE;
    return b;
}

static uint32_t crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

static VkQueue q;
static VkCommandBuffer cb;

static int submit(void)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    return vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE) || vkQueueWaitIdle(q);
}

static void to_transfer(VkImage img, VkImageLayout from, VkPipelineStageFlags src)
{
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                              VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, src, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* a clear and a triangle into img (w x h), copied out: CRC-32 of its bytes */
static int render(VkImage img, uint32_t w, uint32_t h, VkRenderPass rp, VkPipeline pipe, VkPipelineLayout pl, uint32_t *crc)
{
    VkImageView v;
    if (mkview(img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, &v)) return 1;
    VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &v, w, h, 1};
    VkFramebuffer fb;
    if (vkCreateFramebuffer(dev, &fci, NULL, &fb)) return 1;
    void *map;
    VkBuffer out = hostbuf((VkDeviceSize)w * h * 4, &map);
    if (!out) return 1;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &bi);
    VkClearValue cv = {.color = {{0.2f, 0.4f, 0.6f, 1.0f}}};
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0, 0}, {w, h}}, 1, &cv};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    float col[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(col), col);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(cb);
    VkBufferImageCopy r = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out, 1, &r);
    vkEndCommandBuffer(cb);
    if (submit()) return 1;
    *crc = crc32(map, (size_t)w * h * 4);
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "run";
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return FAIL("loader");
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-afbc-check", 1, "vkbridge", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst)) return FAIL("instance");
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (((PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices"))(inst, &n, &pd) < 0 || !n) return FAIL("no GPU");
    ((PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties"))(pd, &mp);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))(pd, &dci, NULL, &dev)) return FAIL("device");
    gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
#define G(name) name = (PFN_##name)gdpa(dev, #name)
    G(vkCreateImage); G(vkGetImageMemoryRequirements); G(vkAllocateMemory); G(vkBindImageMemory); G(vkCreateImageView); G(vkCreateBuffer);
    G(vkGetBufferMemoryRequirements); G(vkBindBufferMemory); G(vkMapMemory); G(vkCreateRenderPass); G(vkCreateFramebuffer); G(vkCreateShaderModule);
    G(vkCreatePipelineLayout); G(vkCreateGraphicsPipelines); G(vkCreateComputePipelines); G(vkCreateDescriptorSetLayout); G(vkCreateDescriptorPool);
    G(vkAllocateDescriptorSets); G(vkUpdateDescriptorSets); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer);
    G(vkEndCommandBuffer); G(vkCmdBeginRenderPass); G(vkCmdEndRenderPass); G(vkCmdBindPipeline); G(vkCmdPushConstants); G(vkCmdDraw);
    G(vkCmdCopyImageToBuffer); G(vkCmdPipelineBarrier); G(vkCmdBindDescriptorSets); G(vkCmdDispatch); G(vkGetDeviceQueue); G(vkQueueSubmit);
    G(vkQueueWaitIdle); G(vkDestroyDevice); G(vkDeviceWaitIdle); G(vkDestroyImage); G(vkDestroyImageView);
#undef G
    vkGetDeviceQueue(dev, 0, 0, &q);
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool cp;
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (vkCreateCommandPool(dev, &cpci, NULL, &cp)) return FAIL("command pool");
    cbai.commandPool = cp;
    if (vkAllocateCommandBuffers(dev, &cbai, &cb)) return FAIL("command buffer");

    /* the render pass and the triangle pipeline */
    VkAttachmentDescription ad = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sd = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar, NULL, NULL, 0, NULL};
    VkSubpassDependency dep = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0};
    VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &ad, 1, &sd, 1, &dep};
    VkRenderPass rp;
    if (vkCreateRenderPass(dev, &rpci, NULL, &rp)) return FAIL("render pass");
    VkShaderModuleCreateInfo vm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_smoke_vert), spv_smoke_vert};
    VkShaderModuleCreateInfo fm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_smoke_frag), spv_smoke_frag};
    VkShaderModuleCreateInfo cm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(write_spv), write_spv};
    VkShaderModule vs, fs, csm;
    if (vkCreateShaderModule(dev, &vm, NULL, &vs) || vkCreateShaderModule(dev, &fm, NULL, &fs) || vkCreateShaderModule(dev, &cm, NULL, &csm))
        return FAIL("modules");
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
    VkPipelineLayout gpl;
    if (vkCreatePipelineLayout(dev, &plci, NULL, &gpl)) return FAIL("layout");
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vis = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ias = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vp = {0, 0, 64, 64, 0, 1};
    VkRect2D sc = {{0, 0}, {64, 64}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba};
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, st, &vis, &ias, NULL, &vps, &rs, &ms, NULL, &cbs,
                                        NULL, gpl, rp, 0};
    VkPipeline gp;
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &gp)) return FAIL("graphics pipeline");

    /* G: only ever a render target */
    VkImage g = mkimage(64, 64, 0), m = mkimage(64, 32, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT), u = mkimage(32, 32, 0);
    if (!g || !m || !u) return FAIL("images");
    uint32_t gcrc, mcrc;
    if (render(g, 64, 64, rp, gp, gpl, &gcrc)) return FAIL("render G");
    if (render(m, 64, 32, rp, gp, gpl, &mcrc)) return FAIL("render M");
    char late[32] = "none", other[32] = "none";
    if (!strcmp(mode, "late")) {
        VkImageView lv;
        snprintf(late, sizeof(late), "%d", (int)mkview(g, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, &lv));
    }
    if (!strcmp(mode, "other")) {
        VkImageView ov;
        snprintf(other, sizeof(other), "%d", (int)mkview(m, VK_FORMAT_R8G8B8A8_SRGB, VK_IMAGE_USAGE_SAMPLED_BIT, &ov));
    }

    /* U: written through a STORAGE view */
    VkImageView uv;
    if (mkview(u, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, &uv)) return FAIL("storage view of U");
    VkDescriptorSetLayoutBinding wb = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo wl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &wb};
    VkDescriptorSetLayout wdl;
    if (vkCreateDescriptorSetLayout(dev, &wl, NULL, &wdl)) return FAIL("set layout");
    VkPipelineLayoutCreateInfo cplci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &wdl, 0, NULL};
    VkPipelineLayout cpl;
    if (vkCreatePipelineLayout(dev, &cplci, NULL, &cpl)) return FAIL("compute layout");
    VkComputePipelineCreateInfo cci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, csm, "main", NULL};
    cci.layout = cpl;
    VkPipeline cpipe;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cci, NULL, &cpipe)) return FAIL("compute pipeline");
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    VkDescriptorSet set;
    if (vkCreateDescriptorPool(dev, &dpci, NULL, &dp)) return FAIL("pool");
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &wdl};
    if (vkAllocateDescriptorSets(dev, &dsai, &set)) return FAIL("set");
    VkDescriptorImageInfo dii = {VK_NULL_HANDLE, uv, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii, NULL, NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    void *umap;
    VkBuffer ub = hostbuf(32 * 32 * 4, &umap);
    if (!ub) return FAIL("buffer");
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier tb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, u, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &tb);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpl, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cb, 8, 8, 1);
    to_transfer(u, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    VkBufferImageCopy r = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {32, 32, 1}};
    vkCmdCopyImageToBuffer(cb, u, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ub, 1, &r);
    vkEndCommandBuffer(cb);
    if (submit()) return FAIL("compute submit");
    const uint8_t *t = (const uint8_t *)umap + (1 * 32 + 1) * 4;
    printf("RESULT g=%08x m=%08x u=%u,%u,%u,%u late=%s other=%s\n", gcrc, mcrc, t[0], t[1], t[2], t[3], late, other);
    vkDeviceWaitIdle(dev);
    vkDestroyDevice(dev, NULL);
    return 0;
}
