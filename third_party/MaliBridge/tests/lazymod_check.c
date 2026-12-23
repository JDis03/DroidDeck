/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * lazymod_check: what a pipeline computes when the server keeps shader module code once and makes the
 * driver's module only while a pipeline is made (host/lazymod_test.sh). Every module is the smoke
 * compute shader (dst[i] = src[i] * mul + add) with its "+ add" made a constant of its own, so a
 * pipeline built from the wrong module's code writes the wrong numbers:
 *   values    N modules, each with its own constant, one pipeline each; every pipeline's numbers checked
 *   destroyed half of the modules destroyed after their pipeline and before it runs (legal in Vulkan)
 *   reused    one module, three pipelines, the module destroyed between the second and the third... the
 *             third made from a new module of the same code (a handle the app gets again)
 *   spec      the constant a specialization constant (SpecId 7): two pipelines of one module, two values
 *   inline    VkShaderModuleCreateInfo chained to the stage, no module (VK_KHR_maintenance5; SKIP without)
 *   ident     vkGetShaderModuleIdentifierEXT: the same identifier for the same code, another for other code,
 *             the same as vkGetShaderModuleCreateInfoIdentifierEXT's (SKIP without VK_EXT_shader_module_identifier)
 *   identpipe a pipeline made from the identifier alone after its module was destroyed (FAIL_ON_PIPELINE_COMPILE_REQUIRED,
 *             the cache the first pipeline filled): the result printed ("identpipe result R"), numbers checked on success
 *   --dump-known DIR   writes the smoke shaders (comp, vert, frag) to DIR and exits (the stuck-spirv dump's check)
 *   lazymod_check [--n N]
 * Prints "ok <step> ...", "SKIP <step> ...", "FAIL <step> ..." and "OK" / "FAILED: k" last.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "smoke_spv.h"

#define N_ELEM 64
static int fails;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mp;
#define FN(n) static PFN_##n n
FN(vkGetDeviceProcAddr);
FN(vkCreateShaderModule);
FN(vkDestroyShaderModule);
FN(vkCreateComputePipelines);
FN(vkDestroyPipeline);
FN(vkCreateBuffer);
FN(vkGetBufferMemoryRequirements);
FN(vkAllocateMemory);
FN(vkBindBufferMemory);
FN(vkMapMemory);
FN(vkInvalidateMappedMemoryRanges);
FN(vkFlushMappedMemoryRanges);
FN(vkCreateDescriptorSetLayout);
FN(vkCreatePipelineLayout);
FN(vkCreateDescriptorPool);
FN(vkAllocateDescriptorSets);
FN(vkUpdateDescriptorSets);
FN(vkCreateCommandPool);
FN(vkAllocateCommandBuffers);
FN(vkFreeCommandBuffers);
FN(vkBeginCommandBuffer);
FN(vkEndCommandBuffer);
FN(vkCmdBindPipeline);
FN(vkCmdBindDescriptorSets);
FN(vkCmdPushConstants);
FN(vkCmdDispatch);
FN(vkQueueSubmit);
FN(vkQueueWaitIdle);
FN(vkGetDeviceQueue);
FN(vkCreatePipelineCache);
FN(vkDestroyDevice);
static PFN_vkGetShaderModuleIdentifierEXT get_ident;
static PFN_vkGetShaderModuleCreateInfoIdentifierEXT get_ci_ident;

static void step(int ok, const char *name, const char *detail)
{
    printf("%s %s %s\n", ok ? "ok" : "FAIL", name, detail);
    fflush(stdout);
    if (!ok) fails++;
}

/* The smoke compute shader with "+ pc.add" replaced by a constant of its own: an OpConstant (spec 0) or an
 * OpSpecConstant decorated SpecId 7 (spec 1) with value k. *size in bytes; the caller frees. */
static uint32_t *make_code(uint32_t k, int spec, size_t *size)
{
    size_t n = sizeof(spv_smoke_comp) / 4;
    uint32_t *out = malloc((n + 16) * 4);
    if (!out) return NULL;
    uint32_t id = spv_smoke_comp[3];
    size_t o = 0;
    int types_seen = 0, func_seen = 0;
    for (size_t w = 0; w < 5; w++) out[o++] = spv_smoke_comp[w];
    out[3] = id + 1;
    for (size_t w = 5; w < n;) {
        uint32_t op = spv_smoke_comp[w] & 0xffff, wc = spv_smoke_comp[w] >> 16;
        if (spec && !types_seen && op == 19) { /* OpTypeVoid: the decorations ended */
            types_seen = 1;
            out[o++] = (4u << 16) | 71, out[o++] = id, out[o++] = 1 /* SpecId */, out[o++] = 7;
        }
        if (!func_seen && op == 54) { /* OpFunction: the constants ended */
            func_seen = 1;
            out[o++] = (4u << 16) | (spec ? 50 : 43), out[o++] = 6 /* uint */, out[o++] = id, out[o++] = k;
        }
        for (uint32_t i = 0; i < wc; i++) out[o++] = spv_smoke_comp[w + i];
        if (op == 128 && wc == 5) out[o - 1] = id; /* OpIAdd's second operand: the constant */
        w += wc;
    }
    *size = o * 4;
    return out;
}

static VkShaderModule module_of(const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &ci, NULL, &m)) return VK_NULL_HANDLE;
    return m;
}

static VkShaderModule module_k(uint32_t k, int spec)
{
    size_t size;
    uint32_t *c = make_code(k, spec, &size);
    VkShaderModule m = c ? module_of(c, size) : VK_NULL_HANDLE;
    free(c);
    return m;
}

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint32_t *ptr;
    VkMemoryPropertyFlags flags;
} buffer;
static buffer in_b, out_b;
static VkPipelineLayout pl;
static VkDescriptorSet set;
static VkCommandPool pool;

static int make_buffer(buffer *b)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, N_ELEM * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    if (vkCreateBuffer(dev, &bci, NULL, &b->buf)) return 0;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, b->buf, &r);
    uint32_t t = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && t == UINT32_MAX; i++)
        if ((r.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) t = i;
    if (t == UINT32_MAX) return 0;
    b->flags = mp.memoryTypes[t].propertyFlags;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    if (vkAllocateMemory(dev, &ai, NULL, &b->mem) || vkBindBufferMemory(dev, b->buf, b->mem, 0)) return 0;
    void *p;
    if (vkMapMemory(dev, b->mem, 0, VK_WHOLE_SIZE, 0, &p)) return 0;
    b->ptr = p;
    return 1;
}

/* Runs the pipeline; 1 when dst[i] = i * 3 + k for every element. */
static int run(VkPipeline p, uint32_t k)
{
    for (uint32_t i = 0; i < N_ELEM; i++) in_b.ptr[i] = i, out_b.ptr[i] = 0xdeadbeef;
    VkMappedMemoryRange rr[2] = {{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, in_b.mem, 0, VK_WHOLE_SIZE},
                                 {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, out_b.mem, 0, VK_WHOLE_SIZE}};
    if (!(in_b.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) vkFlushMappedMemoryRanges(dev, 2, rr);
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    if (vkAllocateCommandBuffers(dev, &ai, &cb)) return 0;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
    uint32_t pc[2] = {3, 100000}; /* the shaders use their own constant, not pc.add */
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
    vkCmdDispatch(cb, 1, 1, 1);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb};
    int ok = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS && vkQueueWaitIdle(queue) == VK_SUCCESS;
    vkFreeCommandBuffers(dev, pool, 1, &cb);
    if (!(out_b.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) vkInvalidateMappedMemoryRanges(dev, 1, &rr[1]);
    for (uint32_t i = 0; ok && i < N_ELEM; i++)
        if (out_b.ptr[i] != i * 3 + k) ok = 0;
    return ok;
}

static VkResult pipe_ex(VkShaderModule m, const void *stage_next, const VkSpecializationInfo *si, VkPipelineCreateFlags flags,
                        VkPipelineCache cache, VkPipeline *out)
{
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, flags};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, stage_next, 0, VK_SHADER_STAGE_COMPUTE_BIT, m,
                                                 "main", si};
    ci.layout = pl;
    *out = VK_NULL_HANDLE;
    return vkCreateComputePipelines(dev, cache, 1, &ci, NULL, out);
}

static VkPipeline mkpipe(VkShaderModule m) { VkPipeline p; return pipe_ex(m, NULL, NULL, 0, VK_NULL_HANDLE, &p) ? VK_NULL_HANDLE : p; }

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static int dump_known(const char *dir)
{
    const struct {
        const char *name;
        const uint32_t *code;
        size_t size;
    } k[3] = {{"comp", spv_smoke_comp, sizeof(spv_smoke_comp)}, {"vert", spv_smoke_vert, sizeof(spv_smoke_vert)},
              {"frag", spv_smoke_frag, sizeof(spv_smoke_frag)}};
    for (int i = 0; i < 3; i++) {
        char path[600];
        snprintf(path, sizeof(path), "%s/smoke-%s.spv", dir, k[i].name);
        FILE *f = fopen(path, "wb");
        if (!f || fwrite(k[i].code, 1, k[i].size, f) != k[i].size) return 1;
        fclose(f);
    }
    return 0;
}

int main(int argc, char **argv)
{
    int n = 48;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--n") && i + 1 < argc) n = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dump-known") && i + 1 < argc) return dump_known(argv[++i]);
    }
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: no libvulkan.so.1\n");
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "lazymod_check", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAILED: instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkCreateDevice);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkGetPhysicalDeviceProperties);
    GI(vkGetPhysicalDeviceFeatures2);
    GI(vkEnumerateDeviceExtensionProperties);
    vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    uint32_t np = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &np, &pd) < 0 || !np) {
        printf("FAILED: no physical device\n");
        return 1;
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof(*ep));
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
    int v13 = props.apiVersion >= VK_API_VERSION_1_3;
    /* the features asked of the driver, when it has them */
    VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT fid = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT};
    VkPhysicalDeviceMaintenance5FeaturesKHR fm5 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, &fid};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fm5};
    int want_id = v13 && has_ext(ep, ne, "VK_EXT_shader_module_identifier"), want_m5 = v13 && has_ext(ep, ne, "VK_KHR_maintenance5");
    if (vkGetPhysicalDeviceFeatures2 && (want_id || want_m5)) vkGetPhysicalDeviceFeatures2(pd, &f2);
    want_id = want_id && fid.shaderModuleIdentifier;
    want_m5 = want_m5 && fm5.maintenance5;
    const char *exts[2];
    uint32_t nx = 0;
    VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT eid = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT, NULL, VK_TRUE};
    VkPhysicalDeviceMaintenance5FeaturesKHR em5 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, NULL, VK_TRUE};
    void *chain = NULL;
    if (want_id) exts[nx++] = "VK_EXT_shader_module_identifier", eid.pNext = chain, chain = &eid;
    if (want_m5) exts[nx++] = "VK_KHR_maintenance5", em5.pNext = chain, chain = &em5;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, chain, 0, 1, &qci, 0, NULL, nx, exts};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAILED: device\n");
        return 1;
    }
#define GD(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    GD(vkCreateShaderModule);
    GD(vkDestroyShaderModule);
    GD(vkCreateComputePipelines);
    GD(vkDestroyPipeline);
    GD(vkCreateBuffer);
    GD(vkGetBufferMemoryRequirements);
    GD(vkAllocateMemory);
    GD(vkBindBufferMemory);
    GD(vkMapMemory);
    GD(vkInvalidateMappedMemoryRanges);
    GD(vkFlushMappedMemoryRanges);
    GD(vkCreateDescriptorSetLayout);
    GD(vkCreatePipelineLayout);
    GD(vkCreateDescriptorPool);
    GD(vkAllocateDescriptorSets);
    GD(vkUpdateDescriptorSets);
    GD(vkCreateCommandPool);
    GD(vkAllocateCommandBuffers);
    GD(vkFreeCommandBuffers);
    GD(vkBeginCommandBuffer);
    GD(vkEndCommandBuffer);
    GD(vkCmdBindPipeline);
    GD(vkCmdBindDescriptorSets);
    GD(vkCmdPushConstants);
    GD(vkCmdDispatch);
    GD(vkQueueSubmit);
    GD(vkQueueWaitIdle);
    GD(vkGetDeviceQueue);
    GD(vkCreatePipelineCache);
    GD(vkDestroyDevice);
    if (want_id) {
        get_ident = (PFN_vkGetShaderModuleIdentifierEXT)vkGetDeviceProcAddr(dev, "vkGetShaderModuleIdentifierEXT");
        get_ci_ident = (PFN_vkGetShaderModuleCreateInfoIdentifierEXT)vkGetDeviceProcAddr(dev, "vkGetShaderModuleCreateInfoIdentifierEXT");
    }
    vkGetDeviceQueue(dev, 0, 0, &queue);
    VkDescriptorSetLayoutBinding binds[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                             {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, binds};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr};
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl) || vkCreatePipelineLayout(dev, &plci, NULL, &pl) ||
        vkCreateDescriptorPool(dev, &dpci, NULL, &dp) || vkCreateCommandPool(dev, &cpi, NULL, &pool) || !make_buffer(&in_b) ||
        !make_buffer(&out_b)) {
        printf("FAILED: setup\n");
        return 1;
    }
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl};
    if (vkAllocateDescriptorSets(dev, &dsai, &set)) {
        printf("FAILED: set\n");
        return 1;
    }
    VkDescriptorBufferInfo bi[2] = {{in_b.buf, 0, VK_WHOLE_SIZE}, {out_b.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                 {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    char d[200];

    /* values + destroyed */
    VkShaderModule *mods = calloc((size_t)n, sizeof(*mods));
    VkPipeline *pipes = calloc((size_t)n, sizeof(*pipes));
    int made = 0, right = 0, right_destroyed = 0, destroyed = 0;
    for (int i = 0; i < n; i++) {
        mods[i] = module_k(1000u + 7u * (uint32_t)i, 0);
        if (mods[i] && (pipes[i] = mkpipe(mods[i]))) made++;
    }
    for (int i = 1; i < n; i += 2)
        if (mods[i]) vkDestroyShaderModule(dev, mods[i], NULL), mods[i] = VK_NULL_HANDLE, destroyed++;
    for (int i = 0; i < n; i++) {
        int ok = pipes[i] && run(pipes[i], 1000u + 7u * (uint32_t)i);
        right += ok && (i & 1) == 0;
        right_destroyed += ok && (i & 1);
    }
    snprintf(d, sizeof(d), "%d of %d pipelines made, %d of %d kept-module pipelines right", made, n, right, (n + 1) / 2);
    step(made == n && right == (n + 1) / 2, "values", d);
    snprintf(d, sizeof(d), "%d of %d pipelines right after their module was destroyed", right_destroyed, destroyed);
    step(right_destroyed == destroyed && destroyed == n / 2, "destroyed", d);

    /* reused: one module, three pipelines; the third from a new module of the same code */
    {
        VkShaderModule m = module_k(424242, 0);
        VkPipeline a = m ? mkpipe(m) : VK_NULL_HANDLE, b = m ? mkpipe(m) : VK_NULL_HANDLE;
        if (m) vkDestroyShaderModule(dev, m, NULL);
        VkShaderModule m2 = module_k(424242, 0);
        VkPipeline c = m2 ? mkpipe(m2) : VK_NULL_HANDLE;
        int ok = a && b && c && run(a, 424242) && run(b, 424242) && run(c, 424242);
        snprintf(d, sizeof(d), "three pipelines of one code (the third from the code made again): %s", ok ? "right" : "wrong or not made");
        step(ok, "reused", d);
        if (m2) vkDestroyShaderModule(dev, m2, NULL);
    }

    /* spec */
    {
        VkShaderModule m = module_k(5, 1);
        uint32_t v1 = 777, v2 = 9001;
        VkSpecializationMapEntry me = {7, 0, 4};
        VkSpecializationInfo s1 = {1, &me, 4, &v1}, s2 = {1, &me, 4, &v2};
        VkPipeline a = VK_NULL_HANDLE, b = VK_NULL_HANDLE, c = VK_NULL_HANDLE;
        int ok = m && !pipe_ex(m, NULL, &s1, 0, VK_NULL_HANDLE, &a) && !pipe_ex(m, NULL, &s2, 0, VK_NULL_HANDLE, &b) &&
                 !pipe_ex(m, NULL, NULL, 0, VK_NULL_HANDLE, &c);
        if (m) vkDestroyShaderModule(dev, m, NULL);
        ok = ok && run(a, 777) && run(b, 9001) && run(c, 5);
        snprintf(d, sizeof(d), "one module specialized 777 / 9001 / default 5: %s", ok ? "right" : "wrong or not made");
        step(ok, "spec", d);
    }

    /* inline */
    if (!want_m5) {
        printf("SKIP inline (no VK_KHR_maintenance5 with its feature)\n");
    } else {
        size_t size;
        uint32_t *c = make_code(31337, 0, &size);
        VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, c};
        VkPipeline p = VK_NULL_HANDLE;
        VkResult r = pipe_ex(VK_NULL_HANDLE, &smci, NULL, 0, VK_NULL_HANDLE, &p);
        free(c);
        int ok = r == VK_SUCCESS && p && run(p, 31337);
        snprintf(d, sizeof(d), "VkShaderModuleCreateInfo in the stage's chain: result %d, %s", r, ok ? "right" : "wrong or not made");
        step(ok, "inline", d);
    }

    /* ident + identpipe */
    if (!get_ident || !get_ci_ident) {
        printf("SKIP ident (no VK_EXT_shader_module_identifier with its feature)\n");
        printf("SKIP identpipe\n");
    } else {
        size_t size;
        uint32_t *c = make_code(8888, 0, &size);
        VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, c};
        VkShaderModule a = module_of(c, size), b = module_of(c, size), o = module_k(8889, 0);
        VkShaderModuleIdentifierEXT ia = {VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT}, ib = ia, io = ia, ic = ia;
        get_ident(dev, a, &ia);
        get_ident(dev, b, &ib);
        get_ident(dev, o, &io);
        get_ci_ident(dev, &smci, &ic);
        int same = ia.identifierSize && ia.identifierSize == ib.identifierSize && !memcmp(ia.identifier, ib.identifier, ia.identifierSize);
        int other = io.identifierSize != ia.identifierSize || memcmp(ia.identifier, io.identifier, ia.identifierSize);
        int ci_same = ic.identifierSize == ia.identifierSize && !memcmp(ia.identifier, ic.identifier, ia.identifierSize);
        snprintf(d, sizeof(d), "size %u; same code same identifier %d, other code another %d, = the create info's %d", ia.identifierSize, same, other,
                 ci_same);
        step(same && other && ci_same, "ident", d);
        /* the pipeline from the identifier alone, its module gone */
        VkPipelineCacheCreateInfo pcci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        VkPipelineCache cache = VK_NULL_HANDLE;
        VkPipeline p1 = VK_NULL_HANDLE, p2 = VK_NULL_HANDLE;
        VkResult r1 = vkCreatePipelineCache(dev, &pcci, NULL, &cache);
        if (r1 == VK_SUCCESS) r1 = pipe_ex(a, NULL, NULL, 0, cache, &p1);
        vkDestroyShaderModule(dev, a, NULL);
        vkDestroyShaderModule(dev, b, NULL);
        vkDestroyShaderModule(dev, o, NULL);
        VkPipelineShaderStageModuleIdentifierCreateInfoEXT idci = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT, NULL,
                                                                    ia.identifierSize, ia.identifier};
        VkResult r2 = r1 ? r1 : pipe_ex(VK_NULL_HANDLE, &idci, NULL, VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT, cache, &p2);
        int ok = r1 == VK_SUCCESS && (r2 == VK_PIPELINE_COMPILE_REQUIRED || (r2 == VK_SUCCESS && p2 && run(p2, 8888)));
        printf("identpipe result %d\n", r2);
        snprintf(d, sizeof(d), "first pipeline %d, from the identifier after the module was destroyed %d%s", r1, r2,
                 r2 == VK_SUCCESS ? (ok ? " (numbers right)" : " (numbers wrong)") : "");
        step(ok, "identpipe", d);
        free(c);
    }
    vkDestroyDevice(dev, NULL);
    if (fails) printf("FAILED: %d\n", fails);
    else printf("OK\n");
    return fails != 0;
}
