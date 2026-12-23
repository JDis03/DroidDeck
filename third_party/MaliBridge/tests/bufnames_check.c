/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * bufnames_check: client-named buffers (VKBRIDGE_BUFNAMES, client/memory.c create_named, server/server_bufmap.c) must never alias.
 * vkCreateBuffer's *pBuffer is an output, so an app may pass in whatever its variable held: often the handle of a buffer it made just
 * before (pvbgra_check's hostbuf does: an uninitialised local that still holds the previous call's buffer). The synchronous create sent
 * those bytes to the server, which took a tagged value for a name the client had chosen and filed the new driver buffer under it: two
 * app buffers with one handle, the older one's copies landing in the newer one (pvbgra_test 5 of 8 with VKBRIDGE_BUFNAMES=1:
 * 'copied 0,0,0', the 'sampled' buffer holding the image's bytes).
 *   case 1  a synchronous create (a new class: the first of a class waits) whose variable holds a named buffer's handle
 *   case 2  the same through a create that is never named (a chain the fast create does not know: the path =all keeps synchronous)
 * Each case: every buffer gets its own handle, and vkCmdFillBuffer of a different value into each reads back as written.
 * Prints "case N ok|FAIL ..." and "OK: n checks" / "FAILED: ..." last.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAIL(...) (printf("FAILED: " __VA_ARGS__), printf("\n"), 1)
#define D(f) static PFN_##f f
static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;
D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkAllocateMemory); D(vkBindBufferMemory); D(vkMapMemory);
D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer); D(vkEndCommandBuffer); D(vkCmdFillBuffer);
D(vkQueueSubmit); D(vkQueueWaitIdle); D(vkGetDeviceQueue); D(vkDestroyDevice);

static uint32_t mtype(uint32_t bits)
{
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return 0;
}

#define SZ 256
typedef struct { VkBuffer b; uint32_t *map; uint32_t val; } buf;

/* A host-visible buffer made into *out as the app passes it (whatever the variable held stays in it until the create). */
static int make(VkBufferUsageFlags usage, const void *chain, VkBuffer *out, buf *b, uint32_t val)
{
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, chain, 0, SZ, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkResult r = vkCreateBuffer(dev, &bi, NULL, out);
    if (r) return r;
    b->b = *out;
    b->val = val;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b->b, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mtype(mr.memoryTypeBits)};
    VkDeviceMemory m;
    if (vkAllocateMemory(dev, &ai, NULL, &m) || vkBindBufferMemory(dev, b->b, m, 0) || vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&b->map))
        return -1;
    memset(b->map, 0, SZ);
    return 0;
}

static VkCommandPool cp;
static VkQueue q;

/* Fill each buffer with its value on the GPU; 0 when every buffer has its own handle and reads back its own value. */
static int fill_and_check(int cs, buf *bs, int n)
{
    int bad = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < i; j++)
            if (bs[i].b == bs[j].b) printf("case %d FAIL buffers %d and %d share the handle %llx\n", cs, j, i, (unsigned long long)(uint64_t)bs[i].b), bad = 1;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    if (vkAllocateCommandBuffers(dev, &cai, &cb)) return printf("case %d FAIL command buffer\n", cs), 1;
    VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &cbi);
    for (int i = 0; i < n; i++) vkCmdFillBuffer(cb, bs[i].b, 0, VK_WHOLE_SIZE, bs[i].val);
    vkEndCommandBuffer(cb);
    VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    if (vkQueueSubmit(q, 1, &sub, VK_NULL_HANDLE) || vkQueueWaitIdle(q)) return printf("case %d FAIL submit\n", cs), 1;
    for (int i = 0; i < n; i++)
        if (bs[i].map[0] != bs[i].val || bs[i].map[SZ / 4 - 1] != bs[i].val)
            printf("case %d FAIL buffer %d (%llx) reads %08x, wrote %08x\n", cs, i, (unsigned long long)(uint64_t)bs[i].b, bs[i].map[0], bs[i].val), bad = 1;
    printf("case %d %s ", cs, bad ? "FAIL" : "ok  ");
    for (int i = 0; i < n; i++) printf(" %llx=%08x", (unsigned long long)(uint64_t)bs[i].b, bs[i].map[0]);
    printf("\n");
    return bad;
}

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) return FAIL("no libvulkan.so.1");
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#define GI(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
    VkInstance inst = VK_NULL_HANDLE;
    GI(vkCreateInstance);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "bufnames_check", 1, NULL, 0, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai};
    if (vkCreateInstance(&ici, NULL, &inst)) return FAIL("instance");
    GI(vkEnumeratePhysicalDevices);
    GI(vkGetPhysicalDeviceMemoryProperties);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) return FAIL("no physical device");
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL};
    if (vkCreateDevice(pd, &dci, NULL, &dev)) return FAIL("device");
#define GD(f) f = (PFN_##f)vkGetDeviceProcAddr(dev, #f)
    GD(vkCreateBuffer); GD(vkGetBufferMemoryRequirements); GD(vkAllocateMemory); GD(vkBindBufferMemory); GD(vkMapMemory);
    GD(vkCreateCommandPool); GD(vkAllocateCommandBuffers); GD(vkBeginCommandBuffer); GD(vkEndCommandBuffer); GD(vkCmdFillBuffer);
    GD(vkQueueSubmit); GD(vkQueueWaitIdle); GD(vkGetDeviceQueue); GD(vkDestroyDevice);
    vkGetDeviceQueue(dev, 0, 0, &q);
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    if (vkCreateCommandPool(dev, &cpi, NULL, &cp)) return FAIL("command pool");

    const VkBufferUsageFlags X = VK_BUFFER_USAGE_TRANSFER_DST_BIT, Y = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    const VkBufferUsageFlags Z = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    int fails = 0, checks = 0;

    /* case 1: a (class X: the first waits), b (class X: named ahead with names on), then c of a new class Y, its variable still holding b */
    buf b1[3];
    VkBuffer v = VK_NULL_HANDLE;
    if (make(X, NULL, &v, &b1[0], 0x11111111) || make(X, NULL, &v, &b1[1], 0x22222222)) return FAIL("case 1 buffers");
    if (make(Y, NULL, &v, &b1[2], 0x33333333)) return FAIL("case 1 third buffer");
    fails += fill_and_check(1, b1, 3);
    checks++;

    /* case 2: a never-named create (VkBufferOpaqueCaptureAddressCreateInfo is not a chain the fast create knows) after a named one */
    buf b2[3];
    VkBufferOpaqueCaptureAddressCreateInfo oc = {VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO, NULL, 0};
    v = VK_NULL_HANDLE;
    if (make(Z, NULL, &v, &b2[0], 0x44444444) || make(Z, NULL, &v, &b2[1], 0x55555555)) return FAIL("case 2 buffers");
    if (make(Z, &oc, &v, &b2[2], 0x66666666)) return FAIL("case 2 third buffer");
    fails += fill_and_check(2, b2, 3);
    checks++;

    vkDestroyDevice(dev, NULL);
    if (fails) return printf("FAILED: %d of %d cases\n", fails, checks), 1;
    printf("OK: %d checks\n", checks);
    return 0;
}
