/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * drawsig_check (RE8 DRAWSIG): frames recorded the way vkd3d-proton records them, two shapes that
 * alternate, for host/drawsig_test.sh. Each frame: a fresh one-time-submit command buffer, a dynamic rendering with pipeline A
 * (even frames) or B (odd frames), one vkCmdDraw and one vkCmdDrawIndirectCount (maxDrawCount 8), ended, a vkCmdDispatchBase,
 * submitted, waited, freed. The indirect buffer offset moves every frame (as vkd3d's upload rings do), so the command SHAPE
 * repeats with two values while the raw bytes differ. Argument 1: frames (default 40). Tier 2 (VKBRIDGE_DRAWSIG=2) reads the GPU's count
 * values: the count buffer is written by vkCmdFillBuffer in each frame before the pass, 3 for frames 0,1 (mod 4) and 0 for 2,3, so a
 * correct read shows both values. Argument 2 'susp': every frame draws in a rendering SUSPENDED and RESUMED in the same command buffer
 * (vkd3d-proton 3.x on tilers), one indirect-count call in each part: nothing may go between the parts, so a snapshot holds both calls.
 * Argument 'two' (arm B mode 3, per-shader barriers): after the pass, a second compute pipeline with a different module (local size
 * 2) is dispatched too, so two compute hashes run, one dispatch each a frame. Live switches (server_live.c): DRAWSIG_LIVE_FILE=<cache
 * dir>/live and DRAWSIG_LIVE_SEQ='K=V|K=V;K=V;...' split the frames into phases (';'), and before each phase the check writes that
 * phase's lines ('|') to the file (a new file renamed over it) and waits 0.6 s (the server looks every 0.25 s): one launch, ABAB.
 * Argument 'bind' (RE Village flicker chain probe / arms W-A..W-E): vkd3d-proton's bindless shape. One
 * descriptor set of two arrays (binding 0: 16 storage buffers = UAVs, binding 1: 16 uniform buffers = SRVs), written in a staging set
 * and copied into the bound one (as CopyDescriptorsSimple does); each heap index lives in ONE array (the other array's element at that
 * index holds an older storage write of buffer Z first, as a reused vkd3d heap slot does). After the pass, chain A (pipeline 1) is
 * dispatched 4 times with push (srv 2k, uav 2k+1): SRV 2k = buffer X[k], UAV 2k+1 = X[k+1], so dispatch k+1 reads what k wrote (3
 * read-after-write edges); chain B (pipeline 2) 4 times with push (srv 8+2k, uav 9+2k): SRV = X[7] (never written), UAV = Y[k] (one
 * each): independent (0 hazards). No barrier and no set bind inside either chain. With 'bindwaw' every chain B dispatch writes Y[0]
 * (write-after-write only, no read of it); with 'bindx' chain B reads X[4] (what chain A's last dispatch wrote: a cross-pipeline
 * read-after-write at B's first dispatch, none inside B).
 * Prints "OK: <n> frames" last.
 */
#include <stdint.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define W 64
#define H 64

static const uint32_t spv_vert[] = {
#include "polygon_vert.inc"
};
static const uint32_t spv_frag[] = {
#include "polygon_frag.inc"
};
/* void main() {} with local_size 1,1,1 */
static const uint32_t spv_comp[] = {0x07230203, 0x00010000, 0, 6,          0,          0x00020011, 1,          0x0003000e, 0,          1,
                                    0x0005000f, 5,          4, 0x6e69616d, 0,          0x00060010, 4,          17,         1,          1,
                                    1,          0x00020013, 2, 0x00030021, 3,          2,          0x00050036, 2,          4,          0,
                                    3,          0x000200f8, 5, 0x000100fd, 0x00010038};
/* the same with local_size 2,1,1: another module, another hash */
static const uint32_t spv_comp2[] = {0x07230203, 0x00010000, 0, 6,          0,          0x00020011, 1,          0x0003000e, 0,          1,
                                     0x0005000f, 5,          4, 0x6e69616d, 0,          0x00060010, 4,          17,         2,          1,
                                     1,          0x00020013, 2, 0x00030021, 3,          2,          0x00050036, 2,          4,          0,
                                     3,          0x000200f8, 5, 0x000100fd, 0x00010038};

/* phase p of DRAWSIG_LIVE_SEQ into DRAWSIG_LIVE_FILE (a new file renamed over it), then 0.6 s for the server's watcher */
static void live_phase(const char *file, const char *seq, int p)
{
    const char *s = seq;
    for (int i = 0; i < p && s; i++) s = strchr(s, ';'), s = s ? s + 1 : NULL;
    if (!s) return;
    size_t n = strcspn(s, ";");
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.new", file);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (size_t i = 0; i < n; i++) fputc(s[i] == '|' ? '\n' : s[i], f);
    fputc('\n', f);
    fclose(f);
    rename(tmp, file);
    usleep(600 * 1000);
}

static PFN_vkGetInstanceProcAddr gipa;
static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceFeatures2);
I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers); I(vkFreeCommandBuffers); I(vkBeginCommandBuffer);
I(vkEndCommandBuffer); I(vkQueueSubmit); I(vkQueueWaitIdle); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements); I(vkAllocateMemory);
I(vkBindBufferMemory); I(vkMapMemory); I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkBindImageMemory); I(vkCreateImageView);
I(vkCreateShaderModule); I(vkCreatePipelineLayout); I(vkCreateGraphicsPipelines); I(vkCreateComputePipelines); I(vkCmdBindPipeline);
I(vkCmdBindVertexBuffers); I(vkCmdDraw); I(vkCmdDrawIndirectCount); I(vkCmdDispatchBase); I(vkCmdPipelineBarrier);
I(vkCmdBeginRendering); I(vkCmdEndRendering); I(vkResetCommandBuffer); I(vkCmdFillBuffer);
I(vkCreateDescriptorSetLayout); I(vkCreateDescriptorPool); I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets);
I(vkCmdBindDescriptorSets); I(vkCmdPushConstants);
#undef I

static uint32_t find_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkBuffer host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b = VK_NULL_HANDLE;
    if (vkCreateBuffer(dev, &bci, NULL, &b)) return VK_NULL_HANDLE;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, b, &r);
    uint32_t t = find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    VkDeviceMemory m;
    if (t == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b, m, 0) || vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map))
        return VK_NULL_HANDLE;
    return b;
}

static VkShaderModule shader(const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(dev, &ci, NULL, &m);
    return m;
}

int main(int argc, char **argv)
{
    int nframes = argc > 1 ? atoi(argv[1]) : 40;
    int susp = 0, dfirst = 0; /* 'susp': a suspended + resumed rendering; 'dfirst': the dispatch recorded BEFORE the pass (arm B mode 2) */
    int two = 0; /* 'two': a second compute pipeline (another module) dispatched after the first (arm B mode 3) */
    int cc = 0; /* 'cc': with 'two', a narrow compute -> compute barrier (SHADER_WRITE -> SHADER_READ) between the two dispatches (WIDEN_CC) */
    int rep = 0; /* 'rep': the first compute pipeline dispatched twice more right after its dispatch, no barrier, no bind (arm B mode 5) */
    int bind = 0; /* 'bind': the bindless chains A (read-after-write) and B (independent), see the top */
    int bindwaw = 0, bindx = 0, bindwhole = 0;
    for (int i = 2; i < argc; i++)
        susp |= !strcmp(argv[i], "susp"), dfirst |= !strcmp(argv[i], "dfirst"), two |= !strcmp(argv[i], "two"), cc |= !strcmp(argv[i], "cc"), rep |= !strcmp(argv[i], "rep"),
            bind |= !strcmp(argv[i], "bind"), bindwaw |= !strcmp(argv[i], "bindwaw"), bindx |= !strcmp(argv[i], "bindx"), bindwhole |= !strcmp(argv[i], "bindwhole");
    if (bind) two = 1;
    const char *live_file = getenv("DRAWSIG_LIVE_FILE"), *live_seq = getenv("DRAWSIG_LIVE_SEQ");
    int nph = 0;
    if (live_file && live_seq && *live_seq) {
        nph = 1;
        for (const char *c = live_seq; *c; c++) nph += *c == ';';
    }
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAIL: no libvulkan\n"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "drawsig_check", 1, "vkd3d", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst)) { printf("FAIL: vkCreateInstance\n"); return 1; }
    VkPhysicalDevice pd;
#define L(name) name = (PFN_##name)gipa(inst, #name)
    L(vkEnumeratePhysicalDevices); L(vkGetPhysicalDeviceProperties); L(vkGetPhysicalDeviceFeatures2); L(vkGetPhysicalDeviceQueueFamilyProperties);
    L(vkGetPhysicalDeviceMemoryProperties); L(vkCreateDevice); L(vkGetDeviceProcAddr);
#undef L
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) { printf("FAIL: no GPU\n"); return 1; }
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    if (!f13.dynamicRendering || !f12.drawIndirectCount) { printf("FAIL: needs dynamicRendering and drawIndirectCount\n"); return 1; }
    uint32_t nq = 8, qfam = 0;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    while (qfam < nq && !((qf[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT))) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceVulkan13Features e13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, NULL};
    e13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceVulkan12Features e12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &e13};
    e12.drawIndirectCount = VK_TRUE;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e12, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAIL: vkCreateDevice\n"); return 1; }
#define D(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    D(vkGetDeviceQueue); D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkFreeCommandBuffers); D(vkBeginCommandBuffer);
    D(vkEndCommandBuffer); D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory);
    D(vkBindBufferMemory); D(vkMapMemory); D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkBindImageMemory); D(vkCreateImageView);
    D(vkCreateShaderModule); D(vkCreatePipelineLayout); D(vkCreateGraphicsPipelines); D(vkCreateComputePipelines); D(vkCmdBindPipeline);
    D(vkCmdBindVertexBuffers); D(vkCmdDraw); D(vkCmdDrawIndirectCount); D(vkCmdDispatchBase); D(vkCmdPipelineBarrier);
    D(vkCmdBeginRendering); D(vkCmdEndRendering); D(vkResetCommandBuffer); D(vkCmdFillBuffer);
    D(vkCreateDescriptorSetLayout); D(vkCreateDescriptorPool); D(vkAllocateDescriptorSets); D(vkUpdateDescriptorSets);
    D(vkCmdBindDescriptorSets); D(vkCmdPushConstants);
#undef D
    VkQueue queue;
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);

    /* target, buffers, pipelines */
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {W, H, 1}, 1, 1,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                            VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    VkImageView view;
    vkCreateImage(dev, &ic, NULL, &img);
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    uint32_t mt = find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) mt = find_type(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt};
    VkDeviceMemory mem;
    vkAllocateMemory(dev, &mai, NULL, &mem);
    vkBindImageMemory(dev, img, mem, 0);
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {0},
                                 {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCreateImageView(dev, &vci, NULL, &view);
    float *vp;
    uint32_t *ip;
    VkBuffer vbuf = host_buffer(256, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, (void **)&vp);
    VkBuffer ibuf = host_buffer(4096, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, (void **)&ip);
    uint32_t *cp;
    VkBuffer cbuf = host_buffer(64, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&cp);
    if (!vbuf || !ibuf || !cbuf) { printf("FAIL: buffers\n"); return 1; }
    static const float tri[6] = {-1, -1, 1, -1, -1, 1};
    memcpy(vp, tri, sizeof(tri));
    for (int i = 0; i < 64; i++) { ip[i * 4] = 3; ip[i * 4 + 1] = 1; ip[i * 4 + 2] = 0; ip[i * 4 + 3] = 0; }
    cp[0] = 4;
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout layout;
    vkCreatePipelineLayout(dev, &plci, NULL, &layout);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, shader(spv_vert, sizeof(spv_vert)), "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, shader(spv_frag, sizeof(spv_frag)), "main", NULL}};
    VkVertexInputBindingDescription bd = {0, 8, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription ad = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &bd, 1, &ad};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vpt = {0, 0, W, H, 0, 1};
    VkRect2D sc = {{0, 0}, {W, H}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vpt, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba};
    VkFormat cfmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &cfmt, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pri, 0, 2, stages, &vi, &ia, NULL, &vps, &rs, &ms, &ds, &cbs,
                                        NULL, layout, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1};
    VkPipeline gpp[2], cpipe;
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &gpp[0])) { printf("FAIL: graphics pipeline A\n"); return 1; }
    rs.cullMode = VK_CULL_MODE_BACK_BIT; /* a second, different pipeline */
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &gpp[1])) { printf("FAIL: graphics pipeline B\n"); return 1; }
    /* 'bind': the compute layout (one set of two arrays + an 8-byte push block), the sets, the buffers */
    VkPipelineLayout clayout = layout;
    VkDescriptorSet gset = VK_NULL_HANDLE;
    if (bind) {
        VkDescriptorSetLayoutBinding lb[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                              {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, lb};
        VkDescriptorSetLayout sl;
        if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &sl)) { printf("FAIL: set layout\n"); return 1; }
        VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
        VkPipelineLayoutCreateInfo cpl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &sl, 1, &pr};
        if (vkCreatePipelineLayout(dev, &cpl, NULL, &clayout)) { printf("FAIL: compute layout\n"); return 1; }
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32}};
        VkDescriptorPoolCreateInfo dpc = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 2, 2, ps};
        VkDescriptorPool dp;
        if (vkCreateDescriptorPool(dev, &dpc, NULL, &dp)) { printf("FAIL: descriptor pool\n"); return 1; }
        VkDescriptorSetLayout sls[2] = {sl, sl};
        VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 2, sls};
        VkDescriptorSet sets[2];
        if (vkAllocateDescriptorSets(dev, &dai, sets)) { printf("FAIL: descriptor sets\n"); return 1; }
        VkDescriptorSet cpu = sets[0];
        gset = sets[1];
        void *m;
        VkBuffer z = host_buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &m), xb[8], yb[4];
        for (int i = 0; i < 8; i++) xb[i] = host_buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &m);
        if (!bindwhole)
            for (int i = 0; i < 4; i++) yb[i] = host_buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &m);
        else { /* 'bindwhole': the four Y buffers placed on ONE allocation, one after another, named with VK_WHOLE_SIZE */
            VkBufferCreateInfo yci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                      VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
            VkMemoryRequirements yr = {0};
            for (int i = 0; i < 4; i++) vkCreateBuffer(dev, &yci, NULL, &yb[i]);
            vkGetBufferMemoryRequirements(dev, yb[0], &yr);
            VkDeviceSize stride = (256 + yr.alignment - 1) / yr.alignment * yr.alignment;
            VkMemoryAllocateInfo yai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, stride * 4, find_type(yr.memoryTypeBits, 0)};
            VkDeviceMemory ym;
            if (vkAllocateMemory(dev, &yai, NULL, &ym)) { printf("FAIL: shared memory\n"); return 1; }
            for (int i = 0; i < 4; i++) vkBindBufferMemory(dev, yb[i], ym, stride * (VkDeviceSize)i);
        }
        VkDescriptorBufferInfo bi[16];
        for (int i = 0; i < 16; i++) bi[i] = (VkDescriptorBufferInfo){z, 0, 256};
        VkWriteDescriptorSet wz = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cpu, 0, 0, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, bi, NULL};
        vkUpdateDescriptorSets(dev, 1, &wz, 0, NULL); /* the older writes: every storage element = Z */
        VkWriteDescriptorSet ws[16];
        VkDescriptorBufferInfo wi[16];
        uint32_t nws = 0;
        for (uint32_t k = 0; k < 4; k++) {
            wi[nws] = (VkDescriptorBufferInfo){xb[k], 0, 256}; /* chain A: SRV 2k = X[k] */
            ws[nws] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cpu, 1, 2 * k, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &wi[nws], NULL};
            nws++;
            wi[nws] = (VkDescriptorBufferInfo){xb[k + 1], 0, 256}; /* UAV 2k+1 = X[k+1] */
            ws[nws] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cpu, 0, 2 * k + 1, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &wi[nws], NULL};
            nws++;
            wi[nws] = (VkDescriptorBufferInfo){xb[bindx ? 4 : 7], 0, 256}; /* chain B: SRV 8+2k = X[7] (bindx: X[4]) */
            ws[nws] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cpu, 1, 8 + 2 * k, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &wi[nws], NULL};
            nws++;
            wi[nws] = (VkDescriptorBufferInfo){yb[bindwaw ? 0 : k], 0, bindwhole ? VK_WHOLE_SIZE : 256}; /* UAV 9+2k = Y[k] (bindwaw: Y[0]) */
            ws[nws] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cpu, 0, 9 + 2 * k, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &wi[nws], NULL};
            nws++;
        }
        vkUpdateDescriptorSets(dev, nws, ws, 0, NULL);
        /* into the bound set: all 16 storage elements, then the 8 even uniform ones (newer: the live descriptor of those slots) */
        VkCopyDescriptorSet cps[9];
        cps[0] = (VkCopyDescriptorSet){VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, cpu, 0, 0, gset, 0, 0, 16};
        for (uint32_t k = 0; k < 8; k++) cps[1 + k] = (VkCopyDescriptorSet){VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, cpu, 1, 2 * k, gset, 1, 2 * k, 1};
        vkUpdateDescriptorSets(dev, 0, NULL, 9, cps);
    }
    VkComputePipelineCreateInfo cci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                       {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                                        shader(spv_comp, sizeof(spv_comp)), "main", NULL},
                                       clayout, VK_NULL_HANDLE, -1};
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cci, NULL, &cpipe)) { printf("FAIL: compute pipeline\n"); return 1; }
    VkPipeline cpipe2 = VK_NULL_HANDLE;
    if (two) {
        cci.stage.module = shader(spv_comp2, sizeof(spv_comp2));
        if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cci, NULL, &cpipe2)) { printf("FAIL: compute pipeline 2\n"); return 1; }
    }

    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    int frames = 0;
    for (int f = 0; f < nframes; f++) {
        if (nph && f * nph % nframes < nph) live_phase(live_file, live_seq, f * nph / nframes); /* the first frame of each phase */
        vkAllocateCommandBuffers(dev, &cai, &cb);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
        vkBeginCommandBuffer(cb, &bi);
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                  {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        vkCmdFillBuffer(cb, cbuf, 0, 4, (f & 2) ? 0u : 3u); /* the GPU writes this frame's count: 3, 3, 0, 0, ... */
        VkMemoryBarrier cm = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0, 1, &cm, 0, NULL, 0, NULL);
        VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, view, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                        VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, susp ? VK_RENDERING_SUSPENDING_BIT : 0, {{0, 0}, {W, H}}, 1, 0, 1, &ca, NULL, NULL};
        VkDeviceSize off = 0;
        if (dfirst) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
            vkCmdDispatchBase(cb, 0, 0, 0, 2, 1, 1);
        }
        vkCmdBeginRendering(cb, &ri);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gpp[f & 1]);
        vkCmdBindVertexBuffers(cb, 0, 1, &vbuf, &off);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdDrawIndirectCount(cb, ibuf, (VkDeviceSize)(f % 32) * 16, cbuf, 0, 8, 16); /* the offset moves like an upload ring */
        if (susp) {
            /* the rendering so far is suspended and resumed right away: nothing may be recorded between the parts */
            vkCmdEndRendering(cb);
            VkRenderingInfo r2 = ri;
            r2.flags = VK_RENDERING_RESUMING_BIT;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            vkCmdBeginRendering(cb, &r2);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gpp[f & 1]);
            vkCmdBindVertexBuffers(cb, 0, 1, &vbuf, &off);
            vkCmdDrawIndirectCount(cb, ibuf, 0, cbuf, 0, 8, 16);
        }
        vkCmdEndRendering(cb);
        if (bind) {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, clayout, 0, 1, &gset, 0, NULL);
            for (int c = 0; c < 2; c++) {
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c ? cpipe2 : cpipe);
                for (uint32_t k = 0; k < 4; k++) {
                    uint32_t pc[2] = {8u * c + 2 * k, 8u * c + 2 * k + 1};
                    vkCmdPushConstants(cb, clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
                    vkCmdDispatchBase(cb, 0, 0, 0, 1 + k, 1, 1);
                }
            }
        } else if (!dfirst) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
            vkCmdDispatchBase(cb, 0, 0, 0, 2, 1, 1);
            if (rep) vkCmdDispatchBase(cb, 0, 0, 0, 2, 1, 1), vkCmdDispatchBase(cb, 0, 0, 0, 2, 1, 1);
            if (two) {
                if (cc) {
                    VkMemoryBarrier nb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
                    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &nb, 0, NULL, 0, NULL);
                }
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe2);
                vkCmdDispatchBase(cb, 0, 0, 0, 1, 1, 1);
            }
        }
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);
        vkFreeCommandBuffers(dev, pool, 1, &cb);
        frames++;
        usleep(5000);
    }
    printf("OK: %d frames\n", frames);
    return 0;
}
