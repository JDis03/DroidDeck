/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * getqueue_check: vkGetDeviceQueue / vkGetDeviceQueue2 for a queue the device was not made with, through the bridge
 * (host/getqueue_test.sh). A Huawei Maleoon 910 player's server faulted at address 0x0 in vkGetDeviceQueue on every
 * Steam web helper device, right after the device was made (pc in Android's libvulkan.so: its trampoline writes the
 * loader's dispatch into the queue the driver returned, and a driver answering "no such queue" returns NULL).
 * Makes a device with one queue of family 0, asks for (0, 1) and for (family count, 0) and the same through
 * vkGetDeviceQueue2, then takes (0, 0) and submits an empty batch and waits: the device must still work.
 * --protfeat / --protfeat11: first prints the protectedMemory the bridge reports (VkPhysicalDeviceProtectedMemoryFeatures and
 * VkPhysicalDeviceVulkan11Features), then makes the device with protectedMemory turned on whatever was reported, in
 * VkPhysicalDeviceProtectedMemoryFeatures or in VkPhysicalDeviceVulkan11Features (host/protmem_test.sh).
 * Prints "OK: ..." or "FAILED: ..." last; exit 0 / 1.
 */
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    int multi = argc > 1 && !strcmp(argv[1], "--multi");
    int two = argc > 1 && !strcmp(argv[1], "--twoinfo"); /* --twoinfo: family 0 made twice, flags 0 x1 and PROTECTED x1 (spec VUID 02802) */
    int gap = argc > 1 && !strcmp(argv[1], "--twogap"); /* --twogap: flags 0 x1 + PROTECTED x2 on family 0; vkGetDeviceQueue(0, 1) has no flags-0 queue: none */
    int prot = argc > 1 && !strcmp(argv[1], "--protflag"); /* --protflag: ANGLE's calls: family 0 x2 made with the protected flag, vkGetDeviceQueue(0, 0) with none */ /* --multi: up to 2 families with up to 2 queues each (the server's create-info line) */
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: loader: %s\n", dlerror());
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "getqueue_check", 1, "getqueue_check", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst;
    if (((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst)) {
        printf("FAILED: vkCreateInstance\n");
        return 1;
    }
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (((PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices"))(inst, &n, &pd) < 0 || !n) {
        printf("FAILED: no physical device\n");
        return 1;
    }
    int pfeat = argc > 1 && !strcmp(argv[1], "--protfeat"), pfeat11 = argc > 1 && !strcmp(argv[1], "--protfeat11");
    VkPhysicalDeviceProtectedMemoryFeatures pmf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES};
    VkPhysicalDeviceVulkan11Features v11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    if (pfeat || pfeat11) {
        PFN_vkGetPhysicalDeviceFeatures2 f2q = (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2");
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &pmf};
        f2q(pd, &f2);
        f2.pNext = &v11;
        f2q(pd, &f2);
        printf("reported: protectedMemory %u (ProtectedMemoryFeatures), %u (Vulkan11Features)\n", pmf.protectedMemory, v11.protectedMemory);
        memset(&v11, 0, sizeof(v11));
        v11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        pmf.pNext = NULL;
        pmf.protectedMemory = v11.protectedMemory = VK_TRUE;
    }
    uint32_t families = 0;
    ((PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties"))(pd, &families, NULL);
    float prio[2] = {1.0f, 1.0f};
    VkDeviceQueueCreateInfo qcis[2] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, prio},
                                       {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 1, 1, prio}};
    uint32_t nci = 1, made_in_0 = 1;
    if (multi) {
        VkQueueFamilyProperties fp[8];
        uint32_t nf = 8;
        ((PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties"))(pd, &nf, fp);
        nci = nf < 2 ? nf : 2;
        for (uint32_t i = 0; i < nci; i++) qcis[i].queueCount = fp[i].queueCount < 2 ? fp[i].queueCount : 2;
        made_in_0 = qcis[0].queueCount;
        printf("multi: %u create info(s), family 0 with %u queue(s)\n", nci, made_in_0);
    }
    if (two || gap) {
        qcis[1].queueFamilyIndex = 0;
        if (gap) qcis[1].queueCount = 2;
        qcis[1].flags = VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT;
        nci = 2;
        made_in_0 = 1;
    }
    if (prot) {
        qcis[0].flags = VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT;
        qcis[0].queueCount = 2;
        made_in_0 = 2;
    }
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, pfeat ? (void *)&pmf : pfeat11 ? (void *)&v11 : NULL, 0, nci, qcis, 0, NULL, 0, NULL, NULL};
    VkDevice dev;
    VkResult r = ((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))(pd, &dci, NULL, &dev);
    if (r) {
        printf("FAILED: vkCreateDevice %d\n", r);
        return 1;
    }
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
#define G(name) PFN_##name name = (PFN_##name)gdpa(dev, #name)
    G(vkGetDeviceQueue); G(vkGetDeviceQueue2); G(vkQueueSubmit); G(vkQueueWaitIdle); G(vkDestroyDevice);
#undef G
    VkQueue bad[4] = {(VkQueue)1, (VkQueue)1, (VkQueue)1, (VkQueue)1};
    vkGetDeviceQueue(dev, 0, made_in_0, &bad[0]); /* index past the queues made */
    vkGetDeviceQueue(dev, families, 0, &bad[1]); /* a family the device does not have */
    if (vkGetDeviceQueue2) {
        VkDeviceQueueInfo2 qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2, NULL, 0, 0, made_in_0};
        vkGetDeviceQueue2(dev, &qi, &bad[2]);
        qi.queueIndex = 0;
        qi.flags = VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT; /* made without that flag */
        vkGetDeviceQueue2(dev, &qi, &bad[3]);
    } else {
        bad[2] = bad[3] = VK_NULL_HANDLE;
    }
    printf("asked (0,1) (%u,0) (0,1)2 (0,0,protected)2: %s %s %s %s\n", families, bad[0] ? "queue" : "none", bad[1] ? "queue" : "none",
           bad[2] ? "queue" : "none", bad[3] ? "queue" : "none");
    VkQueue q = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &q);
    if (two || gap) {
        VkQueue n0 = VK_NULL_HANDLE, p0 = VK_NULL_HANDLE, n2 = VK_NULL_HANDLE;
        VkDeviceQueueInfo2 qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2, NULL, 0, 0, 0};
        vkGetDeviceQueue2(dev, &qi, &n2);
        qi.flags = VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT;
        vkGetDeviceQueue2(dev, &qi, &p0);
        n0 = q;
        printf("twoinfo: (0,0) flags 0 by v1 %s, by v2 %s, v2 protected %s; v1 is the normal one: %s, protected is another: %s\n", n0 ? "queue" : "none",
               n2 ? "queue" : "none", p0 ? "queue" : "none", n0 == n2 ? "yes" : "NO", p0 != n2 ? "yes" : "same handle");
        bad[3] = VK_NULL_HANDLE; /* (0, 0, protected) is made here */
        if (gap) printf("twogap: vkGetDeviceQueue(0, 1) flags 0 (only a protected queue is at index 1): %s\n", bad[0] ? "queue" : "none");
        if (!n0 || !n2 || !p0 || n0 != n2) {
            printf("FAILED: twoinfo: a queue is missing or v1 is not the normal queue\n");
            return 1;
        }
    }
    if (prot) {
        /* a lenient driver answers the queue made at (0, 0) whatever flags it was made with: so must the server, never none */
        printf("protflag: vkGetDeviceQueue(0, 0) flags 0 on a queue made with the protected flag: %s\n", q ? "queue" : "none");
        if (!q) {
            printf("FAILED: no queue for (0, 0) made with flags\n");
            return 1;
        }
        VkQueue q1 = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev, 0, 1, &q1);
        if (!q1) {
            printf("FAILED: no queue for (0, 1) made with flags\n");
            return 1;
        }
        vkGetDeviceQueue(dev, 0, 2, &bad[0]); /* past the two made: still none */
        if (bad[0]) {
            printf("FAILED: a queue past the two made came back\n");
            return 1;
        }
        bad[1] = bad[2] = bad[3] = VK_NULL_HANDLE;
    }
    if (!q) {
        printf("FAILED: no queue for (0, 0), the queue the device was made with\n");
        return 1;
    }
    for (uint32_t f = 0; multi && f < nci; f++)
        for (uint32_t i = 0; i < qcis[f].queueCount; i++) {
            VkQueue mq = VK_NULL_HANDLE;
            vkGetDeviceQueue(dev, f, i, &mq);
            if (!mq) {
                printf("FAILED: no queue for (%u, %u), a queue the device was made with\n", f, i);
                return 1;
            }
        }
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, 0, NULL};
    VkResult sr = vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    VkResult wr = sr == VK_SUCCESS ? vkQueueWaitIdle(q) : sr;
    vkDestroyDevice(dev, NULL);
    if (sr || wr) {
        printf("FAILED: the device after the asks: vkQueueSubmit %d, vkQueueWaitIdle %d\n", sr, wr);
        return 1;
    }
    if (bad[0] || bad[1] || bad[2] || bad[3]) {
        printf("FAILED: a queue the device was not made with came back as a handle\n");
        return 1;
    }
    printf("OK: queues the device was not made with came back as none; its own queue submitted and finished\n");
    return 0;
}
