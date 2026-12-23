/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * plib_check: a device made the way DXVK 2.7.1 makes one (dxvk_device_info.cpp:878 lists
 * VK_KHR_pipeline_library as REQUIRED, as the dependency of its optional graphics pipeline library),
 * for host/plib_test.sh. Prints "listed: N spec=V" (the extension in vkEnumerateDeviceExtensionProperties),
 * then makes a device with VK_KHR_pipeline_library enabled and prints "device: N". With a device made:
 *   libbit     vkCreateGraphicsPipelines with VK_PIPELINE_CREATE_LIBRARY_BIT_KHR: "libbit: N" (and the
 *              pipeline handle, "handle: 0|1")
 *   libinfo    vkCreateGraphicsPipelines with a VkPipelineLibraryCreateInfoKHR naming a library
 *              (libraryCount 1, a made-up handle): "libinfo: N"
 *   flags2     LIBRARY_BIT through VkPipelineCreateFlags2CreateInfo (the flags field 0): "flags2: N"
 * None of them is legal without VK_EXT_graphics_pipeline_library (or ray tracing), which the bridge
 * does not offer; the stub must refuse them instead of the driver being asked.
 * Exit status: 0 the device was made (and the arguments' call was refused with -8 if one was given),
 * 1 otherwise.
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAIL loader: %s\n", dlerror());
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = NULL;
#define GI(name) PFN_##name name = (PFN_##name)gipa(inst, #name)
    GI(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "plib_check", 1, "DXVK", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app};
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) {
        printf("FAIL instance\n");
        return 1;
    }
    GI(vkEnumeratePhysicalDevices);
    GI(vkEnumerateDeviceExtensionProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    GI(vkDestroyInstance);
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n || !pd) {
        printf("FAIL no GPU\n");
        return 1;
    }
    uint32_t en = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &en, NULL);
    VkExtensionProperties *e = calloc(en ? en : 1, sizeof(*e));
    vkEnumerateDeviceExtensionProperties(pd, NULL, &en, e);
    int listed = 0, spec = 0, gpl = 0;
    for (uint32_t i = 0; i < en; i++) {
        if (!strcmp(e[i].extensionName, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME)) listed = 1, spec = (int)e[i].specVersion;
        gpl |= !strcmp(e[i].extensionName, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
    }
    free(e);
    printf("listed: %d spec=%d\n", listed, spec);
    printf("gpl: %d\n", gpl);

    float prio = 1;
    VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    const char *ext[] = {VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &q, 0, NULL, 1, ext, NULL};
    VkDevice dev = VK_NULL_HANDLE;
    VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
    printf("device: %d\n", r);
    if (r != VK_SUCCESS) {
        vkDestroyInstance(inst, NULL);
        return 1;
    }
    int rc = 0;
    if (*mode) {
        PFN_vkCreateGraphicsPipelines cgp = (PFN_vkCreateGraphicsPipelines)vkGetDeviceProcAddr(dev, "vkCreateGraphicsPipelines");
        VkPipelineLibraryCreateInfoKHR lci = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
        VkPipelineCreateFlags2CreateInfo f2 = {VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
        VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gci.basePipelineIndex = -1;
        if (!strcmp(mode, "libbit")) gci.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
        if (!strcmp(mode, "libinfo")) {
            VkPipeline fake = (VkPipeline)(uintptr_t)0x1234;
            lci.libraryCount = 1;
            lci.pLibraries = &fake;
            gci.pNext = &lci;
        }
        if (!strcmp(mode, "flags2")) {
            f2.flags = VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR;
            gci.pNext = &f2;
        }
        VkPipeline p = (VkPipeline)(uintptr_t)0xdead;
        VkResult pr = cgp(dev, VK_NULL_HANDLE, 1, &gci, NULL, &p);
        printf("%s: %d\n", mode, pr);
        printf("handle: %d\n", p != VK_NULL_HANDLE);
        rc = pr == VK_ERROR_FEATURE_NOT_PRESENT ? 0 : 1;
    }
    ((PFN_vkDestroyDevice)vkGetDeviceProcAddr(dev, "vkDestroyDevice"))(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return rc;
}
