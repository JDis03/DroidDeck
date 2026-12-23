/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * descrec_check: a template update that the driver faults in (player logs: Pixel 10 Pro XL, PowerVR D-Series,
 * Steam's web helper, 'CONTAINED driver crash: signal 11 (address 0x50) in vkbDescUpdateRaw ... vulkan.powervr.so+0x192420').
 * One set of three combined image samplers is written through an update template: element 0 a live view,
 * element 1 a NULL view, element 2 a view destroyed just before. With VKBRIDGE_TEST_CRASH_CMD=vkUpdateDescriptorSetWithTemplate
 * the server's driver call faults (server_crashctx.c); the test script reads what the crash line says about the update.
 * Then vkDeviceWaitIdle must answer VK_ERROR_DEVICE_LOST (the device is stopped, the program ends).
 *
 *   cc -O2 -Wall -Ithird_party/Vulkan-Headers-1.4.341/include -o host/out/descrec_check tests/descrec_check.c -ldl
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkDevice dev;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkGetPhysicalDeviceMemoryProperties);
I(vkCreateDevice); I(vkGetDeviceProcAddr); I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkAllocateMemory); I(vkBindImageMemory);
I(vkCreateImageView); I(vkDestroyImageView); I(vkCreateSampler); I(vkCreateDescriptorSetLayout); I(vkCreateDescriptorPool);
I(vkAllocateDescriptorSets); I(vkCreateDescriptorUpdateTemplate); I(vkUpdateDescriptorSetWithTemplate); I(vkDeviceWaitIdle);
#undef I

#define FAILED(...)                                                                                                    \
    do {                                                                                                               \
        printf("FAILED: " __VA_ARGS__);                                                                                \
        printf("\n");                                                                                                  \
        return 1;                                                                                                      \
    } while (0)

int main(int argc, char **argv)
{
    int lost_mode = argc > 1 && !strcmp(argv[1], "lost");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) FAILED("loader: %s", dlerror());
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-descrec-check", 1, "chromium", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) FAILED("vkCreateInstance");
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkGetPhysicalDeviceMemoryProperties);
    G(vkCreateDevice); G(vkGetDeviceProcAddr);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) FAILED("no physical device");
    uint32_t nq = 16, qfam;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq && !(qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT); qfam++) {}
    if (qfam == nq) FAILED("no graphics queue");
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) FAILED("vkCreateDevice");
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkCreateImage); G(vkGetImageMemoryRequirements); G(vkAllocateMemory); G(vkBindImageMemory); G(vkCreateImageView);
    G(vkDestroyImageView); G(vkCreateSampler); G(vkCreateDescriptorSetLayout); G(vkCreateDescriptorPool); G(vkAllocateDescriptorSets);
    G(vkCreateDescriptorUpdateTemplate); G(vkUpdateDescriptorSetWithTemplate); G(vkDeviceWaitIdle);
#undef G
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {16, 16, 1}, 1, 1,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                            VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (vkCreateImage(dev, &ic, NULL, &img)) FAILED("vkCreateImage");
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    uint32_t mt = 0;
    while (mt < 32 && !(mr.memoryTypeBits & (1u << mt))) mt++;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt};
    VkDeviceMemory mem;
    if (vkAllocateMemory(dev, &mai, NULL, &mem) || vkBindImageMemory(dev, img, mem, 0)) FAILED("image memory");
    VkImageViewCreateInfo vc = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                {0, 0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView live, gone;
    if (vkCreateImageView(dev, &vc, NULL, &live) || vkCreateImageView(dev, &vc, NULL, &gone)) FAILED("views");
    VkSamplerCreateInfo sc = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkSampler smp;
    if (vkCreateSampler(dev, &sc, NULL, &smp)) FAILED("sampler");
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b};
    VkDescriptorSetLayout dsl;
    if (vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl)) FAILED("set layout");
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps};
    VkDescriptorPool dp;
    if (vkCreateDescriptorPool(dev, &pci, NULL, &dp)) FAILED("pool");
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl};
    VkDescriptorSet set;
    if (vkAllocateDescriptorSets(dev, &dai, &set)) FAILED("set");
    VkDescriptorUpdateTemplateEntry e = {0, 0, 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0, sizeof(VkDescriptorImageInfo)};
    VkDescriptorUpdateTemplateCreateInfo tci = {VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO, NULL, 0, 1, &e,
                                                VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, dsl, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                                VK_NULL_HANDLE, 0};
    VkDescriptorUpdateTemplate tmpl;
    if (vkCreateDescriptorUpdateTemplate(dev, &tci, NULL, &tmpl)) FAILED("template");
    vkDestroyImageView(dev, gone, NULL);
    VkDescriptorImageInfo ii[3] = {{smp, live, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                   {smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                   {smp, gone, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    if (!lost_mode) ii[2].imageView = live, ii[1].imageView = live; /* ok mode: a valid update */
    vkUpdateDescriptorSetWithTemplate(dev, set, tmpl, ii);
    VkResult r = vkDeviceWaitIdle(dev);
    if (lost_mode) {
        printf("%s the device is lost after the faulting update (vkDeviceWaitIdle %d)\n", r == VK_ERROR_DEVICE_LOST ? "PASS" : "FAIL", r);
        return r == VK_ERROR_DEVICE_LOST ? 0 : 1;
    }
    printf("%s a valid update goes on (vkDeviceWaitIdle %d)\n", r == VK_SUCCESS ? "PASS" : "FAIL", r);
    return r == VK_SUCCESS ? 0 : 1;
}
