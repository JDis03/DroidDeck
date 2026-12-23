/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * swaplog_check: the swapchain lines in the client's log (client/wsi.c: "swapchain #N for <program>: ..." at creation and
 * "swapchain #N for <program> ended: ..." at destruction), for a headless swapchain made by this program:
 *
 *   swaplog_check --mode FIFO|MAILBOX [--images N]
 *
 * Makes one swapchain (N images asked, default 3, that present mode), acquires two images before presenting either (so at
 * most 2 are held at once), presents both, acquires and presents a third, destroys it. host/swaplog_test.sh reads the lines.
 * One line per step, "OK: ..." / "FAILED: ..." last (exit 0 / 1).
 */
#define _GNU_SOURCE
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
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkCreateDevice);
I(vkGetDeviceQueue); I(vkCreateHeadlessSurfaceEXT); I(vkDestroySurfaceKHR); I(vkCreateSwapchainKHR); I(vkGetSwapchainImagesKHR);
I(vkAcquireNextImageKHR); I(vkQueuePresentKHR); I(vkDestroySwapchainKHR); I(vkCreateFence); I(vkWaitForFences); I(vkResetFences);
I(vkDeviceWaitIdle); I(vkDestroyDevice); I(vkDestroyFence);
#undef I

static int fails;
static void step(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

static VkPhysicalDevice pd;
static VkQueue queue;


static int acquire_one(VkSwapchainKHR sc, uint32_t *idx)
{
    VkFence f;
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(dev, &fci, NULL, &f);
    VkResult r = vkAcquireNextImageKHR(dev, sc, 5000000000ull, VK_NULL_HANDLE, f, idx);
    if (r >= 0) vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull);
    vkDestroyFence(dev, f, NULL);
    return r >= 0;
}

static int present_one(VkSwapchainKHR sc, uint32_t idx)
{
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 0, NULL, 1, &sc, &idx, NULL};
    return vkQueuePresentKHR(queue, &pi) >= 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t want = 3;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode = !strcmp(argv[++i], "MAILBOX") ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
        else if (!strcmp(argv[i], "--images") && i + 1 < argc) want = (uint32_t)atoi(argv[++i]);
    }
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) {
        printf("FAILED: loader: %s\n", dlerror());
        return 2;
    }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    const char *iexts[2] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "swaplog-check", 1, "vkbridge", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 2, iexts};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAILED: setup: vkCreateInstance\n");
        return 2;
    }
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkCreateDevice); G(vkGetDeviceQueue);
    G(vkCreateHeadlessSurfaceEXT); G(vkDestroySurfaceKHR); G(vkCreateSwapchainKHR); G(vkGetSwapchainImagesKHR);
    G(vkAcquireNextImageKHR); G(vkQueuePresentKHR); G(vkDestroySwapchainKHR); G(vkCreateFence); G(vkWaitForFences);
    G(vkResetFences); G(vkDeviceWaitIdle); G(vkDestroyDevice); G(vkDestroyFence);
#undef G
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) {
        printf("FAILED: setup: no GPU\n");
        return 2;
    }
    uint32_t nq = 16;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < nq && family == UINT32_MAX; i++)
        if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) family = i;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, family, 1, &prio};
    const char *dexts[1] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 1, dexts, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAILED: setup: vkCreateDevice\n");
        return 2;
    }
    vkGetDeviceQueue(dev, family, 0, &queue);

    VkSurfaceKHR s;
    VkHeadlessSurfaceCreateInfoEXT hci = {VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    VkSwapchainKHR sc;
    VkSwapchainCreateInfoKHR sci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, VK_NULL_HANDLE, want, VK_FORMAT_B8G8R8A8_UNORM,
                                    VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, {64, 64}, 1,
                                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE,
                                    0, NULL, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                    mode, VK_TRUE, VK_NULL_HANDLE};
    step(!vkCreateHeadlessSurfaceEXT(inst, &hci, NULL, &s), "surface");
    sci.surface = s;
    step(!vkCreateSwapchainKHR(dev, &sci, NULL, &sc), "swapchain created");
    uint32_t a = 0, b = 0, c = 0;
    step(acquire_one(sc, &a) && acquire_one(sc, &b) && a != b, "two images acquired before any present");
    step(present_one(sc, a) && present_one(sc, b), "both presented");
    step(acquire_one(sc, &c) && present_one(sc, c), "a third acquired and presented");
    vkDeviceWaitIdle(dev);
    vkDestroySwapchainKHR(dev, sc, NULL);
    vkDestroySurfaceKHR(inst, s, NULL);
    vkDestroyDevice(dev, NULL);
    if (fails) {
        printf("FAILED: %d step(s)\n", fails);
        return 1;
    }
    printf("OK: swapchain made, 2 acquired at once, 3 presented, destroyed\n");
    return 0;
}
