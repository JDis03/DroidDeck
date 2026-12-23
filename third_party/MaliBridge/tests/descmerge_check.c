/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * descmerge_check [ops] [threads]: descriptor copies and writes as vkd3d-proton makes them without descriptor buffers (one
 * vkUpdateDescriptorSets per D3D12 copy: 0 writes, 1-n copies; one per view creation: 1 write), from several threads in a
 * guest order set by a mutex (the app's own sync), into one set of 64 storage buffers. The calls go through the bridge's
 * async queue (and, with VKBRIDGE_DESC_MERGE, are merged there); a compute shader then reads each of the 64 descriptors back
 * and every one must be the LAST write in guest order (a model kept under the same mutex) - at a checkpoint every 64 ops (a submit
 * and readback inside the mutex: a lost or reordered call shows before later ops overwrite it) and at the end. Kinds of ops: a copy from the
 * fixed source set (1-4 descriptors), a run of 4 one-descriptor copies that continue each other (foldable), a copy inside
 * the target set (reads what an earlier op wrote: order-sensitive), a write. Prints "ops N", "MISMATCH k: got g want w"
 * and "OK: ..." / "FAILED: ..." last. host/descmerge_test.sh.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "descmerge_read64.inc"

#define N 64
#define NBUF 128
static PFN_vkGetInstanceProcAddr gipa;
static VkDevice dev;
static PFN_vkUpdateDescriptorSets upd;
static VkDescriptorSet src_set, dst_set;
static VkBuffer buf;
static VkDeviceSize stride;
static int model[N];       /* buffer index each dst descriptor names */
static int src_model[N];   /* the fixed source set: buffer i */
static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static int ops_left, ops_done, folds, checks, bad_total;
static void (*checkpoint)(void);

static void write1(int x, int b)
{
    VkDescriptorBufferInfo bi = {buf, (VkDeviceSize)b * stride, 4};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dst_set, 0, (uint32_t)x, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi, NULL};
    upd(dev, 1, &w, 0, NULL);
    model[x] = b;
}

static void copy1(VkDescriptorSet s, int sa, int da, int n)
{
    VkCopyDescriptorSet c = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, s, 0, (uint32_t)sa, dst_set, 0, (uint32_t)da, (uint32_t)n};
    upd(dev, 0, NULL, 1, &c);
    int tmp[N];
    for (int k = 0; k < n; k++) tmp[k] = s == src_set ? src_model[sa + k] : model[sa + k];
    for (int k = 0; k < n; k++) model[da + k] = tmp[k];
}

static void *worker(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg * 2654435761u + 1;
    for (;;) {
        pthread_mutex_lock(&mx);
        if (ops_left <= 0) {
            pthread_mutex_unlock(&mx);
            break;
        }
        ops_left--, ops_done++;
        int r = rand_r(&seed) % 100;
        if (r < 35) {
            int n = 1 + rand_r(&seed) % 4;
            copy1(src_set, rand_r(&seed) % (N - n + 1), rand_r(&seed) % (N - n + 1), n);
        } else if (r < 55) { /* a run of one-descriptor copies that continue each other: what a merge folds */
            int a = rand_r(&seed) % (N - 4), d = rand_r(&seed) % (N - 4);
            for (int k = 0; k < 4; k++) copy1(src_set, a + k, d + k, 1);
            folds += 3;
        } else if (r < 70) { /* inside the target set, non-overlapping: reads what earlier ops wrote */
            int n = 1 + rand_r(&seed) % 4, a = rand_r(&seed) % (N / 2 - n + 1), d = N / 2 + rand_r(&seed) % (N / 2 - n + 1);
            if (rand_r(&seed) & 1) {
                int t = a;
                a = d, d = t;
            }
            copy1(dst_set, a, d, n);
        } else {
            write1(rand_r(&seed) % N, rand_r(&seed) % NBUF);
        }
        if (!(ops_done % 64) && checkpoint) checkpoint();
        pthread_mutex_unlock(&mx);
    }
    return NULL;
}

/* the readback: the prebuilt dispatch submitted and waited for, every descriptor compared with the model (inside the mutex) */
static VkQueue g_queue;
static VkCommandBuffer g_cb;
static VkDeviceMemory g_mem;
static uint8_t *g_p;
static VkDeviceSize g_outoff;
static PFN_vkQueueSubmit g_submit;
static PFN_vkQueueWaitIdle g_wait;
static PFN_vkInvalidateMappedMemoryRanges g_inval;
static void check_now(void)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &g_cb};
    g_submit(g_queue, 1, &si, VK_NULL_HANDLE);
    g_wait(g_queue);
    VkMappedMemoryRange rng = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, g_mem, 0, VK_WHOLE_SIZE};
    g_inval(dev, 1, &rng);
    checks++;
    for (int i = 0; i < N; i++) {
        uint32_t got = *(uint32_t *)(g_p + g_outoff + (size_t)i * 4), want = 1000u + (uint32_t)model[i];
        if (got != want && bad_total++ < 8) printf("MISMATCH checkpoint %d descriptor %d: got %u want %u\n", checks, i, got, want);
    }
}

int main(int argc, char **argv)
{
    int nops = argc > 1 ? atoi(argv[1]) : 20000, nthreads = argc > 2 ? atoi(argv[2]) : 4;
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return printf("FAILED: loader\n"), 2;
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-descmerge-check", 1, "vkd3d", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app};
    VkInstance inst;
    if (((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst)) return printf("FAILED: instance\n"), 1;
#define I(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceProperties); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice);
    I(vkGetDeviceProcAddr); I(vkGetPhysicalDeviceQueueFamilyProperties);
#undef I
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) return printf("FAILED: no device\n"), 1;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    stride = props.limits.minStorageBufferOffsetAlignment > 4 ? props.limits.minStorageBufferOffsetAlignment : 4;
    uint32_t nq = 8, qf = 0;
    VkQueueFamilyProperties qp[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    while (qf < nq && !(qp[qf].queueFlags & VK_QUEUE_COMPUTE_BIT)) qf++;
    float prio = 1;
    VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qf, 1, &prio};
    VkPhysicalDeviceFeatures feat = {0};
    feat.shaderStorageBufferArrayDynamicIndexing = VK_TRUE;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &q, 0, NULL, 0, NULL, &feat};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return printf("FAILED: device\n"), 1;
#define D(n) PFN_##n n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    D(vkGetDeviceQueue); D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory); D(vkBindBufferMemory); D(vkMapMemory);
    D(vkCreateDescriptorSetLayout); D(vkCreateDescriptorPool); D(vkAllocateDescriptorSets); D(vkCreatePipelineLayout); D(vkCreateShaderModule);
    D(vkCreateComputePipelines); D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkCmdBindPipeline);
    D(vkCmdBindDescriptorSets); D(vkCmdDispatch); D(vkEndCommandBuffer); D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkUpdateDescriptorSets);
    D(vkInvalidateMappedMemoryRanges);
#undef D
    upd = vkUpdateDescriptorSets;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    /* one host-visible buffer: NBUF slots of `stride` (slot b holds 1000 + b) + the 64-word output */
    VkDeviceSize outoff = (VkDeviceSize)NBUF * stride, size = outoff + N * 4;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
    vkCreateBuffer(dev, &bci, NULL, &buf);
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    uint32_t mt = 0;
    for (; mt < mp.memoryTypeCount; mt++)
        if ((mr.memoryTypeBits >> mt & 1) && (mp.memoryTypes[mt].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                                                 (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            break;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt};
    VkDeviceMemory mem;
    if (mt == mp.memoryTypeCount || vkAllocateMemory(dev, &mai, NULL, &mem)) return printf("FAILED: memory\n"), 1;
    vkBindBufferMemory(dev, buf, mem, 0);
    uint8_t *p;
    vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p);
    for (int b = 0; b < NBUF; b++) *(uint32_t *)(p + (size_t)b * stride) = 1000u + (uint32_t)b;
    memset(p + outoff, 0, N * 4);
    VkDescriptorSetLayoutBinding b0 = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, N, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutBinding b1 = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo l0i = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b0}, l1i = l0i;
    l1i.pBindings = &b1;
    VkDescriptorSetLayout l[2];
    vkCreateDescriptorSetLayout(dev, &l0i, NULL, &l[0]);
    vkCreateDescriptorSetLayout(dev, &l1i, NULL, &l[1]);
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * N + 1};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 3, 1, &ps};
    VkDescriptorPool pool;
    vkCreateDescriptorPool(dev, &pci, NULL, &pool);
    VkDescriptorSetLayout al[3] = {l[0], l[0], l[1]};
    VkDescriptorSet sets[3];
    VkDescriptorSetAllocateInfo sai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 3, al};
    if (vkAllocateDescriptorSets(dev, &sai, sets)) return printf("FAILED: sets\n"), 1;
    src_set = sets[0], dst_set = sets[1];
    VkDescriptorBufferInfo bis[N], ob = {buf, outoff, N * 4};
    for (int i = 0; i < N; i++) bis[i] = (VkDescriptorBufferInfo){buf, (VkDeviceSize)i * stride, 4};
    VkWriteDescriptorSet w0 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, src_set, 0, 0, N, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, bis, NULL};
    VkWriteDescriptorSet wo = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, sets[2], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &ob, NULL};
    upd(dev, 1, &w0, 0, NULL);
    upd(dev, 1, &wo, 0, NULL);
    for (int i = 0; i < N; i++) src_model[i] = i;
    for (int i = 0; i < N; i++) write1(i, N + i); /* the target starts on buffers 64..127 */
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 2, l};
    VkPipelineLayout pl;
    vkCreatePipelineLayout(dev, &pli, NULL, &pl);
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(read64_spv), read64_spv};
    VkShaderModule sm;
    vkCreateShaderModule(dev, &smi, NULL, &sm);
    VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                       {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main"}, pl};
    VkPipeline pipe;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe)) return printf("FAILED: pipeline\n"), 1;
    VkCommandPoolCreateInfo cpo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, qf};
    VkCommandPool cp;
    vkCreateCommandPool(dev, &cpo, NULL, &cp);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &cbi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    VkDescriptorSet bind[2] = {dst_set, sets[2]};
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 2, bind, 0, NULL);
    vkCmdDispatch(cb, 1, 1, 1);
    vkEndCommandBuffer(cb);
    vkGetDeviceQueue(dev, qf, 0, &g_queue);
    g_cb = cb, g_mem = mem, g_p = p, g_outoff = outoff, g_submit = vkQueueSubmit, g_wait = vkQueueWaitIdle, g_inval = vkInvalidateMappedMemoryRanges;
    checkpoint = check_now;
    ops_left = nops;
    pthread_t th[16];
    if (nthreads > 16) nthreads = 16;
    for (int t = 0; t < nthreads; t++) pthread_create(&th[t], NULL, worker, (void *)(uintptr_t)(t + 1));
    for (int t = 0; t < nthreads; t++) pthread_join(th[t], NULL);
    printf("ops %d threads %d (runs of continuing copies: %d foldable copies)\n", ops_done, nthreads, folds);
    check_now();
    int bad = bad_total;
    if (bad) printf("FAILED: %d descriptor readings over %d checkpoints were not the last write in guest order\n", bad, checks);
    else printf("OK: all %d descriptors were the last write in guest order at %d checkpoints over %d ops on %d threads\n", N, checks, ops_done, nthreads);
    return bad ? 1 : 0;
}
