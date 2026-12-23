/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * dgspeed_check (DGFAST): what VKBRIDGE_DESC_GROW=1 (server_descgrow.c) costs per vkUpdateDescriptorSets in the calls vkd3d-proton
 * makes all the time on Mali (RE Village / Elden Ring: ~850k descriptor calls per 10 s per GXWorker set), not the heap fills.
 * One CPU-only heap set (a host layout no pipeline layout names: tracked, made small, never full here) and one shader-visible set
 * (named by a pipeline layout: never tracked), both 1,000,000 sampled images as vkd3d makes them. Cases, each `n` calls of one
 * descriptor at elements below 16384 (inside the small set, so nothing grows):
 *   w-gpu    a write into the shader-visible set (no tracked set in the call)
 *   w-cpu    a write into the CPU heap set (vkd3d's CreateShaderResourceView)
 *   c-cpu    a copy CPU heap -> shader-visible set (vkd3d's CopyDescriptors: the tracked set is the source)
 *   c-mt     c-cpu on 4 threads at once (each its own elements)
 *   race     c-mt while a 5th thread writes ever further past the CPU heap set's size (grows it to 1,000,000 while they copy):
 *            no hang, no error, every growth line; run against the ThreadSanitizer server (dgspeed_test.sh) for the races.
 *   none     setup only (the script subtracts it)
 *   dgspeed_check <case> [n]  ->  "TIME <case> <n> calls <ns> ns/call (client wall to the last call's completion)"
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COUNT 1000000u
#define SMALL 16384u

static VkDevice dev;
static VkQueue queue;
static VkImageView view;
static VkDescriptorSet cpu_set, gpu_set;
static uint32_t ncalls;

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceFeatures2); I(vkGetPhysicalDeviceQueueFamilyProperties);
I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr); I(vkGetDeviceQueue); I(vkQueueWaitIdle);
I(vkCreateImage); I(vkGetImageMemoryRequirements); I(vkAllocateMemory); I(vkBindImageMemory); I(vkCreateImageView);
I(vkCreateDescriptorSetLayout); I(vkCreatePipelineLayout); I(vkCreateDescriptorPool); I(vkAllocateDescriptorSets);
I(vkUpdateDescriptorSets); I(vkDeviceWaitIdle);
#undef I

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

static VkDescriptorSetLayout make_layout(void)
{
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, COUNT, VK_SHADER_STAGE_ALL, NULL};
    VkDescriptorBindingFlags f = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT |
                                 VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, 1, &f};
    VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &fi,
                                          VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, 1, &b};
    VkDescriptorSetLayout l;
    return vkCreateDescriptorSetLayout(dev, &ci, NULL, &l) ? VK_NULL_HANDLE : l;
}

static VkDescriptorSet make_set(VkDescriptorSetLayout l)
{
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, COUNT};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 1, 1, &ps};
    VkDescriptorPool p;
    if (vkCreateDescriptorPool(dev, &pci, NULL, &p)) return VK_NULL_HANDLE;
    uint32_t cnt = COUNT;
    VkDescriptorSetVariableDescriptorCountAllocateInfo vi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO, NULL, 1, &cnt};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, &vi, p, 1, &l};
    VkDescriptorSet s;
    return vkAllocateDescriptorSets(dev, &ai, &s) ? VK_NULL_HANDLE : s;
}

static void write1(VkDescriptorSet s, uint32_t elem)
{
    VkDescriptorImageInfo ii = {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, s, 0, elem, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii, NULL, NULL};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
}

static void copy1(uint32_t elem)
{
    VkCopyDescriptorSet c = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, cpu_set, 0, elem, gpu_set, 0, elem, 1};
    vkUpdateDescriptorSets(dev, 0, NULL, 1, &c);
}

typedef struct { int kind; uint32_t base; } job;

static void *worker(void *arg)
{
    const job *j = arg;
    for (uint32_t i = 0; i < ncalls; i++) {
        uint32_t e = j->base + (i & 2047u);
        if (j->kind == 0) copy1(e);
        else if (j->kind == 1) write1(gpu_set, e); /* not reached in the cases below */
    }
    return NULL;
}

static void *grower(void *arg)
{
    (void)arg;
    /* writes reaching ever further past the CPU heap set's size while the copiers run: grows 16384 -> ... -> 1,000,000 */
    for (uint32_t e = SMALL; e < COUNT; e = e * 2 > COUNT ? COUNT - 1 : e * 2) {
        write1(cpu_set, e);
        if (e == COUNT - 1) break;
        struct timespec ts = {0, 2000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const char *cs = argc > 1 ? argv[1] : "none";
    ncalls = argc > 2 ? (uint32_t)atol(argv[2]) : 200000;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return printf("FAIL loader\n"), 2;
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-dgspeed", 1, "vkd3d", 1, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) return printf("FAIL instance\n"), 1;
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceFeatures2); G(vkGetPhysicalDeviceQueueFamilyProperties);
    G(vkGetPhysicalDeviceMemoryProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (!n) return printf("FAIL physical device\n"), 1;
    VkPhysicalDeviceVulkan12Features e12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    e12.descriptorIndexing = e12.runtimeDescriptorArray = e12.descriptorBindingPartiallyBound = VK_TRUE;
    e12.descriptorBindingVariableDescriptorCount = e12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    e12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
    VkPhysicalDeviceFeatures2 ef = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &e12};
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 16, qfam;
    VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq && !(qp[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT); qfam++) {}
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &ef, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return printf("FAIL device\n"), 1;
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkQueueWaitIdle); G(vkCreateImage); G(vkGetImageMemoryRequirements); G(vkAllocateMemory);
    G(vkBindImageMemory); G(vkCreateImageView); G(vkCreateDescriptorSetLayout); G(vkCreatePipelineLayout); G(vkCreateDescriptorPool);
    G(vkAllocateDescriptorSets); G(vkUpdateDescriptorSets); G(vkDeviceWaitIdle);
#undef G
    vkGetDeviceQueue(dev, qfam, 0, &queue);

    VkImageCreateInfo ici2 = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {4, 4, 1}, 1, 1,
                              VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                              VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    VkMemoryRequirements r;
    VkDeviceMemory m;
    if (vkCreateImage(dev, &ici2, NULL, &img)) return printf("FAIL image\n"), 1;
    vkGetImageMemoryRequirements(dev, img, &r);
    uint32_t mt = 0;
    while (mt < mp.memoryTypeCount && !(r.memoryTypeBits & (1u << mt))) mt++;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, mt};
    if (vkAllocateMemory(dev, &mai, NULL, &m) || vkBindImageMemory(dev, img, m, 0)) return printf("FAIL image memory\n"), 1;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {0},
                                 {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(dev, &vci, NULL, &view)) return printf("FAIL view\n"), 1;

    VkDescriptorSetLayout Lgpu = make_layout(), Lcpu = make_layout();
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &Lgpu, 0, NULL};
    VkPipelineLayout pl;
    if (!Lgpu || !Lcpu || vkCreatePipelineLayout(dev, &plci, NULL, &pl)) return printf("FAIL layouts\n"), 1;
    cpu_set = make_set(Lcpu); /* no pipeline layout names Lcpu: tracked by DESC_GROW, made with 16384 */
    gpu_set = make_set(Lgpu);
    if (!cpu_set || !gpu_set) return printf("FAIL sets\n"), 1;
    for (uint32_t e = 0; e < 8192; e++) write1(cpu_set, e); /* sources of the copies */
    vkDeviceWaitIdle(dev);

    double t0 = now_ns();
    if (!strcmp(cs, "w-gpu"))
        for (uint32_t i = 0; i < ncalls; i++) write1(gpu_set, i & 8191u);
    else if (!strcmp(cs, "w-cpu"))
        for (uint32_t i = 0; i < ncalls; i++) write1(cpu_set, i & 8191u);
    else if (!strcmp(cs, "c-cpu"))
        for (uint32_t i = 0; i < ncalls; i++) copy1(i & 8191u);
    else if (!strcmp(cs, "c-mt") || !strcmp(cs, "race")) {
        pthread_t th[5];
        job j[4];
        for (int k = 0; k < 4; k++) {
            j[k] = (job){0, (uint32_t)k * 2048u};
            pthread_create(&th[k], NULL, worker, &j[k]);
        }
        int race = !strcmp(cs, "race");
        if (race) pthread_create(&th[4], NULL, grower, NULL);
        for (int k = 0; k < 4 + race; k++) pthread_join(th[k], NULL);
        ncalls *= 4; /* the copiers' calls (the grower's handful not counted) */
    } else if (strcmp(cs, "none")) {
        printf("FAIL unknown case %s\n", cs);
        return 1;
    } else ncalls = 0;
    VkResult wr = vkDeviceWaitIdle(dev);
    double t1 = now_ns();
    printf("TIME %s %u calls %.0f ns/call (client wall to the last call's completion, wait %d)\n", cs, ncalls, ncalls ? (t1 - t0) / ncalls : 0.0,
           wr);
    printf(wr == VK_SUCCESS ? "OK: %s\n" : "FAILED: %s\n", cs);
    return wr != VK_SUCCESS;
}
