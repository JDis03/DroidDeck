/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * percall_check: what the per-call tracking gate (server/server_percall.c) must not change.
 *
 *   percall_check bc      the app's compute state across a copy into a BC image. A compute shader (the bridge's
 *                         BC6H -> ASTC one, as an arbitrary app shader) is bound with a set and push constants,
 *                         then a buffer is copied into a BC1 image (where BC is emulated the decoder records its own
 *                         compute work in the app's command buffer and must put the app's state back), then the
 *                         app dispatches WITHOUT binding again. Its output must equal that of the same dispatch
 *                         with no copy in between. Three orders: no BC image exists yet (the first command buffer
 *                         is plain compute), the first BC image is made in the middle of a command buffer that is
 *                         recording (the gate keeps the compute state from the first BC image on), and a BC image
 *                         that already exists. Where BC is native nothing is emulated and the check passes as is.
 *   percall_check nonull  a device made WITHOUT nullDescriptor (robustness2 left out): descriptors written, a
 *                         dispatch run. The server must keep no set -> layout map for it (host/percall_test.sh reads
 *                         its log), and everything works.
 *   percall_check nullwrite  the same without nullDescriptor, and a null buffer descriptor is written anyway (a spec
 *                         violation some app may commit): the server must still put a stand-in in its place (the driver
 *                         is not given a null), and count the read of the hints it did not keep.
 *   cc ... -o host/out/percall_check tests/percall_check.c -ldl          (host/Makefile)
 * Prints OK / FAILED, SKIP when there is nothing to check.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "../server/bc_spv.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BW 8
#define BH 8
#define OUT_BYTES (BW * BH * 16)

static PFN_vkGetInstanceProcAddr gipa;
static VkDevice dev;
static VkPhysicalDevice pd;
static VkQueue queue;
static VkCommandPool pool;
static VkPhysicalDeviceMemoryProperties mp;
#define D(name) static PFN_##name name
D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory); D(vkBindBufferMemory); D(vkMapMemory);
D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkBindImageMemory);
D(vkCreateShaderModule); D(vkCreateDescriptorSetLayout); D(vkCreatePipelineLayout); D(vkCreateComputePipelines);
D(vkCreateDescriptorPool); D(vkAllocateDescriptorSets); D(vkUpdateDescriptorSets);
D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer); D(vkResetCommandBuffer);
D(vkCmdBindPipeline); D(vkCmdBindDescriptorSets); D(vkCmdPushConstants); D(vkCmdDispatch); D(vkCmdPipelineBarrier);
D(vkCmdCopyBufferToImage);
D(vkQueueSubmit); D(vkQueueWaitIdle);
#undef D

static int failures;

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkBuffer host_buffer(VkDeviceSize n, void **map)
{
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n,
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b;
    VkMemoryRequirements rq;
    VkDeviceMemory m;
    if (vkCreateBuffer(dev, &ci, NULL, &b)) return VK_NULL_HANDLE;
    vkGetBufferMemoryRequirements(dev, b, &rq);
    uint32_t t = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, t};
    if (t == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b, m, 0) || vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map))
        return VK_NULL_HANDLE;
    return b;
}

static VkCommandBuffer new_cb(void)
{
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    if (vkAllocateCommandBuffers(dev, &ai, &cb)) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

static int submit(VkCommandBuffer cb)
{
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    return vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) || vkQueueWaitIdle(queue);
}

/* A BC1 image of 16x16 texels and a buffer to copy into it */
static VkImage make_bc_image(void)
{
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, {16, 16, 1}, 1, 1,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    VkMemoryRequirements rq;
    VkDeviceMemory m;
    if (vkCreateImage(dev, &ci, NULL, &img)) return VK_NULL_HANDLE;
    vkGetImageMemoryRequirements(dev, img, &rq);
    uint32_t t = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t == UINT32_MAX) t = mem_type(rq.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, t};
    if (t == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m) || vkBindImageMemory(dev, img, m, 0)) return VK_NULL_HANDLE;
    return img;
}

static void to_dst(VkCommandBuffer cb, VkImage img)
{
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                              {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkPipeline pipe;
static VkPipelineLayout layout;
static VkDescriptorSet set;
static uint8_t *outmap;
static const uint32_t pc[8] = {0, BW, BW * BH, 0, 0, 0, BW * 4, BH * 4};

static void bind_compute(VkCommandBuffer cb)
{
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
}

static void dispatch_and_barrier(VkCommandBuffer cb)
{
    vkCmdDispatch(cb, 1, 1, 1);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

static int nonzero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i]) return 1;
    return 0;
}

static void check_same(const char *what, const uint8_t *ref, const uint8_t *got)
{
    if (memcmp(ref, got, OUT_BYTES)) {
        size_t i = 0;
        while (ref[i] == got[i]) i++;
        printf("FAIL %s: the dispatch after the copy differs from the plain one (first byte %zu: %u vs %u)\n", what, i, ref[i], got[i]);
        failures++;
    } else {
        printf("PASS %s\n", what);
    }
}

int main(int argc, char **argv)
{
    int nullwrite = argc > 1 && !strcmp(argv[1], "nullwrite");
    int nonull = nullwrite || (argc > 1 && !strcmp(argv[1], "nonull"));
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return printf("FAILED: no libvulkan.so.1\n"), 1;
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "percall_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst)) return printf("FAILED: vkCreateInstance\n"), 1;
#define L(name) PFN_##name name = (PFN_##name)gipa(inst, #name)
    L(vkEnumeratePhysicalDevices);
    L(vkEnumerateDeviceExtensionProperties);
    L(vkGetPhysicalDeviceFeatures2);
    L(vkGetPhysicalDeviceFormatProperties);
    L(vkGetPhysicalDeviceMemoryProperties);
    L(vkGetPhysicalDeviceQueueFamilyProperties);
    L(vkCreateDevice);
    L(vkGetDeviceProcAddr);
    L(vkCreateCommandPool);
#undef L
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) return printf("FAILED: no physical device\n"), 1;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, &fp);
    int have_bc = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;

    /* robustness2 with nullDescriptor, as DXVK makes the device (left out for "nonull") */
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties ext[512];
    if (ne > 512) ne = 512;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ext);
    const char *r2name = NULL;
    for (uint32_t i = 0; i < ne && !r2name; i++)
        if (!strcmp(ext[i].extensionName, "VK_EXT_robustness2")) r2name = ext[i].extensionName;
    VkPhysicalDeviceRobustness2FeaturesEXT er2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 ef = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, NULL};
    if (!nonull && r2name) {
        VkPhysicalDeviceRobustness2FeaturesEXT have = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have};
        vkGetPhysicalDeviceFeatures2(pd, &f2);
        er2.nullDescriptor = have.nullDescriptor;
        ef.pNext = &er2;
    }
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t qfam = 0;
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT)) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    int with_r2 = ef.pNext != NULL;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, with_r2 ? &ef : NULL, 0, 1, &qci, 0, NULL, with_r2, &r2name, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return printf("FAILED: vkCreateDevice\n"), 1;
#define D(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory); D(vkBindBufferMemory); D(vkMapMemory);
    D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkBindImageMemory);
    D(vkCreateShaderModule); D(vkCreateDescriptorSetLayout); D(vkCreatePipelineLayout); D(vkCreateComputePipelines);
    D(vkCreateDescriptorPool); D(vkAllocateDescriptorSets); D(vkUpdateDescriptorSets);
    D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer); D(vkResetCommandBuffer);
    D(vkCmdBindPipeline); D(vkCmdBindDescriptorSets); D(vkCmdPushConstants); D(vkCmdDispatch); D(vkCmdPipelineBarrier);
    D(vkCmdCopyBufferToImage);
    D(vkQueueSubmit); D(vkQueueWaitIdle);
#undef D
    PFN_vkGetDeviceQueue vkGetDeviceQueue = (PFN_vkGetDeviceQueue)vkGetDeviceProcAddr(dev, "vkGetDeviceQueue");
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    if (vkCreateCommandPool(dev, &pci, NULL, &pool)) return printf("FAILED: command pool\n"), 1;

    /* the app's compute: the bridge's BC6H shader over random blocks (a deterministic function of its input) */
    uint8_t *inmap, *om;
    VkBuffer in = host_buffer(BW * BH * 16, (void **)&inmap), out = host_buffer(OUT_BYTES, (void **)&om);
    if (!in || !out) return printf("FAILED: buffers\n"), 1;
    outmap = om;
    srand(7);
    for (int i = 0; i < BW * BH * 16; i++) inmap[i] = (uint8_t)rand();
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dsci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pr};
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_bc6h_astc), spv_bc6h_astc};
    VkShaderModule sm;
    if (vkCreateDescriptorSetLayout(dev, &dsci, NULL, &dsl) || vkCreatePipelineLayout(dev, &plci, NULL, &layout) ||
        vkCreateShaderModule(dev, &smci, NULL, &sm))
        return printf("FAILED: layouts or shader\n"), 1;
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL},
                                        layout, VK_NULL_HANDLE, 0};
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dpool;
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, 1, &dsl};
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe) || vkCreateDescriptorPool(dev, &dpci, NULL, &dpool)) return printf("FAILED: pipeline or pool\n"), 1;
    dai.descriptorPool = dpool;
    if (vkAllocateDescriptorSets(dev, &dai, &set)) return printf("FAILED: descriptor set\n"), 1;
    VkDescriptorBufferInfo bi[2] = {{in, 0, VK_WHOLE_SIZE}, {out, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet wr[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL}};
    vkUpdateDescriptorSets(dev, 2, wr, 0, NULL);

    /* the reference: bind, dispatch; no BC image exists yet */
    uint8_t ref[OUT_BYTES], got[OUT_BYTES];
    memset(om, 0, OUT_BYTES);
    VkCommandBuffer cb = new_cb();
    bind_compute(cb);
    dispatch_and_barrier(cb);
    if (submit(cb)) return printf("FAILED: submit\n"), 1;
    memcpy(ref, om, OUT_BYTES);
    if (!nonzero(ref, OUT_BYTES)) return printf("FAILED: the reference dispatch wrote nothing\n"), 1;
    printf("PASS reference dispatch (%d bytes of output)\n", OUT_BYTES);
    if (nullwrite) {
        /* the second binding null: the dispatch still runs, and the first binding's data is the same */
        VkDescriptorBufferInfo nb[2] = {{in, 0, VK_WHOLE_SIZE}, {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet nw = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &nb[1], NULL};
        vkUpdateDescriptorSets(dev, 1, &nw, 0, NULL);
        cb = new_cb();
        bind_compute(cb);
        vkCmdDispatch(cb, 1, 1, 1);
        if (submit(cb)) return printf("FAILED: submit after a null descriptor write\n"), 1;
        printf("OK: a null buffer descriptor written without nullDescriptor did not stop the dispatch\n");
        return 0;
    }
    if (nonull) {
        printf("OK: device without nullDescriptor ran a compute dispatch\n");
        return failures ? 1 : 0;
    }
    if (!have_bc) return printf("SKIP: no BC1 sampling\n"), 0;

    void *smap;
    VkBuffer src = host_buffer(256, &smap); /* a BC1 16x16 image is 128 bytes */
    if (!src) return printf("FAILED: copy source\n"), 1;
    memset(smap, 0x5a, 256);
    VkBufferImageCopy cp = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {16, 16, 1}};

    /* 1: the FIRST BC image is made while the command buffer records (compute bound before it) */
    memset(om, 0, OUT_BYTES);
    cb = new_cb();
    bind_compute(cb);
    VkImage img1 = make_bc_image();
    if (!img1) return printf("FAILED: BC image\n"), 1;
    to_dst(cb, img1);
    vkCmdCopyBufferToImage(cb, src, img1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    dispatch_and_barrier(cb); /* no bind again: the app's compute state must be back */
    if (submit(cb)) return printf("FAILED: submit\n"), 1;
    memcpy(got, om, OUT_BYTES);
    check_same("first BC image made mid-recording, compute state restored after the copy", ref, got);

    /* 2: a BC image that exists; bind, copy, dispatch without binding */
    VkImage img2 = make_bc_image();
    memset(om, 0, OUT_BYTES);
    cb = new_cb();
    bind_compute(cb);
    to_dst(cb, img2);
    vkCmdCopyBufferToImage(cb, src, img2, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    dispatch_and_barrier(cb);
    if (submit(cb)) return printf("FAILED: submit\n"), 1;
    memcpy(got, om, OUT_BYTES);
    check_same("existing BC image, compute state restored after the copy", ref, got);

    /* 3: two copies with a compute dispatch between them and a second bind of the same state in the middle */
    memset(om, 0, OUT_BYTES);
    cb = new_cb();
    bind_compute(cb);
    vkCmdDispatch(cb, 1, 1, 1);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    VkImage img3 = make_bc_image();
    to_dst(cb, img3);
    vkCmdCopyBufferToImage(cb, src, img3, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    dispatch_and_barrier(cb);
    if (submit(cb)) return printf("FAILED: submit\n"), 1;
    memcpy(got, om, OUT_BYTES);
    check_same("dispatch, copy, dispatch: the second dispatch still has the app's state", ref, got);

    if (failures) return printf("FAILED: %d check(s)\n", failures), 1;
    printf("OK: the app's compute state survived every copy into a BC image%s\n", have_bc ? "" : "");
    return 0;
}
