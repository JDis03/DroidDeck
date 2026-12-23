/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * texelalign_check: texel buffer views at offsets that are not a multiple of 64, the way DXVK 3 makes them
 * (R32_SFLOAT, range 16 and 32, the view's own usage chained in VkBufferUsageFlags2CreateInfoKHR when the
 * device has maintenance5, else the buffer's usage alone). Three buffers: one storage-texel only, one
 * uniform-texel only, one with both usages whose views say which one they are. Each gets a view at offset
 * 16 and one at 48, and one aligned control view at 64. Prints one line per view ("view storage 16 16: 0")
 * and OK when every view was made; host/texelalign_test.sh reads the server's lines about them.
 *   cc ... -o host/out/texelalign_check tests/texelalign_check.c -ldl
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return printf("FAILED: no libvulkan.so.1\n"), 1;
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "texelalign_check", 1, NULL, 0, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst)) return printf("FAILED: vkCreateInstance\n"), 1;
#define L(name) PFN_##name name = (PFN_##name)gipa(inst, #name)
    L(vkEnumeratePhysicalDevices);
    L(vkEnumerateDeviceExtensionProperties);
    L(vkGetPhysicalDeviceQueueFamilyProperties);
    L(vkGetPhysicalDeviceMemoryProperties);
    L(vkCreateDevice);
    L(vkGetDeviceProcAddr);
#undef L
    VkPhysicalDevice pd;
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) return printf("FAILED: no physical device\n"), 1;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties ext[512];
    if (ne > 512) ne = 512;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ext);
    int m5 = 0;
    for (uint32_t i = 0; i < ne; i++) m5 |= !strcmp(ext[i].extensionName, "VK_KHR_maintenance5");

    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkPhysicalDeviceMaintenance5FeaturesKHR f5 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, NULL, VK_TRUE};
    const char *m5name = "VK_KHR_maintenance5";
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, m5 ? &f5 : NULL, 0, 1, &qci, 0, NULL, m5 ? 1u : 0u, m5 ? &m5name : NULL, NULL};
    VkDevice dev;
    VkResult r = vkCreateDevice(pd, &dci, NULL, &dev);
    if (r) return printf("FAILED: vkCreateDevice: %d\n", r), 1;
#define D(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    D(vkCreateBuffer);
    D(vkGetBufferMemoryRequirements);
    D(vkAllocateMemory);
    D(vkBindBufferMemory);
    D(vkCreateBufferView);
    D(vkDestroyBufferView);
    D(vkDestroyBuffer);
    D(vkFreeMemory);
    D(vkDestroyDevice);
#undef D
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);

    static const struct { const char *name; VkBufferUsageFlags buf; VkBufferUsageFlags view[3]; } kinds[] = {
        {"storage", VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT, {0, 0, 0}},
        {"uniform", VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, {0, 0, 0}},
        /* both usages on the buffer, the view says which (DXVK 3 with maintenance5) */
        {"both", VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT,
         {VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT}},
    };
    static const VkDeviceSize offs[3] = {16, 48, 64}, ranges[3] = {16, 32, 16};
    int bad = 0;
    for (unsigned k = 0; k < 3; k++) {
        if (k == 2 && !m5) { printf("view both: SKIP (no maintenance5)\n"); continue; }
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, kinds[k].buf, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
        VkBuffer b;
        if (vkCreateBuffer(dev, &bci, NULL, &b)) return printf("FAILED: vkCreateBuffer %s\n", kinds[k].name), 1;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, b, &req);
        uint32_t t = 0;
        while (t < mp.memoryTypeCount && !(req.memoryTypeBits & (1u << t))) t++;
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, t};
        VkDeviceMemory mem;
        if (vkAllocateMemory(dev, &mai, NULL, &mem) || vkBindBufferMemory(dev, b, mem, 0)) return printf("FAILED: memory %s\n", kinds[k].name), 1;
        for (unsigned v = 0; v < 3; v++) {
            VkBufferUsageFlags2CreateInfoKHR u = {VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR, NULL, kinds[k].view[v]};
            VkBufferViewCreateInfo vci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, kinds[k].view[v] ? &u : NULL, 0, b, VK_FORMAT_R32_SFLOAT,
                                          offs[v], ranges[v]};
            VkBufferView view = VK_NULL_HANDLE;
            r = vkCreateBufferView(dev, &vci, NULL, &view);
            const char *what = kinds[k].view[v] == VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT ? "storage"
                               : kinds[k].view[v] == VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT ? "uniform" : kinds[k].name;
            printf("view %s %llu %llu: %d\n", what, (unsigned long long)offs[v], (unsigned long long)ranges[v], r);
            bad |= r != VK_SUCCESS;
            if (view) vkDestroyBufferView(dev, view, NULL);
        }
        vkDestroyBuffer(dev, b, NULL);
        vkFreeMemory(dev, mem, NULL);
    }
    vkDestroyDevice(dev, NULL);
    printf(bad ? "FAILED: a view was refused\n" : "OK\n");
    return bad;
}
