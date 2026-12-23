/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * tessstandin_check: creates graphics pipelines from SPIR-V files the way a D3D12 game's tessellated draws reach the bridge
 * (vkd3d-proton: VS + TCS + TES, with or without a fragment stage, a patch list of 3 control points), for
 * host/tessstandin_test.sh. The pipeline layout is made from the stages' own descriptor bindings (set, binding, kind; runtime
 * arrays get 64 descriptors) and a 128-byte push constant range; vertex attributes from the vertex stage's inputs.
 *   tessstandin_check game DIR P [P...]   for each P: DIR/P-vs.spv, DIR/P-tcs.spv, DIR/P-tes.spv and DIR/P-fs.spv if it exists:
 *                                         'RESULT game P <VkResult>'
 *   ... then (every mode) 'RESULT plain <VkResult>': a plain VS + FS pipeline (no tessellation), and with --marked first the same
 *   pipeline with the vertex stage marked for the host crash imitation (specialization constant 0x7E57C0DE): 'RESULT marked <r>'
 * Exit 0 when it ran to the end (the results are the script's to judge).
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
static const uint32_t frag_spv[] = {
#include "w3tess_frag.inc"
};

#define MAXB 64
typedef struct {
    uint32_t set, binding;
    VkDescriptorType type;
    uint32_t count;
} bind_t;
static bind_t binds[MAXB];
static int nbinds;
typedef struct {
    uint32_t loc;
    VkFormat fmt;
} attr_t;
static attr_t attrs[16];
static int nattrs;

static uint32_t *load(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *p = malloc(n > 0 ? (size_t)n : 4);
    if (!p || n <= 0 || fread(p, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(p);
        return NULL;
    }
    fclose(f);
    *size = (size_t)n;
    return p;
}

/* the instruction defining id (word index), or 0 */
static size_t def_of(const uint32_t *c, size_t nw, uint32_t id)
{
    for (size_t i = 5; i < nw;) {
        uint32_t op = c[i] & 0xffff, wc = c[i] >> 16;
        if (!wc) break;
        if ((op == 21 || op == 22 || op == 23 || op == 25 || op == 26 || op == 27 || op == 28 || op == 29 || op == 30 || op == 32) &&
            wc >= 2 && c[i + 1] == id)
            return i;
        if (op == 59 && wc >= 3 && c[i + 2] == id) return i;
        i += wc;
    }
    return 0;
}

static int64_t deco(const uint32_t *c, size_t nw, uint32_t id, uint32_t d)
{
    for (size_t i = 5; i < nw;) {
        uint32_t op = c[i] & 0xffff, wc = c[i] >> 16;
        if (!wc) break;
        if (op == 71 && wc >= 3 && c[i + 1] == id && c[i + 2] == d) return wc >= 4 ? c[i + 3] : 0;
        i += wc;
    }
    return -1;
}

static void add_bind(uint32_t set, uint32_t b, VkDescriptorType t, uint32_t count)
{
    for (int i = 0; i < nbinds; i++)
        if (binds[i].set == set && binds[i].binding == b) return; /* aliased (vkd3d: typed views of one heap): the first kind */
    if (nbinds < MAXB) binds[nbinds++] = (bind_t){set, b, t, count};
}

/* the module's descriptor bindings and (vertex stage) its inputs */
static void scan(const uint32_t *c, size_t size, int vertex)
{
    size_t nw = size / 4;
    for (size_t i = 5; i < nw;) {
        uint32_t op = c[i] & 0xffff, wc = c[i] >> 16;
        if (!wc) break;
        if (op == 59 && wc >= 4) {
            uint32_t ptr = c[i + 1], id = c[i + 2], sc = c[i + 3];
            size_t pd = def_of(c, nw, ptr);
            uint32_t ty = pd ? c[pd + 3] : 0;
            int64_t set = deco(c, nw, id, 34), b = deco(c, nw, id, 33);
            if (set >= 0 && b >= 0) {
                uint32_t count = 1;
                size_t td = def_of(c, nw, ty);
                while (td && ((c[td] & 0xffff) == 28 || (c[td] & 0xffff) == 29)) {
                    count = 64;
                    ty = c[td + 2];
                    td = def_of(c, nw, ty);
                }
                VkDescriptorType t = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                uint32_t top = td ? c[td] & 0xffff : 0;
                if (sc == 12) t = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                else if (sc == 2) t = deco(c, nw, ty, 3) >= 0 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                else if (top == 25) { /* OpTypeImage: id, sampled type, dim, depth, arrayed, ms, sampled, format */
                    int buf = c[td + 3] == 5, storage = c[td + 7] == 2;
                    t = buf ? (storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER)
                            : (storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
                } else if (top == 26) t = VK_DESCRIPTOR_TYPE_SAMPLER;
                else if (top == 27) t = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                add_bind((uint32_t)set, (uint32_t)b, t, count);
            }
            int64_t loc = deco(c, nw, id, 30);
            if (vertex && sc == 1 && loc >= 0 && nattrs < 16) {
                size_t td = def_of(c, nw, ty);
                uint32_t n = 1, base = ty;
                if (td && (c[td] & 0xffff) == 23) n = c[td + 3], base = c[td + 2];
                size_t bd = def_of(c, nw, base);
                int fl = bd && (c[bd] & 0xffff) == 22, sg = bd && (c[bd] & 0xffff) == 21 && c[bd + 3];
                static const VkFormat ff[4] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
                static const VkFormat fi[4] = {VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT};
                static const VkFormat fu[4] = {VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT};
                if (n >= 1 && n <= 4) attrs[nattrs++] = (attr_t){(uint32_t)loc, fl ? ff[n - 1] : sg ? fi[n - 1] : fu[n - 1]};
            }
        }
        i += wc;
    }
}

int main(int argc, char **argv)
{
    int marked = 0, a = 1;
    if (a < argc && !strcmp(argv[a], "--marked")) marked = 1, a++;
    const char *mode = a < argc ? argv[a++] : "plain";
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL: no libvulkan.so.1\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "tessstandin_check", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAIL: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceFeatures2);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAIL: no physical device\n");
        return 1;
    }
    /* every feature the device has (vkd3d-proton turns on what the shaders need: descriptor indexing, buffer addresses, ...) */
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    f12.bufferDeviceAddressCaptureReplay = VK_FALSE;
    f12.bufferDeviceAddressMultiDevice = VK_FALSE;
    f13.robustImageAccess = VK_FALSE;
    f2.features.robustBufferAccess = VK_FALSE;
    if (!f2.features.tessellationShader) {
        printf("SKIP: no tessellationShader\n");
        return 0;
    }
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci};
    VkDevice dev;
    VkResult dr = vkCreateDevice(pd, &dci, NULL, &dev);
    if (dr) {
        printf("FAIL: device (%d)\n", dr);
        return 1;
    }
#define GD(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkCreateRenderPass); GD(vkCreateShaderModule); GD(vkDestroyShaderModule); GD(vkCreatePipelineLayout); GD(vkDestroyPipelineLayout);
    GD(vkCreateDescriptorSetLayout); GD(vkDestroyDescriptorSetLayout); GD(vkCreateGraphicsPipelines); GD(vkDestroyPipeline);
    GD(vkDestroyDevice);
    VkAttachmentDescription at = {0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar};
    VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &at, 1, &sp};
    VkRenderPass rp;
    vkCreateRenderPass(dev, &rpi, NULL, &rp);

    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST};
    VkPipelineTessellationStateCreateInfo ts = {VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, NULL, 0, 3};
    VkViewport vp = {0, 0, 16, 16, 0, 1};
    VkRect2D sc = {{0, 0}, {16, 16}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, 0, 1, &cba};

    if (!strcmp(mode, "game") && a < argc) {
        const char *dir = argv[a++];
        for (; a < argc; a++) {
            static const char *const sfx[4] = {"vs", "tcs", "tes", "fs"};
            static const VkShaderStageFlagBits bits[4] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                                                           VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
            VkPipelineShaderStageCreateInfo st[4];
            VkShaderModule mods[4] = {0};
            uint32_t ns = 0;
            nbinds = 0, nattrs = 0;
            int bad = 0;
            for (int s = 0; s < 4; s++) {
                char path[1024];
                snprintf(path, sizeof(path), "%s/%s-%s.spv", dir, argv[a], sfx[s]);
                size_t size = 0;
                uint32_t *code = load(path, &size);
                if (!code) {
                    if (s < 3) bad = 1, fprintf(stderr, "no %s\n", path);
                    continue;
                }
                scan(code, size, s == 0);
                VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
                VkResult mr = vkCreateShaderModule(dev, &smci, NULL, &mods[ns]);
                if (mr) bad = 1, fprintf(stderr, "module %s: %d\n", path, mr);
                free(code);
                st[ns] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, bits[s], mods[ns], "main", NULL};
                ns++;
            }
            if (bad) {
                printf("RESULT game %s nofiles\n", argv[a]);
                continue;
            }
            VkDescriptorSetLayout sl[4] = {0};
            for (uint32_t set = 0; set < 4; set++) {
                VkDescriptorSetLayoutBinding lb[MAXB];
                uint32_t nb = 0;
                for (int i = 0; i < nbinds; i++)
                    if (binds[i].set == set)
                        lb[nb++] = (VkDescriptorSetLayoutBinding){binds[i].binding, binds[i].type, binds[i].count, VK_SHADER_STAGE_ALL, NULL};
                VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, nb, lb};
                vkCreateDescriptorSetLayout(dev, &dl, NULL, &sl[set]);
            }
            VkPushConstantRange pcr = {VK_SHADER_STAGE_ALL, 0, 128};
            VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 4, sl, 1, &pcr};
            VkPipelineLayout pl;
            vkCreatePipelineLayout(dev, &pli, NULL, &pl);
            VkVertexInputBindingDescription vb = {0, 64, VK_VERTEX_INPUT_RATE_VERTEX};
            VkVertexInputAttributeDescription va[16];
            for (int i = 0; i < nattrs; i++) va[i] = (VkVertexInputAttributeDescription){attrs[i].loc, 0, attrs[i].fmt, 0};
            VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, nattrs ? 1 : 0, &vb,
                                                        (uint32_t)nattrs, va};
            VkGraphicsPipelineCreateInfo gpi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, ns, st, &vin, &ia, &ts, &vps, &rs, &ms, NULL,
                                                &cb, NULL, pl, rp, 0};
            VkPipeline pipe = VK_NULL_HANDLE;
            VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &pipe);
            printf("RESULT game %s %d\n", argv[a], r);
            fflush(stdout);
            if (pipe) vkDestroyPipeline(dev, pipe, NULL);
            vkDestroyPipelineLayout(dev, pl, NULL);
            for (int s = 0; s < 4; s++) vkDestroyDescriptorSetLayout(dev, sl[s], NULL);
            for (uint32_t s = 0; s < ns; s++) vkDestroyShaderModule(dev, mods[s], NULL);
        }
    }

    /* a plain VS + FS pipeline (no tessellation); --marked: first with its vertex stage marked */
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout pl;
    vkCreatePipelineLayout(dev, &pli, NULL, &pl);
    VkShaderModuleCreateInfo vci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(vert_spv), vert_spv};
    VkShaderModuleCreateInfo fci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(frag_spv), frag_spv};
    VkShaderModule vm, fm;
    vkCreateShaderModule(dev, &vci, NULL, &vm);
    vkCreateShaderModule(dev, &fci, NULL, &fm);
    uint32_t specv = 1;
    VkSpecializationMapEntry me = {0x7E57C0DEu, 0, 4};
    VkSpecializationInfo si = {1, &me, 4, &specv};
    VkPipelineVertexInputStateCreateInfo vin0 = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia0 = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    for (int k = marked ? 0 : 1; k < 2; k++) {
        VkPipelineShaderStageCreateInfo st[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", k ? NULL : &si},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main", NULL}};
        VkGraphicsPipelineCreateInfo gpi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, st, &vin0, &ia0, NULL, &vps, &rs, &ms, NULL,
                                            &cb, NULL, pl, rp, 0};
        VkPipeline pipe = VK_NULL_HANDLE;
        VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &pipe);
        printf("RESULT %s %d\n", k ? "plain" : "marked", r);
        fflush(stdout);
        if (pipe) vkDestroyPipeline(dev, pipe, NULL);
    }
    vkDestroyDevice(dev, NULL);
    printf("DONE\n");
    return 0;
}
