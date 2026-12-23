/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * predev_check: an app that probes the physical device the way a launcher or a game's start-up does -
 * enumerate, features2 and properties2 with a pNext chain, queue families, every ASTC format's
 * properties twice (a desktop GPU may refuse them), an image format query it refuses (ASTC 4x4 as a
 * storage image), the external semaphore / fence / buffer queries - and then either leaves without
 * vkCreateDevice (default) or makes a device ("device"). host/predev_test.sh reads the client's stderr:
 * the first leaves "predev: exited before vkCreateDevice after N queries (...)" (client/predev.c), the
 * second no such line. The last line printed is "COUNTS zero_feature=<n> refused_image=<n>" so the test
 * can compare them with the line's own counters.
 *
 *   cc -O2 -Wall -Ithird_party/Vulkan-Headers-1.4.341/include -Icommon -Icommon/gen -Itests \
 *      -o host/out/predev_check tests/predev_check.c -ldl          (from the repository root)
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    int make_device = argc > 1 && !strcmp(argv[1], "device");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL loader: %s\n", dlerror());
        return 2;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-predev", 1, "vkbridge", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (create(&ici, NULL, &inst)) {
        printf("FAIL instance\n");
        return 1;
    }
#define G(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceFeatures2); G(vkGetPhysicalDeviceProperties2);
    G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkGetPhysicalDeviceFormatProperties);
    G(vkGetPhysicalDeviceImageFormatProperties2); G(vkGetPhysicalDeviceExternalSemaphoreProperties);
    G(vkGetPhysicalDeviceExternalFenceProperties); G(vkGetPhysicalDeviceExternalBufferProperties); G(vkCreateDevice);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) {
        printf("FAIL no physical device\n");
        return 1;
    }
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceRobustness2FeaturesEXT r2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, &f12};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &r2};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    VkPhysicalDeviceDriverProperties drv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
    vkGetPhysicalDeviceProperties2(pd, &p2);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    int zero = 0, refused = 0;
    for (int rep = 0; rep < 2; rep++)
        for (int f = VK_FORMAT_ASTC_4x4_UNORM_BLOCK; f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK; f++) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(pd, (VkFormat)f, &fp);
            zero += !fp.linearTilingFeatures && !fp.optimalTilingFeatures && !fp.bufferFeatures;
        }
    for (int rep = 0; rep < 30; rep++) {
        VkPhysicalDeviceImageFormatInfo2 info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, NULL, VK_FORMAT_ASTC_4x4_UNORM_BLOCK,
                                                 VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT, 0};
        VkImageFormatProperties2 out = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
        refused += vkGetPhysicalDeviceImageFormatProperties2(pd, &info, &out) != VK_SUCCESS;
    }
    VkPhysicalDeviceExternalSemaphoreInfo si = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, NULL,
                                                VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkExternalSemaphoreProperties so = {VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(pd, &si, &so);
    VkPhysicalDeviceExternalFenceInfo fi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO, NULL, VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkExternalFenceProperties fo = {VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES};
    vkGetPhysicalDeviceExternalFenceProperties(pd, &fi, &fo);
    VkPhysicalDeviceExternalBufferInfo bi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, NULL, 0, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                             VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkExternalBufferProperties bo = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(pd, &bi, &bo);
    if (make_device) {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
        VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
        VkDevice d;
        printf("%s vkCreateDevice\n", vkCreateDevice(pd, &dci, NULL, &d) ? "FAIL" : "PASS");
    }
    printf("COUNTS zero_feature=%d refused_image=%d\n", zero, refused);
    fflush(stdout);
    return 0; /* no vkDestroyInstance: the process just leaves, as a refused launcher does */
}
