/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * bgcompile_check: a game's own pipeline compiles next to background ones, as our DXVK state cache makes them (its replay threads are
 * named "mb-statecache-<n>" and compile pipelines the game may ask for later). host/bgcompile_test.sh runs it with the server's compile
 * gate down to one slot (VKBRIDGE_COMPILE_THREADS=1, what a phone with little free memory gets) and every compile held in the gate for a
 * fixed time (VKBRIDGE_TEST_COMPILE_MS), and reads how long the game's creates took.
 *
 *   bgcompile_check [--bg N] [--game K] [--delay-ms D] [--bg-name P] [--tag T]
 *
 * N background threads (default 2), each named P<i> (default "mb-statecache-") before its first Vulkan call, create and destroy one
 * compute pipeline after another until the end. After D ms (default 400) a thread named "dxvk-cs" (DXVK's command thread, where a game's
 * pipelines are compiled at their first draw on a driver without pipeline libraries) creates K pipelines (default 10) one after another
 * and times each create. Then the background threads run 300 ms more and stop.
 * Every pipeline differs (a specialization constant the shader does not read: another create, the same code).
 * Prints "game <tag> n=K mean_ms=M max_ms=X", "bg <tag> threads=N creates=C", and "OK: ..." / "FAILED: ..." last (FAILED only for set-up
 * errors or a failed create).
 */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

static const uint32_t spv_comp[] = {
#include "bitwise_comp.inc"
};

typedef struct {
    uint32_t x;
    float f;
    uint32_t v[2], m[2];
} cpush;

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkShaderModule mod;
static VkPipelineLayout layout;
static volatile int stop_bg;
static int fails;
static uint32_t spec_next = 1;
static pthread_mutex_t spec_lock = PTHREAD_MUTEX_INITIALIZER;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkCreateDevice);
I(vkGetDeviceProcAddr); I(vkDestroyInstance); I(vkDestroyDevice); I(vkCreateShaderModule); I(vkDestroyShaderModule);
I(vkCreatePipelineLayout); I(vkDestroyPipelineLayout); I(vkCreateComputePipelines); I(vkDestroyPipeline);
I(vkCreateDescriptorSetLayout); I(vkDestroyDescriptorSetLayout);
#undef I

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* one new compute pipeline (its own specialization value), made and destroyed; the create's time in ms, < 0 on failure */
static double one_create(void)
{
    pthread_mutex_lock(&spec_lock);
    uint32_t val = spec_next++;
    pthread_mutex_unlock(&spec_lock);
    VkSpecializationMapEntry me = {77, 0, sizeof(val)};
    VkSpecializationInfo si = {1, &me, sizeof(val), &val};
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &si;
    ci.layout = layout;
    ci.basePipelineIndex = -1;
    VkPipeline p = VK_NULL_HANDLE;
    double t0 = now_ms();
    VkResult r = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p);
    double ms = now_ms() - t0;
    if (r != VK_SUCCESS || !p) return -1;
    vkDestroyPipeline(dev, p, NULL);
    return ms;
}

typedef struct {
    char name[16];
    int creates, failed;
} bg_arg;

static void *bg_thread(void *v)
{
    bg_arg *b = v;
    prctl(PR_SET_NAME, b->name, 0, 0, 0); /* before its first Vulkan call: its connection's hello carries the name */
    while (!__atomic_load_n(&stop_bg, __ATOMIC_ACQUIRE)) {
        if (one_create() < 0) {
            b->failed++;
            break;
        }
        b->creates++;
    }
    return NULL;
}

typedef struct {
    int k, delay_ms, failed;
    double sum, max;
} game_arg;

static void *game_thread(void *v)
{
    game_arg *g = v;
    prctl(PR_SET_NAME, "dxvk-cs", 0, 0, 0);
    usleep((useconds_t)g->delay_ms * 1000);
    for (int i = 0; i < g->k; i++) {
        double ms = one_create();
        if (ms < 0) {
            g->failed++;
            break;
        }
        printf("game create %d ms=%.1f\n", i + 1, ms);
        g->sum += ms;
        if (ms > g->max) g->max = ms;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int nbg = 2, k = 10, delay = 400;
    const char *bgname = "mb-statecache-", *tag = "run";
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--bg")) nbg = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--game")) k = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--delay-ms")) delay = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--bg-name")) bgname = argv[i + 1];
        else if (!strcmp(argv[i], "--tag")) tag = argv[i + 1];
    }
    if (nbg < 0 || nbg > 8 || k < 1 || k > 100) {
        printf("FAILED: bad arguments\n");
        return 2;
    }
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAILED: no libvulkan\n"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "bgcompile_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) { printf("FAILED: vkCreateInstance\n"); return 1; }
#define L(name) name = (PFN_##name)gipa(inst, #name)
    L(vkEnumeratePhysicalDevices); L(vkGetPhysicalDeviceQueueFamilyProperties); L(vkCreateDevice); L(vkGetDeviceProcAddr);
    L(vkDestroyInstance);
#undef L
    uint32_t n = 1;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) { printf("FAILED: no GPU\n"); return 1; }
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t qfam = 0;
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT)) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) { printf("FAILED: vkCreateDevice\n"); return 1; }
#define D_(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    D_(vkDestroyDevice); D_(vkCreateShaderModule); D_(vkDestroyShaderModule); D_(vkCreatePipelineLayout); D_(vkDestroyPipelineLayout);
    D_(vkCreateComputePipelines); D_(vkDestroyPipeline); D_(vkCreateDescriptorSetLayout); D_(vkDestroyDescriptorSetLayout);
#undef D_
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_comp), spv_comp};
    VkDescriptorSetLayoutBinding bind = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &bind};
    VkDescriptorSetLayout dsl;
    VkPushConstantRange cpr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cpush)};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &cpr};
    if (vkCreateShaderModule(dev, &smci, NULL, &mod) || vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl) ||
        vkCreatePipelineLayout(dev, &plci, NULL, &layout)) {
        printf("FAILED: shader module or layouts\n");
        return 1;
    }
    /* one create on this thread first: the device's first pipeline (the server's lazy set-ups) is nobody's wait */
    if (one_create() < 0) { printf("FAILED: first create\n"); return 1; }

    pthread_t bt[8], gt;
    bg_arg ba[8];
    memset(ba, 0, sizeof(ba));
    for (int i = 0; i < nbg; i++) {
        snprintf(ba[i].name, sizeof(ba[i].name), "%s%d", bgname, i);
        pthread_create(&bt[i], NULL, bg_thread, &ba[i]);
    }
    game_arg ga = {k, delay, 0, 0, 0};
    pthread_create(&gt, NULL, game_thread, &ga);
    pthread_join(gt, NULL);
    usleep(300 * 1000);
    __atomic_store_n(&stop_bg, 1, __ATOMIC_RELEASE);
    int bc = 0, bf = 0;
    for (int i = 0; i < nbg; i++) {
        pthread_join(bt[i], NULL);
        bc += ba[i].creates;
        bf += ba[i].failed;
    }
    printf("game %s n=%d mean_ms=%.0f max_ms=%.0f\n", tag, k, ga.failed ? -1.0 : ga.sum / k, ga.max);
    printf("bg %s threads=%d creates=%d failed=%d\n", tag, nbg, bc, bf);
    if (ga.failed || bf) fails++;
    vkDestroyPipelineLayout(dev, layout, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroyShaderModule(dev, mod, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    if (fails) {
        printf("FAILED: a create failed (game %d, background %d)\n", ga.failed, bf);
        return 1;
    }
    printf("OK: %d game creates next to %d background thread(s)\n", k, nbg);
    return 0;
}
