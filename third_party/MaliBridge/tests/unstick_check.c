/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * unstick_check: a timeline signal that never comes (host/unstick_test.sh).
 * Why: Resident Evil Village on a Mali-G925 r49p1 tablet sits on 'Loading...' for good in about half the starts, the GPU idle,
 * after a GPU fault the driver logged and hid; no log said whether the driver dropped the work of a submission caught by the fault
 * (its timeline signal never comes) or the game never submitted what it waits for. The server's stuck-timeline lines
 * (server_wait.c) say which; VKBRIDGE_FAULT_UNSTICK=1 signals a dropped one from the host. The host has no such driver: the
 * server's VKBRIDGE_TEST_UNSTICK_DROP=1 sends the first vkQueueSubmit with its signals left out.
 * The program (Vulkan 1.2, timeline semaphores): the host signals a gate timeline G to 1; submission 1 (empty) waits for G >= 1
 * and signals timeline S to 1. Then, for up to <secs> seconds (argv[1], default 3), it waits for S >= 1 with a 0.9 s timeout, again
 * after each timeout, while a second thread makes an empty submission every 100 ms (a game's loading-screen frames: the server
 * checks after submissions).
 * With argv[2] = "nosig" it waits on a timeline N that nothing signals instead (the game's own wait).
 * Prints "wait: reached after X s" or "wait: not reached after X s", then "OK: ..." / "FAILED: ..." last.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkCreateDevice);
I(vkGetDeviceProcAddr); I(vkDestroyInstance); I(vkGetDeviceQueue); I(vkQueueSubmit); I(vkDeviceWaitIdle); I(vkDestroyDevice);
I(vkGetPhysicalDeviceProperties); I(vkCreateSemaphore); I(vkDestroySemaphore); I(vkWaitSemaphores); I(vkSignalSemaphore);
I(vkGetSemaphoreCounterValue);
#undef I

#define FAIL(...) do { printf("FAILED: " __VA_ARGS__); printf("\n"); return 1; } while (0)

static VkDevice dev;
static VkQueue q;
static volatile int stop;
static int subs;

static void *submitter(void *arg)
{
    (void)arg;
    VkSubmitInfo empty = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, 0, NULL};
    while (!stop) {
        if (vkQueueSubmit(q, 1, &empty, VK_NULL_HANDLE) == VK_SUCCESS) subs++;
        struct timespec ts = {0, 100000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static VkSemaphore timeline(void)
{
    VkSemaphoreTypeCreateInfo tci = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci, 0};
    VkSemaphore s = VK_NULL_HANDLE;
    return vkCreateSemaphore(dev, &sci, NULL, &s) ? VK_NULL_HANDLE : s;
}

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 3.0;
    int nosig = argc > 2 && !strcmp(argv[2], "nosig");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) FAIL("loader: %s", dlerror());
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-unstick-check", 1, "vkbridge", 1, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) FAIL("vkCreateInstance");
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr);
    G(vkDestroyInstance); G(vkGetPhysicalDeviceProperties);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) FAIL("no physical device");
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(pd, &pp);
    if (pp.apiVersion < VK_API_VERSION_1_2) {
        printf("SKIP: the device is Vulkan 1.%u\n", VK_API_VERSION_MINOR(pp.apiVersion));
        return 0;
    }
    uint32_t nq = 0, qfam;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkPhysicalDeviceTimelineSemaphoreFeatures tf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, NULL, VK_TRUE};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &tf, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (qfam == nq || vkCreateDevice(pd, &dci, NULL, &dev)) FAIL("vkCreateDevice (timelineSemaphore)");
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkQueueSubmit); G(vkDeviceWaitIdle); G(vkDestroyDevice); G(vkCreateSemaphore); G(vkDestroySemaphore);
    G(vkWaitSemaphores); G(vkSignalSemaphore); G(vkGetSemaphoreCounterValue);
#undef G
    if (!vkWaitSemaphores || !vkSignalSemaphore || !vkGetSemaphoreCounterValue) FAIL("no timeline semaphore commands");
    vkGetDeviceQueue(dev, qfam, 0, &q);

    VkSemaphore g = timeline(), s = timeline(), ns = timeline();
    if (!g || !s || !ns) FAIL("vkCreateSemaphore (timeline)");
    VkSemaphoreSignalInfo gs = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, g, 1};
    if (vkSignalSemaphore(dev, &gs)) FAIL("vkSignalSemaphore (the gate)");
    printf("semaphores: gate %p, signalled %p, never signalled %p\n", (void *)g, (void *)s, (void *)ns);

    /* submission 1: waits for G >= 1 (met), signals S to 1 */
    uint64_t wv = 1, sv = 1;
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo tsi = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 1, &wv, 1, &sv};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &tsi, 1, &g, &stage, 0, NULL, 1, &s};
    if (vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE)) FAIL("vkQueueSubmit (submission 1)");

    VkSemaphore w = nosig ? ns : s;
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &w, &sv};
    subs = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, submitter, NULL)) FAIL("pthread_create");
    double t0 = now_s();
    VkResult r = VK_TIMEOUT;
    while (now_s() - t0 < secs) {
        r = vkWaitSemaphores(dev, &wi, 900000000ull); /* under the server's 1 s grace minimum: never extended */
        if (r != VK_TIMEOUT) break;
    }
    double took = now_s() - t0;
    stop = 1;
    pthread_join(th, NULL);
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(dev, w, &v);
    if (r == VK_SUCCESS) printf("wait: reached after %.1f s (value %llu, %d submissions)\n", took, (unsigned long long)v, subs);
    else if (r == VK_TIMEOUT) printf("wait: not reached after %.1f s (value %llu, %d submissions)\n", took, (unsigned long long)v, subs);
    else FAIL("vkWaitSemaphores returned %d", r);
    /* end clean: what was never signalled is signalled from here */
    uint64_t sval = 0;
    vkGetSemaphoreCounterValue(dev, s, &sval);
    if (sval < 1) {
        VkSemaphoreSignalInfo ss = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, s, 1};
        vkSignalSemaphore(dev, &ss);
    }
    vkDeviceWaitIdle(dev);
    vkDestroySemaphore(dev, g, NULL), vkDestroySemaphore(dev, s, NULL), vkDestroySemaphore(dev, ns, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    printf("OK: %s\n", r == VK_SUCCESS ? "reached" : "not reached");
    return 0;
}
