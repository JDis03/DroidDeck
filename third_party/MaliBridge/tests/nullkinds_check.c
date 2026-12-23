/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * nullkinds_check: two kinds of null descriptor nulldesc_check does not write, on a driver without
 * nullDescriptor (Mali r44; on the host VKBRIDGE_FAKE_MISSING=robustness2, mali_env.sh):
 *  - texel buffer views of every numeric class (a float samplerBuffer, a uint, a sint and a float
 *    readonly imageBuffer), written null and read by a compute dispatch: all four read 0. Where the
 *    server makes a stand-in it must match the binding's class (server_nulldesc.c: R8G8B8A8_UNORM for
 *    float, R32_UINT, R32_SINT; the view format is not visible to the shader on a desktop driver, so
 *    host/run_tests.sh reads the server's "null descriptor stand-in made: texel buffer, <class>" lines);
 *  - an INPUT_ATTACHMENT descriptor written null for a fragment shader declaring a uint subpass input
 *    (the server makes a 2D uint stand-in with input attachment usage: "stand-in made: 2D, uint
 *    (input attachment)"). No draw is made: the descriptor write is what the server rewrites.
 * Prints PASS/FAIL per step and "OK: ..." / "FAILED: ..." last.
 *
 *   cc -O2 -Wall -Ithird_party/Vulkan-Headers-1.4.341/include -Icommon -Icommon/gen -Itests \
 *      -o host/out/nullkinds_check tests/nullkinds_check.c -ldl          (from the repository root)
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Written with a small SPIR-V 1.0 builder (no glslc on the build host); the same as:
 *   layout(local_size_x = 1) in;
 *   layout(set = 0, binding = 0) uniform samplerBuffer tf;
 *   layout(set = 0, binding = 1) uniform usamplerBuffer tu;
 *   layout(set = 0, binding = 2) uniform isamplerBuffer ti;
 *   layout(set = 0, binding = 3, r32f) uniform readonly imageBuffer sf;
 *   layout(set = 1, binding = 0, std430) buffer O { uint o[]; };
 *   void main() { o[0] = floatBitsToUint(texelFetch(tf, 0).x); o[1] = texelFetch(tu, 0).x;
 *                 o[2] = uint(texelFetch(ti, 0).x); o[3] = floatBitsToUint(imageLoad(sf, 0).x); }
 * the vertex shader writes gl_Position = vec4(0); the fragment shader:
 *   layout(input_attachment_index = 0, set = 0, binding = 0) uniform usubpassInput in0;
 *   layout(location = 0) out uvec4 o;  void main() { o = subpassLoad(in0); } */
static const uint32_t spv_nk_comp[] = {
    0x07230203,0x00010000,0x00000000,0x00000034,0x00000000,0x00020011,
    0x00000001,0x00020011,0x0000002e,0x00020011,0x0000002f,0x0003000e,
    0x00000000,0x00000001,0x0005000f,0x00000005,0x00000001,0x6e69616d,
    0x00000000,0x00060010,0x00000001,0x00000011,0x00000001,0x00000001,
    0x00000001,0x00040047,0x00000012,0x00000022,0x00000000,0x00040047,
    0x00000012,0x00000021,0x00000000,0x00040047,0x00000013,0x00000022,
    0x00000000,0x00040047,0x00000013,0x00000021,0x00000001,0x00040047,
    0x00000014,0x00000022,0x00000000,0x00040047,0x00000014,0x00000021,
    0x00000002,0x00040047,0x00000015,0x00000022,0x00000000,0x00040047,
    0x00000015,0x00000021,0x00000003,0x00040047,0x00000016,0x00000006,
    0x00000004,0x00030047,0x00000017,0x00000003,0x00050048,0x00000017,
    0x00000000,0x00000023,0x00000000,0x00040047,0x0000001a,0x00000022,
    0x00000001,0x00040047,0x0000001a,0x00000021,0x00000000,0x00020013,
    0x00000002,0x00030021,0x00000003,0x00000002,0x00040015,0x00000004,
    0x00000020,0x00000000,0x00040015,0x00000005,0x00000020,0x00000001,
    0x00030016,0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,
    0x00000004,0x00040017,0x00000008,0x00000004,0x00000004,0x00040017,
    0x00000009,0x00000005,0x00000004,0x00090019,0x0000000a,0x00000006,
    0x00000005,0x00000000,0x00000000,0x00000000,0x00000001,0x00000000,
    0x00090019,0x0000000b,0x00000004,0x00000005,0x00000000,0x00000000,
    0x00000000,0x00000001,0x00000000,0x00090019,0x0000000c,0x00000005,
    0x00000005,0x00000000,0x00000000,0x00000000,0x00000001,0x00000000,
    0x00090019,0x0000000d,0x00000006,0x00000005,0x00000000,0x00000000,
    0x00000000,0x00000002,0x00000003,0x00040020,0x0000000e,0x00000000,
    0x0000000a,0x00040020,0x0000000f,0x00000000,0x0000000b,0x00040020,
    0x00000010,0x00000000,0x0000000c,0x00040020,0x00000011,0x00000000,
    0x0000000d,0x0003001d,0x00000016,0x00000004,0x0003001e,0x00000017,
    0x00000016,0x00040020,0x00000018,0x00000002,0x00000017,0x00040020,
    0x00000019,0x00000002,0x00000004,0x0004003b,0x0000000e,0x00000012,
    0x00000000,0x0004003b,0x0000000f,0x00000013,0x00000000,0x0004003b,
    0x00000010,0x00000014,0x00000000,0x0004003b,0x00000011,0x00000015,
    0x00000000,0x0004003b,0x00000018,0x0000001a,0x00000002,0x0004002b,
    0x00000005,0x0000001b,0x00000000,0x0004002b,0x00000005,0x0000001c,
    0x00000001,0x0004002b,0x00000005,0x0000001d,0x00000002,0x0004002b,
    0x00000005,0x0000001e,0x00000003,0x0004002b,0x00000005,0x0000001f,
    0x00000004,0x00050036,0x00000002,0x00000001,0x00000000,0x00000003,
    0x000200f8,0x00000020,0x0004003d,0x0000000a,0x00000021,0x00000012,
    0x0005005f,0x00000007,0x00000022,0x00000021,0x0000001b,0x00050051,
    0x00000006,0x00000023,0x00000022,0x00000000,0x0004007c,0x00000004,
    0x00000024,0x00000023,0x00060041,0x00000019,0x00000025,0x0000001a,
    0x0000001b,0x0000001b,0x0003003e,0x00000025,0x00000024,0x0004003d,
    0x0000000b,0x00000026,0x00000013,0x0005005f,0x00000008,0x00000027,
    0x00000026,0x0000001b,0x00050051,0x00000004,0x00000028,0x00000027,
    0x00000000,0x00060041,0x00000019,0x00000029,0x0000001a,0x0000001b,
    0x0000001c,0x0003003e,0x00000029,0x00000028,0x0004003d,0x0000000c,
    0x0000002a,0x00000014,0x0005005f,0x00000009,0x0000002b,0x0000002a,
    0x0000001b,0x00050051,0x00000005,0x0000002c,0x0000002b,0x00000000,
    0x0004007c,0x00000004,0x0000002d,0x0000002c,0x00060041,0x00000019,
    0x0000002e,0x0000001a,0x0000001b,0x0000001d,0x0003003e,0x0000002e,
    0x0000002d,0x0004003d,0x0000000d,0x0000002f,0x00000015,0x00050062,
    0x00000007,0x00000030,0x0000002f,0x0000001b,0x00050051,0x00000006,
    0x00000031,0x00000030,0x00000000,0x0004007c,0x00000004,0x00000032,
    0x00000031,0x00060041,0x00000019,0x00000033,0x0000001a,0x0000001b,
    0x0000001e,0x0003003e,0x00000033,0x00000032,0x000100fd,0x00010038,
};

static const uint32_t spv_nk_vert[] = {
    0x07230203,0x00010000,0x00000000,0x0000000b,0x00000000,0x00020011,
    0x00000001,0x0003000e,0x00000000,0x00000001,0x0006000f,0x00000000,
    0x00000001,0x6e69616d,0x00000000,0x00000007,0x00040047,0x00000007,
    0x0000000b,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,
    0x00000002,0x00030016,0x00000004,0x00000020,0x00040017,0x00000005,
    0x00000004,0x00000004,0x00040020,0x00000006,0x00000003,0x00000005,
    0x0004003b,0x00000006,0x00000007,0x00000003,0x0004002b,0x00000004,
    0x00000008,0x00000000,0x0007002c,0x00000005,0x00000009,0x00000008,
    0x00000008,0x00000008,0x00000008,0x00050036,0x00000002,0x00000001,
    0x00000000,0x00000003,0x000200f8,0x0000000a,0x0003003e,0x00000007,
    0x00000009,0x000100fd,0x00010038,
};

static const uint32_t spv_nk_frag_u[] = {
    0x07230203,0x00010000,0x00000000,0x00000012,0x00000000,0x00020011,
    0x00000001,0x00020011,0x00000028,0x0003000e,0x00000000,0x00000001,
    0x0006000f,0x00000004,0x00000001,0x6e69616d,0x00000000,0x0000000c,
    0x00030010,0x00000001,0x00000007,0x00040047,0x0000000a,0x00000022,
    0x00000000,0x00040047,0x0000000a,0x00000021,0x00000000,0x00040047,
    0x0000000a,0x0000002b,0x00000000,0x00040047,0x0000000c,0x0000001e,
    0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,
    0x00040015,0x00000004,0x00000020,0x00000000,0x00040015,0x00000005,
    0x00000020,0x00000001,0x00040017,0x00000006,0x00000005,0x00000002,
    0x00040017,0x00000007,0x00000004,0x00000004,0x00090019,0x00000008,
    0x00000004,0x00000006,0x00000000,0x00000000,0x00000000,0x00000002,
    0x00000000,0x00040020,0x00000009,0x00000000,0x00000008,0x0004003b,
    0x00000009,0x0000000a,0x00000000,0x00040020,0x0000000b,0x00000003,
    0x00000007,0x0004003b,0x0000000b,0x0000000c,0x00000003,0x0004002b,
    0x00000005,0x0000000e,0x00000000,0x0005002c,0x00000006,0x0000000d,
    0x0000000e,0x0000000e,0x00050036,0x00000002,0x00000001,0x00000000,
    0x00000003,0x000200f8,0x0000000f,0x0004003d,0x00000008,0x00000010,
    0x0000000a,0x00050062,0x00000007,0x00000011,0x00000010,0x0000000d,
    0x0003003e,0x0000000c,0x00000011,0x000100fd,0x00010038,
};


static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mp;
static int failures, checks;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceFeatures2); I(vkGetPhysicalDeviceQueueFamilyProperties);
I(vkGetPhysicalDeviceMemoryProperties); I(vkEnumerateDeviceExtensionProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
I(vkDestroyInstance); I(vkDestroyDevice); I(vkGetDeviceQueue); I(vkCreateCommandPool); I(vkAllocateCommandBuffers);
I(vkBeginCommandBuffer); I(vkEndCommandBuffer); I(vkQueueSubmit); I(vkQueueWaitIdle); I(vkCreateBuffer); I(vkGetBufferMemoryRequirements);
I(vkAllocateMemory); I(vkBindBufferMemory); I(vkMapMemory); I(vkCreateShaderModule); I(vkCreateDescriptorSetLayout);
I(vkCreatePipelineLayout); I(vkCreateComputePipelines); I(vkCreateGraphicsPipelines); I(vkCreateRenderPass); I(vkCreateDescriptorPool);
I(vkAllocateDescriptorSets); I(vkUpdateDescriptorSets); I(vkCmdBindPipeline); I(vkCmdBindDescriptorSets); I(vkCmdDispatch);
#undef I

static void check(int ok, const char *what, const char *detail)
{
    checks++;
    if (!ok) failures++;
    printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail && *detail ? ": " : "", detail ? detail : "");
    fflush(stdout);
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL loader: %s\n", dlerror());
        return 2;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-nullkinds", 1, "vkbridge", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        check(0, "instance", NULL);
        return 1;
    }
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceFeatures2); G(vkGetPhysicalDeviceQueueFamilyProperties);
    G(vkGetPhysicalDeviceMemoryProperties); G(vkEnumerateDeviceExtensionProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) {
        check(0, "physical device", "none");
        return 1;
    }
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof(*ep));
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
    int has_r2 = 0;
    for (uint32_t i = 0; i < ne; i++)
        if (!strcmp(ep[i].extensionName, "VK_EXT_robustness2")) has_r2 = 1;
    VkPhysicalDeviceRobustness2FeaturesEXT r2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, has_r2 ? &r2 : NULL};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    if (!has_r2 || !r2.nullDescriptor) {
        printf("OK: skipped (no nullDescriptor)\n");
        return 0;
    }
    const char *exts[1] = {"VK_EXT_robustness2"};
    VkPhysicalDeviceRobustness2FeaturesEXT er2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    er2.nullDescriptor = VK_TRUE;
    VkPhysicalDeviceFeatures2 ef = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &er2};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 16, qfam;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if ((qp[qfam].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) == (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT)) break;
    if (qfam == nq) {
        printf("OK: skipped (no graphics+compute queue)\n");
        return 0;
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &ef, 0, 1, &qci, 0, NULL, 1, exts, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        check(0, "device", NULL);
        return 1;
    }
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkDestroyDevice); G(vkGetDeviceQueue); G(vkCreateCommandPool); G(vkAllocateCommandBuffers); G(vkBeginCommandBuffer);
    G(vkEndCommandBuffer); G(vkQueueSubmit); G(vkQueueWaitIdle); G(vkCreateBuffer); G(vkGetBufferMemoryRequirements); G(vkAllocateMemory);
    G(vkBindBufferMemory); G(vkMapMemory); G(vkCreateShaderModule); G(vkCreateDescriptorSetLayout); G(vkCreatePipelineLayout);
    G(vkCreateComputePipelines); G(vkCreateGraphicsPipelines); G(vkCreateRenderPass); G(vkCreateDescriptorPool);
    G(vkAllocateDescriptorSets); G(vkUpdateDescriptorSets); G(vkCmdBindPipeline); G(vkCmdBindDescriptorSets); G(vkCmdDispatch);
#undef G
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPool cpool;
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    vkCreateCommandPool(dev, &pci, NULL, &cpool);

    /* The output buffer, host-visible and coherent, filled with a pattern a read must overwrite. */
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer out;
    VkMemoryRequirements req;
    VkDeviceMemory mem;
    uint32_t *o = NULL;
    int ok = !vkCreateBuffer(dev, &bci, NULL, &out);
    if (ok) vkGetBufferMemoryRequirements(dev, out, &req);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, ok ? req.size : 0,
                                ok ? mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : 0};
    ok = ok && mai.memoryTypeIndex != UINT32_MAX && !vkAllocateMemory(dev, &mai, NULL, &mem) && !vkBindBufferMemory(dev, out, mem, 0) &&
         !vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&o);
    check(ok, "output buffer", NULL);
    if (!ok) return 1;
    for (int i = 0; i < 16; i++) o[i] = 0xdeadbeef;

    /* ---- texel buffers: set 0 = 3 uniform + 1 storage texel buffer bindings, set 1 = the output */
    VkDescriptorSetLayoutBinding tb[4], ob = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    for (int i = 0; i < 4; i++)
        tb[i] = (VkDescriptorSetLayoutBinding){(uint32_t)i, i < 3 ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1,
                                               VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 4, tb};
    VkDescriptorSetLayoutCreateInfo olci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &ob};
    VkDescriptorSetLayout L[2];
    ok = !vkCreateDescriptorSetLayout(dev, &lci, NULL, &L[0]) && !vkCreateDescriptorSetLayout(dev, &olci, NULL, &L[1]);
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_nk_comp), spv_nk_comp};
    VkShaderModule sm;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 2, L, 0, NULL};
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ok = ok && !vkCreateShaderModule(dev, &smci, NULL, &sm) && !vkCreatePipelineLayout(dev, &plci, NULL, &pl);
    cpci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL};
    cpci.layout = pl;
    ok = ok && !vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe);
    check(ok, "texel buffer layouts and compute pipeline", NULL);
    if (!ok) return 1;
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 2, 3, ps};
    VkDescriptorPool pool;
    VkDescriptorSet S[2];
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 2, L};
    ok = !vkCreateDescriptorPool(dev, &dpci, NULL, &pool) && (dsai.descriptorPool = pool) && !vkAllocateDescriptorSets(dev, &dsai, S);
    check(ok, "texel buffer descriptor sets", NULL);
    if (!ok) return 1;
    VkBufferView nullv[4] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDescriptorBufferInfo bi = {out, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[5];
    for (int i = 0; i < 4; i++)
        w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, S[0], (uint32_t)i, 0, 1, tb[i].descriptorType, NULL, NULL, &nullv[i]};
    w[4] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, S[1], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi, NULL};
    vkUpdateDescriptorSets(dev, 5, w, 0, NULL);
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    ok = !vkAllocateCommandBuffers(dev, &cai, &cb) && !vkBeginCommandBuffer(cb, &cbi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 2, S, 0, NULL);
    vkCmdDispatch(cb, 1, 1, 1);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    ok = ok && !vkEndCommandBuffer(cb) && !vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) && !vkQueueWaitIdle(queue);
    char d[160];
    snprintf(d, sizeof(d), "float %08x, uint %08x, sint %08x, float storage %08x", o[0], o[1], o[2], o[3]);
    check(ok && !o[0] && !o[1] && !o[2] && !o[3], "null texel buffers of four classes read 0", d);

    /* ---- an input attachment written null */
    VkDescriptorSetLayoutBinding ib = {0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo ilci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &ib};
    VkDescriptorSetLayout IL;
    VkPipelineLayout ipl;
    VkPipelineLayoutCreateInfo iplci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &IL, 0, NULL};
    ok = !vkCreateDescriptorSetLayout(dev, &ilci, NULL, &IL) && !vkCreatePipelineLayout(dev, &iplci, NULL, &ipl);
    VkAttachmentDescription ad[2];
    for (int i = 0; i < 2; i++)
        ad[i] = (VkAttachmentDescription){0, VK_FORMAT_R32_UINT, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                                          VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL};
    VkAttachmentReference in_ref = {0, VK_IMAGE_LAYOUT_GENERAL}, col_ref = {1, VK_IMAGE_LAYOUT_GENERAL};
    VkSubpassDescription sp = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 1, &in_ref, 1, &col_ref, NULL, NULL, 0, NULL};
    VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 2, ad, 1, &sp, 0, NULL};
    VkRenderPass rp;
    ok = ok && !vkCreateRenderPass(dev, &rpci, NULL, &rp);
    VkShaderModule vs, fs;
    VkShaderModuleCreateInfo vsi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_nk_vert), spv_nk_vert};
    VkShaderModuleCreateInfo fsi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_nk_frag_u), spv_nk_frag_u};
    ok = ok && !vkCreateShaderModule(dev, &vsi, NULL, &vs) && !vkCreateShaderModule(dev, &fsi, NULL, &fs);
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport vp = {0, 0, 1, 1, 0, 1};
    VkRect2D sc = {{0, 0}, {1, 1}};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba};
    VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.stageCount = 2; gpci.pStages = st; gpci.pVertexInputState = &vi; gpci.pInputAssemblyState = &ia; gpci.pViewportState = &vps;
    gpci.pRasterizationState = &rs; gpci.pMultisampleState = &ms; gpci.pColorBlendState = &cbs; gpci.layout = ipl; gpci.renderPass = rp;
    VkPipeline gp = VK_NULL_HANDLE;
    VkResult gr = ok ? vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &gp) : VK_ERROR_UNKNOWN;
    snprintf(d, sizeof(d), "graphics pipeline result %d", gr);
    check(ok, "input attachment layouts, render pass and shaders", d);
    if (!ok) return 1;
    VkDescriptorPoolSize ips = {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1};
    VkDescriptorPoolCreateInfo ipci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ips};
    VkDescriptorPool ip;
    VkDescriptorSet IS;
    VkDescriptorSetAllocateInfo idsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 1, &IL};
    ok = !vkCreateDescriptorPool(dev, &ipci, NULL, &ip) && (idsai.descriptorPool = ip) && !vkAllocateDescriptorSets(dev, &idsai, &IS);
    VkDescriptorImageInfo nii = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet iw = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, IS, 0, 0, 1, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &nii, NULL, NULL};
    if (ok) vkUpdateDescriptorSets(dev, 1, &iw, 0, NULL);
    check(ok, "null INPUT_ATTACHMENT descriptor written", NULL);

    if (failures) printf("FAILED: %d of %d checks\n", failures, checks);
    else printf("OK: %d checks\n", checks);
    return failures != 0;
}
