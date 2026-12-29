/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * VKBRIDGE_FAKE_DESCHEAP=<bytes> (host tests): beneath everything the server does with descriptors,
 * an update-after-bind descriptor pool takes <bytes> of the server's heap for every descriptor it is
 * made for (written to, so it is resident), until the pool is destroyed. That is how PowerVR's DXT
 * 25.1 behaved on the Pixel 10 Pro XL (2026-11-10, s15): RE3's vkd3d-proton heap of six
 * 1,000,000-descriptor sets took the server's heap from 313 MB to 6,472 MB in 10 s and the phone's
 * low-memory killer ended the app (gamescope then aborted: "IWaitable hung up").
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <stdlib.h>
#include <sys/mman.h>
#include <string.h>

#define FD_POOLS 1024
static pthread_mutex_t fd_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { VkDescriptorPool pool; void *mem; } fd_pools[FD_POOLS];
static PFN_vkCreateDescriptorPool fd_create;
static PFN_vkDestroyDescriptorPool fd_destroy;
static size_t fd_bytes;

static VKAPI_ATTR VkResult VKAPI_CALL fd_CreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo *ci,
                                                              const VkAllocationCallbacks *a, VkDescriptorPool *out)
{
    VkResult r = fd_create(device, ci, a, out);
    if (r != VK_SUCCESS || !(ci->flags & VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT)) return r;
    size_t n = 0;
    for (uint32_t i = 0; i < ci->poolSizeCount; i++) n += ci->pPoolSizes[i].descriptorCount;
    void *mem = n ? malloc(n * fd_bytes) : NULL;
    if (mem) memset(mem, 0x5a, n * fd_bytes);
    pthread_mutex_lock(&fd_lock);
    for (int i = 0; i < FD_POOLS && mem; i++)
        if (!fd_pools[i].pool) {
            fd_pools[i].pool = *out;
            fd_pools[i].mem = mem;
            mem = NULL;
        }
    pthread_mutex_unlock(&fd_lock);
    free(mem); /* no slot: not kept */
    return r;
}

static VKAPI_ATTR void VKAPI_CALL fd_DestroyDescriptorPool(VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks *a)
{
    void *mem = NULL;
    pthread_mutex_lock(&fd_lock);
    for (int i = 0; i < FD_POOLS && pool; i++)
        if (fd_pools[i].pool == pool) {
            mem = fd_pools[i].mem;
            fd_pools[i].pool = VK_NULL_HANDLE;
            fd_pools[i].mem = NULL;
            break;
        }
    pthread_mutex_unlock(&fd_lock);
    free(mem);
    fd_destroy(device, pool, a);
}

/* VKBRIDGE_FAKE_DESCGPU=<bytes> (host tests, low-memory step 2): beneath everything, a descriptor set allocated with a variable descriptor
 * count takes <bytes> per variable descriptor of SHARED pages (written, so resident; counted in statm "shared" as Mali's kbase books
 * the driver's GPU pages to the server's RssFile), until its pool is destroyed. The Mali-G720 shape seen at RE Village's start
 * (2026-11-22): the driver's pages outside every app allocation grew in steps of 15.26 MiB (= 1,000,000 x 16 B). */
#define FG_MAPS 1024
static struct { VkDescriptorPool pool; void *p; size_t len; } fg_maps[FG_MAPS];
static PFN_vkAllocateDescriptorSets fg_alloc;
static PFN_vkDestroyDescriptorPool fg_destroy;
static size_t fg_bytes;

static VKAPI_ATTR VkResult VKAPI_CALL fg_AllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *out)
{
    VkResult r = fg_alloc(device, ai, out);
    if (r != VK_SUCCESS) return r;
    size_t n = 0;
    for (const VkBaseInStructure *b = ai->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO) {
            const VkDescriptorSetVariableDescriptorCountAllocateInfo *v = (const void *)b;
            for (uint32_t i = 0; i < v->descriptorSetCount; i++) n += v->pDescriptorCounts[i];
        }
    if (!n) return r;
    size_t len = n * fg_bytes;
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return r;
    memset(p, 0x5a, len);
    pthread_mutex_lock(&fd_lock);
    for (int i = 0; i < FG_MAPS && p; i++)
        if (!fg_maps[i].p) fg_maps[i].pool = ai->descriptorPool, fg_maps[i].p = p, fg_maps[i].len = len, p = NULL;
    pthread_mutex_unlock(&fd_lock);
    if (p) munmap(p, len); /* no slot: not kept */
    return r;
}

static VKAPI_ATTR void VKAPI_CALL fg_DestroyDescriptorPool(VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks *a)
{
    pthread_mutex_lock(&fd_lock);
    for (int i = 0; i < FG_MAPS && pool; i++)
        if (fg_maps[i].p && fg_maps[i].pool == pool) {
            munmap(fg_maps[i].p, fg_maps[i].len);
            fg_maps[i].p = NULL, fg_maps[i].pool = VK_NULL_HANDLE;
        }
    pthread_mutex_unlock(&fd_lock);
    fg_destroy(device, pool, a);
}

static void fake_descgpu_install(vkb_srv_table *dev)
{
    const char *v = vkb_srv_env("VKBRIDGE_FAKE_DESCGPU");
    size_t bytes = v && *v ? (size_t)strtoul(v, NULL, 0) : 0;
    if (!bytes || !dev->dt.vkAllocateDescriptorSets || !dev->dt.vkDestroyDescriptorPool) return;
    pthread_mutex_lock(&fd_lock);
    if (!fg_alloc) fg_alloc = dev->dt.vkAllocateDescriptorSets, fg_destroy = dev->dt.vkDestroyDescriptorPool, fg_bytes = bytes;
    pthread_mutex_unlock(&fd_lock);
    dev->dt.vkAllocateDescriptorSets = fg_AllocateDescriptorSets;
    dev->dt.vkDestroyDescriptorPool = fg_DestroyDescriptorPool;
    VKB_INFO("device %u: imitating a driver whose variable-count descriptor sets cost %zu bytes of GPU pages per descriptor "
             "(VKBRIDGE_FAKE_DESCGPU)", dev->id, bytes);
}

void vkb_fake_descheap_install(vkb_srv_table *dev)
{
    fake_descgpu_install(dev);
    const char *v = vkb_srv_env("VKBRIDGE_FAKE_DESCHEAP");
    size_t bytes = v && *v ? (size_t)strtoul(v, NULL, 0) : 0;
    if (!bytes || !dev->dt.vkCreateDescriptorPool || !dev->dt.vkDestroyDescriptorPool) return;
    pthread_mutex_lock(&fd_lock);
    if (!fd_create) { /* host tests run one driver: the first device's entry points serve all */
        fd_create = dev->dt.vkCreateDescriptorPool;
        fd_destroy = dev->dt.vkDestroyDescriptorPool;
        fd_bytes = bytes;
    }
    pthread_mutex_unlock(&fd_lock);
    dev->dt.vkCreateDescriptorPool = fd_CreateDescriptorPool;
    dev->dt.vkDestroyDescriptorPool = fd_DestroyDescriptorPool;
    VKB_INFO("device %u: imitating a driver whose update-after-bind descriptor pools cost %zu bytes of host memory per descriptor "
             "(VKBRIDGE_FAKE_DESCHEAP)", dev->id, bytes);
}
