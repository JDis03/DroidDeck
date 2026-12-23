/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * vpindex_check: what the first GPU shows about a ViewportIndex written by the vertex shader (issue #72: Mali-G615 r44p1
 * ignores it, every primitive lands in viewport 0): multiViewport, maxViewports, Vulkan 1.2's shaderOutputViewportIndex and
 * shaderOutputLayer; then a device made with shaderOutputViewportIndex enabled whatever was shown (an app that enables it
 * anyway) and multiViewport (DXVK requires it: dxvk_device_info.cpp). Prints
 * "multiViewport=N maxViewports=N shaderOutputViewportIndex=N shaderOutputLayer=N device=<VkResult>" and "OK".
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return printf("FAIL: no libvulkan.so.1\n"), 1;
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vpindex_check", 1, NULL, 0, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    VkInstance inst;
    if (((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst)) return printf("FAIL: instance\n"), 1;
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (((PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices"))(inst, &n, &pd) < 0 || !n) return printf("FAIL: no GPU\n"), 1;
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    ((PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2"))(pd, &f2);
    VkPhysicalDeviceFeatures f1;
    ((PFN_vkGetPhysicalDeviceFeatures)gipa(inst, "vkGetPhysicalDeviceFeatures"))(pd, &f1);
    VkPhysicalDeviceProperties pp;
    ((PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties"))(pd, &pp);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkPhysicalDeviceVulkan12Features want12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    want12.shaderOutputViewportIndex = VK_TRUE;
    want12.shaderOutputLayer = f12.shaderOutputLayer;
    VkPhysicalDeviceFeatures2 want = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &want12};
    want.features.multiViewport = f2.features.multiViewport;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &want, 0, 1, &qci};
    VkDevice dev = VK_NULL_HANDLE;
    VkResult r = ((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))(pd, &dci, NULL, &dev);
    printf("multiViewport=%u multiViewport1=%u maxViewports=%u shaderOutputViewportIndex=%u shaderOutputLayer=%u device=%d\n",
           f2.features.multiViewport, f1.multiViewport, pp.limits.maxViewports, f12.shaderOutputViewportIndex, f12.shaderOutputLayer, r);
    if (dev) ((PFN_vkDestroyDevice)gipa(inst, "vkDestroyDevice"))(dev, NULL);
    printf("OK\n");
    return 0;
}
