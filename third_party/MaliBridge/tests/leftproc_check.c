/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * leftproc_check: a program whose device the server leaves registered after the program's exit, with a
 * dirty pipeline cache of the server's own (a compute pipeline made in an app cache first, as vkd3d-proton
 * and DXVK do). A player log (0.5.6): a driver fault in vkEndCommandBuffer was contained, the device
 * stopped and 'left as it is' at the program's exit; 7 s later the pipeline-cache saver reached that
 * device's cache and read its process record, freed at the exit, and the server died (SIGSEGV).
 *
 *   leftproc_check stopped   (the server with VKBRIDGE_TEST_CRASH_CMD=vkEndCommandBuffer) the first End faults,
 *                            the device is stopped; the program sees it lost and exits without destroying it
 *   leftproc_check syncfd    (the server with VKBRIDGE_SYNCFD_EXPORT_MS below VKBRIDGE_TEST_SYNCFD_HOLD_MS) a
 *                            sync-fd export of a signalled semaphore is held in the driver; the program exits
 *                            without destroying its device, which the server then leaves alive
 *   leftproc_check stoppedmem as stopped, with 128 MB of device memory allocated (and never freed) first: what the server
 *                            gives back of a stopped device after its program's exit (host/leftproc_test.sh steps 5-7)
 *   leftproc_check twoconn   no device: the main thread and a second thread each hold a server connection, then the program is
 *                            gone (_exit): both connections end together (host/leaverace_test.sh)
 *   leftproc_check plain     only the pipeline: a later program on the same server
 * LEFTPROC_END=device (stopped modes): after the loss the program destroys its device, then its instance, before it exits;
 * LEFTPROC_END=instance: it destroys only its instance (its device still alive), then exits (host/chargeleft_test.sh).
 * Prints "pid N" first, one line per step, "OK: ..." / "FAILED: ..." last. Exits with _exit (a killed game):
 * nothing is destroyed.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures, checks;

static void check(int ok, const char *what, int r)
{
    checks++;
    if (!ok) failures++;
    printf("%s %s (%d)\n", ok ? "PASS" : "FAIL", what, r);
    fflush(stdout);
}

/* an empty compute shader: void main() {} with local size 1x1x1 */
static const uint32_t empty_comp[] = {
    0x07230203, 0x00010000, 0, 6, 0,
    (2u << 16) | 17, 1,                               /* OpCapability Shader */
    (3u << 16) | 14, 0, 1,                            /* OpMemoryModel Logical GLSL450 */
    (5u << 16) | 15, 5, 4, 0x6e69616d, 0,             /* OpEntryPoint GLCompute %4 "main" */
    (6u << 16) | 16, 4, 17, 1, 1, 1,                  /* OpExecutionMode %4 LocalSize 1 1 1 */
    (2u << 16) | 19, 2,                               /* %2 = OpTypeVoid */
    (3u << 16) | 33, 3, 2,                            /* %3 = OpTypeFunction %2 */
    (5u << 16) | 54, 2, 4, 0, 3,                      /* %4 = OpFunction %2 None %3 */
    (2u << 16) | 248, 5,                              /* %5 = OpLabel */
    (1u << 16) | 253,                                 /* OpReturn */
    (1u << 16) | 56,                                  /* OpFunctionEnd */
};

 /* LEFTPROC_EXTRA_CONN_S=<s> (host/exittime_test.sh step 3): a thread asks the server something and ends (the server's connection of
 * that thread ends, as a probe's does), then the program waits that long before the rest: its FIRST connection ends long before its last */
static void *extra_conn(void *arg)
{
    PFN_vkEnumeratePhysicalDevices f = (PFN_vkEnumeratePhysicalDevices)((void **)arg)[1];
    uint32_t n = 0;
    f((VkInstance)((void **)arg)[0], &n, NULL);
    return NULL;
}

static volatile int twoconn_ready;
static void *hold_conn(void *arg)
{
    extra_conn(arg);
    twoconn_ready = 1;
    for (;;) sleep(1);
    return NULL;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "stopped";
    int syncfd = !strcmp(mode, "syncfd"), withmem = !strcmp(mode, "stoppedmem"), plain = !strcmp(mode, "plain");
    alarm(60);
    printf("pid %d\n", (int)getpid());
    fflush(stdout);
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return printf("FAILED: loader: %s\n", dlerror()), 2;
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst;
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-leftproc-check", 1, "vkd3d", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst)) return printf("FAILED: vkCreateInstance\n"), 1;
    if (!strcmp(mode, "twoconn")) {
        void *a[2] = {inst, (void *)gipa(inst, "vkEnumeratePhysicalDevices")};
        pthread_t th;
        uint32_t cnt = 0;
        ((PFN_vkEnumeratePhysicalDevices)a[1])(inst, &cnt, NULL); /* the main thread's own connection */
        if (pthread_create(&th, NULL, hold_conn, a)) return printf("FAILED: thread\n"), 1;
        for (int i = 0; i < 100 && !twoconn_ready; i++) usleep(50000);
        printf("OK: two connections held, exiting\n");
        fflush(stdout);
        _exit(0);
    }
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (((PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices"))(inst, &n, &pd) < 0 || !n)
        return printf("FAILED: no physical device\n"), 1;
    {
        const char *ex = getenv("LEFTPROC_EXTRA_CONN_S");
        if (ex && atoi(ex) > 0) {
            void *a[2] = {inst, (void *)gipa(inst, "vkEnumeratePhysicalDevices")};
            pthread_t th;
            if (!pthread_create(&th, NULL, extra_conn, a)) pthread_join(th, NULL);
            sleep((unsigned)atoi(ex));
            /* LEFTPROC_EXTRA_CONN_TWICE=1 (exittime_test.sh step 4): a second such connection, so the program is still connected with
             * connection ends that far apart */
            if (getenv("LEFTPROC_EXTRA_CONN_TWICE") && !pthread_create(&th, NULL, extra_conn, a)) pthread_join(th, NULL);
        }
    }
    uint32_t nq = 0, qfam;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties qprops =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    qprops(pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    qprops(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    if (qfam == nq) return printf("FAILED: no graphics queue\n"), 1;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    const char *exts[] = {VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, syncfd ? 1u : 0u, syncfd ? exts : NULL, NULL};
    VkDevice dev;
    VkResult r = ((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))(pd, &dci, NULL, &dev);
    if (r) return printf("FAILED: vkCreateDevice (%d)\n", r), 1;
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
#define D(name) PFN_##name name = (PFN_##name)gdpa(dev, #name)
    D(vkGetDeviceQueue); D(vkCreatePipelineCache); D(vkCreateShaderModule); D(vkCreatePipelineLayout); D(vkCreateComputePipelines);
    D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer); D(vkQueueSubmit);
    D(vkCreateFence); D(vkWaitForFences); D(vkCreateSemaphore); D(vkGetSemaphoreFdKHR); D(vkCmdPipelineBarrier);
    D(vkAllocateMemory);
#undef D
    VkQueue queue;
    vkGetDeviceQueue(dev, qfam, 0, &queue);

    /* the server's pipeline cache of this device made dirty: a pipeline in an app cache */
    VkPipelineCacheCreateInfo cci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    VkPipelineCache cache;
    r = vkCreatePipelineCache(dev, &cci, NULL, &cache);
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(empty_comp), empty_comp};
    VkShaderModule sm = VK_NULL_HANDLE;
    if (!r) r = vkCreateShaderModule(dev, &smi, NULL, &sm);
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout pl = VK_NULL_HANDLE;
    if (!r) r = vkCreatePipelineLayout(dev, &pli, NULL, &pl);
    VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                       {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL},
                                       pl, VK_NULL_HANDLE, -1};
    VkPipeline pipe = VK_NULL_HANDLE;
    if (!r) r = vkCreateComputePipelines(dev, cache, 1, &cpi, NULL, &pipe);
    check(r == VK_SUCCESS && pipe, "a compute pipeline made in an app pipeline cache", r);

    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qfam};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &ai, &cb);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f;
    vkCreateFence(dev, &fci, NULL, &f);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};

    if (withmem) {
        /* 2 x 64 MB of the first memory type, never freed: a game's textures at its crash */
        int ok = 1;
        for (int i = 0; i < 2; i++) {
            VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, 64ull << 20, 0};
            VkDeviceMemory mem;
            r = vkAllocateMemory(dev, &mai, NULL, &mem);
            ok = ok && r == VK_SUCCESS;
        }
        check(ok, "128 MB of device memory allocated", r);
        sleep(6); /* one of the server's 5 s memory lines counts it */
    }
    if (plain) {
        /* nothing more: the pipeline above on a server that holds a stopped device. LEFTPROC_HOLD_FILE=<path> (host/exittime_test.sh):
         * after its pipeline, it waits (up to 30 s) for that file to exist before its _exit: an exit just after another
         * program's contained fault */
        const char *hold = getenv("LEFTPROC_HOLD_FILE");
        if (hold && *hold) {
            printf("holding until %s exists\n", hold);
            fflush(stdout);
            for (int i = 0; i < 3000 && access(hold, F_OK) != 0; i++) usleep(10000);
        }
    } else if (!syncfd) {
        /* the End faults in the server (VKBRIDGE_TEST_CRASH_CMD): the device is stopped */
        int lost = 0;
        for (int round = 0; round < 3 && !lost; round++) {
            vkBeginCommandBuffer(cb, &bi);
            VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            vkEndCommandBuffer(cb);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
            r = vkQueueSubmit(queue, 1, &si, f);
            if (r == VK_SUCCESS) r = vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull);
            lost = r == VK_ERROR_DEVICE_LOST;
        }
        check(lost, "the device is lost after the faulting end", r);
        const char *end = getenv("LEFTPROC_END");
        if (end && (!strcmp(end, "device") || !strcmp(end, "instance"))) {
            if (!strcmp(end, "device")) ((PFN_vkDestroyDevice)gdpa(dev, "vkDestroyDevice"))(dev, NULL);
            ((PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance"))(inst, NULL);
            printf("destroyed: %s\n", end);
            fflush(stdout);
            usleep(300000); /* the destroys reach the server before the exit */
        }
    } else {
        /* a semaphore signalled by an empty batch, exported as a sync fd: the server holds the driver's call */
        VkExportSemaphoreCreateInfo esi = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, NULL, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &esi, 0};
        VkSemaphore sem = VK_NULL_HANDLE;
        r = vkCreateSemaphore(dev, &sci, NULL, &sem);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, 1, &sem};
        if (!r) r = vkQueueSubmit(queue, 1, &si, f);
        if (!r) r = vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull);
        int fd = -2;
        VkSemaphoreGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, NULL, sem, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        if (!r && vkGetSemaphoreFdKHR) r = vkGetSemaphoreFdKHR(dev, &gi, &fd);
        check(r == VK_SUCCESS && fd == -1, "the sync-fd export is answered at the server's deadline with fd -1", fd);
    }
    if (failures) printf("FAILED: %d of %d checks (%s)\n", failures, checks, mode);
    else printf("OK: %d checks (%s)\n", checks, mode);
    fflush(stdout);
    _exit(failures ? 1 : 0);
}
