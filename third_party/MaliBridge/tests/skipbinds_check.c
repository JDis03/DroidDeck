/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * skipbinds_check: VKBRIDGE_SKIP_REDUNDANT_BINDS (client/bindskip.c) end to end through the bridge. Compute work with the smoke
 * shader (dst = src * mul + add) records command buffers full of repeated binds - pipelines, descriptor sets with dynamic
 * offsets, two pipeline layouts of the same definition - across the places where Vulkan forgets what is bound: a secondary
 * command buffer (vkCmdExecuteCommands), and a command buffer recorded again after a reset. Every dispatch writes its own
 * window of the destination buffer; the destination is compared with a CPU model of what the application meant. The result is
 * the same with the switch on and off (host/skipbinds_test.sh runs both and compares the printed checksum); the number of binds
 * the program expects to be skipped is printed last, "skips: <pipeline> <sets>", to be compared with the client's counters
 * (VKBRIDGE_STATS) when the switch is on, and 0 when it is off.
 *   skipbinds_check
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "smoke_spv.h"

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mp;
static int failures, checks;

#define FN(X) \
    X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateComputePipelines) X(vkCreateDescriptorPool) X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCreateCommandPool) \
    X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCmdExecuteCommands) \
    X(vkResetCommandBuffer) X(vkGetDeviceQueue) X(vkDestroyDevice) X(vkCmdPipelineBarrier)
#define DECL(n) static PFN_##n n;
FN(DECL)

static void check(int ok, const char *what, const char *detail)
{
    checks++;
    if (!ok) failures++;
    printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail && *detail ? ": " : "", detail ? detail : "");
    fflush(stdout);
}

static uint32_t find_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static VkBuffer host_buffer(VkDeviceSize size, uint32_t **map)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer b = VK_NULL_HANDLE;
    VkMemoryRequirements r;
    VkDeviceMemory m;
    if (vkCreateBuffer(dev, &bci, NULL, &b)) return VK_NULL_HANDLE;
    vkGetBufferMemoryRequirements(dev, b, &r);
    uint32_t t = find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, t};
    if (t == UINT32_MAX || vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b, m, 0) || vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)map))
        return VK_NULL_HANDLE;
    return b;
}

/* ---- the world: 3 source/destination buffers, 3 sets, 2 layouts, 2 pipelines */
#define WORDS 2048 /* 8 KiB per buffer; windows of 64 words at dynamic offsets of 256 bytes */
static VkBuffer buf[3];
static uint32_t *mem[3];
static VkDescriptorSetLayout dslX, dslY;
static VkPipelineLayout PL[2];
static VkPipeline P[2];
static VkDescriptorSet SA, SB, SY;
static VkCommandPool cpool;
static VkCommandBuffer prim, sec;

/* the application's intent, for the model */
typedef struct {
    int pipe;     /* index */
    int set0;     /* 0 SA, 1 SB */
    uint32_t off[2];
    uint32_t mul, add;
} intent;
static uint32_t expect_dst[WORDS];
static unsigned exp_skip_pipe, exp_skip_sets;

static void model_dispatch(const intent *in)
{
    const uint32_t srcbase = in->set0 ? 100000u : 0u; /* SA reads buffer 0, SB buffer 1: they hold w and w + 100000 */
    for (uint32_t i = 0; i < 64; i++)
        expect_dst[in->off[1] / 4 + i] = (srcbase + in->off[0] / 4 + i) * in->mul + in->add;
}

static intent cur;
static VkCommandBuffer cb;

static void do_pipe(int i, int skip)
{
    cur.pipe = i;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, P[i]);
    exp_skip_pipe += skip;
}

/* sets: PL[layout], set 0 = SA/SB with the two dynamic offsets, set 1 = SY */
static void do_sets(int layout, int set0, uint32_t o0, uint32_t o1, int skip)
{
    VkDescriptorSet s[2] = {set0 ? SB : SA, SY};
    uint32_t dyn[2] = {o0, o1};
    cur.set0 = set0, cur.off[0] = o0, cur.off[1] = o1;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, PL[layout], 0, 2, s, 2, dyn);
    exp_skip_sets += skip;
}

static void do_set1_only(int layout)
{
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, PL[layout], 1, 1, &SY, 0, NULL);
}

static void do_dispatch(uint32_t mul, uint32_t add)
{
    uint32_t pc[2] = {mul, add};
    cur.mul = mul, cur.add = add;
    vkCmdPushConstants(cb, PL[cur.pipe], VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
    vkCmdDispatch(cb, 1, 1, 1);
    /* the dispatches share windows of the destination: each one waits for the one before */
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    model_dispatch(&cur);
}

static void begin(VkCommandBuffer c, int secondary)
{
    VkCommandBufferInheritanceInfo inh = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, 0, secondary ? &inh : NULL};
    vkBeginCommandBuffer(c, &bi);
    cb = c;
    memset(&cur, 0, sizeof(cur));
}

static uint64_t sum;

static void run(VkCommandBuffer c, const char *what)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &c, 0, NULL};
    if (vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) || vkQueueWaitIdle(queue)) {
        check(0, what, "submit failed");
        return;
    }
    int bad = 0, first = -1;
    for (uint32_t w = 0; w < WORDS; w++)
        if (mem[2][w] != expect_dst[w] && !bad++) first = (int)w;
    char d[96] = "";
    if (bad) snprintf(d, sizeof(d), "%d words differ, first at %d (got %u, wanted %u)", bad, first, mem[2][first], expect_dst[first]);
    check(!bad, what, d);
    for (uint32_t w = 0; w < WORDS; w++) sum = sum * 1099511628211ull + mem[2][w];
}

static void clear_dst(void)
{
    memset(mem[2], 0, WORDS * 4);
    memset(expect_dst, 0, sizeof(expect_dst));
}

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) { printf("FAIL no libvulkan\n"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "skipbinds_check", 1, NULL, 0, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (ci(&ici, NULL, &inst)) { printf("FAIL vkCreateInstance\n"); return 1; }
    PFN_vkEnumeratePhysicalDevices enumpd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties qfp = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties gmp = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceProperties gpp = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkCreateDevice cdev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
    uint32_t n = 1;
    if (enumpd(inst, &n, &pd) < 0 || !n) { printf("FAIL no GPU\n"); return 1; }
    VkPhysicalDeviceProperties props;
    gpp(pd, &props);
    printf("GPU: %s\n", props.deviceName);
    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    qfp(pd, &nq, qf);
    uint32_t qfam = 0;
    while (qfam < nq && !(qf[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT)) qfam++;
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    if (cdev(pd, &dci, NULL, &dev)) { printf("FAIL vkCreateDevice\n"); return 1; }
#define LOAD(n) n = (PFN_##n)gdpa(dev, #n);
    FN(LOAD)
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    gmp(pd, &mp);

    for (int i = 0; i < 3; i++) buf[i] = host_buffer(WORDS * 4, &mem[i]);
    if (!buf[0] || !buf[1] || !buf[2]) { check(0, "setup", "buffers"); return 1; }
    for (uint32_t w = 0; w < WORDS; w++) mem[0][w] = w, mem[1][w] = w + 100000u;

    VkDescriptorSetLayoutBinding bx[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
                                          {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutBinding by = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo lx = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, bx};
    VkDescriptorSetLayoutCreateInfo ly = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &by};
    vkCreateDescriptorSetLayout(dev, &lx, NULL, &dslX);
    vkCreateDescriptorSetLayout(dev, &ly, NULL, &dslY);
    VkDescriptorSetLayout dsls[2] = {dslX, dslY};
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 2, dsls, 1, &pcr};
    vkCreatePipelineLayout(dev, &plci, NULL, &PL[0]);
    vkCreatePipelineLayout(dev, &plci, NULL, &PL[1]);
    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(spv_smoke_comp), spv_smoke_comp};
    VkShaderModule sm;
    vkCreateShaderModule(dev, &smci, NULL, &sm);
    for (int i = 0; i < 2; i++) {
        VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                           {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL}, PL[i], VK_NULL_HANDLE, -1};
        if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, NULL, &P[i])) { check(0, "setup", "pipeline"); return 1; }
    }
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 8}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4}};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 4, 2, ps};
    VkDescriptorPool dp;
    vkCreateDescriptorPool(dev, &dpi, NULL, &dp);
    VkDescriptorSetLayout al[3] = {dslX, dslX, dslY};
    VkDescriptorSet sets[3];
    VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 3, al};
    if (vkAllocateDescriptorSets(dev, &dai, sets)) { check(0, "setup", "descriptor sets"); return 1; }
    SA = sets[0], SB = sets[1], SY = sets[2];
    /* SA: src = buffer 0, dst = buffer 2; SB: src = buffer 1, dst = buffer 2 */
    VkDescriptorBufferInfo bi[5] = {{buf[0], 0, 4096}, {buf[2], 0, 4096}, {buf[1], 0, 4096}, {buf[2], 0, 4096}, {buf[0], 0, 4096}};
    VkWriteDescriptorSet wr[5];
    VkDescriptorSet dst[5] = {SA, SA, SB, SB, SY};
    uint32_t bnd[5] = {0, 1, 0, 1, 0};
    for (int i = 0; i < 5; i++)
        wr[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dst[i], bnd[i], 0, 1,
                                       i < 4 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[i], NULL};
    vkUpdateDescriptorSets(dev, 5, wr, 0, NULL);
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    vkCreateCommandPool(dev, &cpci, NULL, &cpool);
    VkCommandBuffer cbs[2];
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    vkAllocateCommandBuffers(dev, &cbai, &cbs[0]);
    cbai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    vkAllocateCommandBuffers(dev, &cbai, &cbs[1]);
    prim = cbs[0], sec = cbs[1];

    /* 1: repeats inside one command buffer - what is repeated is skipped, what changes is not */
    clear_dst();
    begin(prim, 0);
    do_pipe(0, 0);
    do_sets(0, 0, 0, 0, 0);
    do_dispatch(2, 1);
    do_pipe(0, 1);                 /* same pipeline */
    do_sets(0, 0, 0, 0, 1);        /* same sets, same offsets */
    do_dispatch(3, 1);
    do_sets(0, 0, 0, 256, 0);      /* other destination window */
    do_dispatch(4, 0);
    do_sets(0, 0, 0, 256, 1);
    do_dispatch(5, 2);
    do_sets(0, 1, 256, 512, 0);    /* the other source set */
    do_dispatch(6, 3);
    do_set1_only(0);               /* set 1 alone: set 0 keeps its sets and offsets */
    do_sets(0, 1, 256, 512, 0);    /* the pair again: set 1 is defined by another call now, so it is sent */
    do_dispatch(7, 4);
    do_sets(0, 1, 256, 512, 1);
    do_pipe(1, 0);                 /* the second pipeline, its own layout of the same definition */
    do_dispatch(8, 5);
    do_pipe(0, 0);                 /* A B A */
    do_pipe(0, 1);
    do_sets(1, 0, 0, 768, 0);      /* another layout handle: sent, and it takes the old pair's set 1 */
    do_dispatch(9, 6);
    do_sets(0, 1, 256, 1024, 0);
    do_sets(0, 1, 256, 1024, 1);
    do_dispatch(10, 7);
    vkEndCommandBuffer(prim);
    run(prim, "repeated binds in one command buffer");

    /* 2: a secondary command buffer in the middle: the primary's binds are undefined after vkCmdExecuteCommands and are sent again */
    clear_dst();
    begin(sec, 1);
    do_pipe(1, 0);
    do_sets(1, 1, 0, 1536, 0);
    do_pipe(1, 1);
    do_sets(1, 1, 0, 1536, 1);
    do_dispatch(11, 8);
    vkEndCommandBuffer(sec);
    begin(prim, 0);
    do_pipe(0, 0);
    do_sets(0, 0, 256, 256, 0);
    do_dispatch(12, 9);
    do_pipe(0, 1);
    do_sets(0, 0, 256, 256, 1);
    vkCmdExecuteCommands(prim, 1, &sec);
    /* the model of the secondary's dispatch: its window is the destination offset 1536 of source SB at 0 */
    {
        intent s = {1, 1, {0, 1536}, 11, 8};
        model_dispatch(&s);
    }
    do_pipe(0, 0);                 /* after the secondary: sent although the application bound it before */
    do_sets(0, 0, 256, 256, 0);
    do_dispatch(13, 10);           /* same window as the first dispatch: overwrites it */
    do_pipe(0, 1);
    do_sets(0, 0, 256, 256, 1);
    do_dispatch(14, 11);
    vkEndCommandBuffer(prim);
    run(prim, "binds again after vkCmdExecuteCommands");
    /* the secondary again, as part of a second primary: every recording starts from nothing */
    clear_dst();
    begin(prim, 0);
    vkCmdExecuteCommands(prim, 1, &sec);
    {
        intent s = {1, 1, {0, 1536}, 11, 8};
        model_dispatch(&s);
    }
    vkEndCommandBuffer(prim);
    run(prim, "a secondary recorded once, executed again");

    /* 3: one command buffer recorded three times (reset by begin): the same binds each time must be sent each time */
    for (int rec = 0; rec < 3; rec++) {
        clear_dst();
        if (rec == 1) vkResetCommandBuffer(prim, 0);
        begin(prim, 0);
        do_pipe(0, 0);
        do_sets(0, 0, 0, 0, 0);
        do_dispatch(20 + rec, 1);
        do_pipe(0, 1);
        do_sets(0, 0, 0, 0, 1);
        do_sets(0, 0, 0, 256, 0);
        do_dispatch(30 + rec, 2);
        vkEndCommandBuffer(prim);
        char w[64];
        snprintf(w, sizeof(w), "recording %d of the same binds", rec + 1);
        run(prim, w);
    }

    printf("checksum %016llx\n", (unsigned long long)sum);
    printf("skips: %u %u\n", exp_skip_pipe, exp_skip_sets);
    vkDestroyDevice(dev, NULL);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
