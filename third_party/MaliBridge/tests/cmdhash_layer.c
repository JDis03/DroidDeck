/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * cmdhash_layer (SRVCALL, host only): a layer for the SERVER's driver that hashes, in order, the recording commands the
 * driver gets (binds, draws, dynamic state, passes, barriers, push constants) with every handle replaced by the order it was
 * first seen in (driver handles differ from run to run, their pattern does not). host/srvcall_test.sh runs the same
 * deterministic bench through two servers (VKBRIDGE_SRVCALL=0 and default) and compares the dumps: equal = the same calls
 * with the same arguments reached the driver. CMDHASH_OUT=<file> gets "cmds=<n> hash=<h> ends=<n>" at each submit.
 */
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t hsum, ncmds, nends;
static PFN_vkGetInstanceProcAddr next_gipa;
static PFN_vkGetDeviceProcAddr next_gdpa;

/* handle -> first-seen index (open addressing; 1M slots) */
#define HN (1u << 20)
static uint64_t *hk;
static uint32_t *hv;
static uint32_t hnext;
static uint64_t norm(uint64_t h) /* lock held */
{
    if (!h) return 0;
    if (!hk) hk = calloc(HN, sizeof(*hk)), hv = calloc(HN, sizeof(*hv));
    uint32_t i = (uint32_t)((h * 0x9E3779B97F4A7C15ull) >> 44) & (HN - 1);
    while (hk[i] && hk[i] != h) i = (i + 1) & (HN - 1);
    if (!hk[i]) hk[i] = h, hv[i] = ++hnext;
    return hv[i];
}

/* only the connection threads' commands (named c<pid>.<comm>): the server's own probes and background converters run on others,
 * in an order of their own */
static __thread int mine = -1;
static int counted(void)
{
    if (mine < 0) {
        char n[32] = "";
        pthread_getname_np(pthread_self(), n, sizeof n);
        mine = n[0] == 'c' && n[1] >= '0' && n[1] <= '9';
    }
    return mine;
}

/* per command buffer running hash (folded into hsum at its end, in end order) */
#define MAXCB 256
static struct { VkCommandBuffer cb; uint64_t h; } cbh[MAXCB];
static uint64_t *cur(VkCommandBuffer cb)
{
    for (int i = 0; i < MAXCB; i++)
        if (cbh[i].cb == cb) return &cbh[i].h;
    for (int i = 0; i < MAXCB; i++)
        if (!cbh[i].cb) {
            cbh[i].cb = cb, cbh[i].h = 1469598103934665603ull;
            return &cbh[i].h;
        }
    return &cbh[0].h;
}
static void mix(uint64_t *h, uint64_t v)
{
    for (int k = 0; k < 8; k++) *h = (*h ^ ((v >> (8 * k)) & 0xff)) * 1099511628211ull;
}
#define BEGIN(cb, id)                     \
    int cnt_ = counted();                 \
    pthread_mutex_lock(&lock);            \
    uint64_t scratch_ = 0;                \
    (void)scratch_;                       \
    uint64_t *H = cnt_ ? cur(cb) : &scratch_; \
    ncmds += cnt_;                        \
    mix(H, id)
#define V(x) mix(H, (uint64_t)(x))
#define HD(x) mix(H, norm((uint64_t)(uintptr_t)(x)))
#define END() pthread_mutex_unlock(&lock)

#define N(name) static PFN_##name n_##name
N(vkCmdBindPipeline); N(vkCmdBindDescriptorSets); N(vkCmdBindVertexBuffers2); N(vkCmdBindVertexBuffers); N(vkCmdBindIndexBuffer);
N(vkCmdPushConstants); N(vkCmdDrawIndexed); N(vkCmdDraw); N(vkCmdSetViewport); N(vkCmdSetScissor); N(vkCmdSetCullMode);
N(vkCmdSetFrontFace); N(vkCmdSetDepthTestEnable); N(vkCmdSetDepthWriteEnable); N(vkCmdSetDepthCompareOp); N(vkCmdSetStencilTestEnable);
N(vkCmdSetStencilOp); N(vkCmdSetPrimitiveTopology); N(vkCmdSetDepthBiasEnable); N(vkCmdSetStencilReference); N(vkCmdSetBlendConstants);
N(vkCmdSetDepthBias); N(vkCmdPipelineBarrier2); N(vkCmdPipelineBarrier); N(vkCmdBeginRendering); N(vkCmdEndRendering);
N(vkBeginCommandBuffer); N(vkEndCommandBuffer); N(vkQueueSubmit2); N(vkQueueSubmit); N(vkCmdDispatch); N(vkCmdCopyBuffer);
#undef N

static VKAPI_ATTR void VKAPI_CALL l_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    BEGIN(cb, 1); V(bp); HD(p); END();
    n_vkCmdBindPipeline(cb, bp, p);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first,
                                                          uint32_t n, const VkDescriptorSet *s, uint32_t nd, const uint32_t *d)
{
    BEGIN(cb, 2); V(bp); HD(l); V(first); V(n);
    for (uint32_t i = 0; i < n; i++) HD(s[i]);
    V(nd);
    for (uint32_t i = 0; i < nd; i++) V(d[i]);
    END();
    n_vkCmdBindDescriptorSets(cb, bp, l, first, n, s, nd, d);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o,
                                                          const VkDeviceSize *sz, const VkDeviceSize *st)
{
    BEGIN(cb, 3); V(first); V(n);
    for (uint32_t i = 0; i < n; i++) { HD(b[i]); V(o[i]); V(sz ? sz[i] : 77); V(st ? st[i] : 77); }
    END();
    n_vkCmdBindVertexBuffers2(cb, first, n, b, o, sz, st);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o)
{
    BEGIN(cb, 4); V(first); V(n);
    for (uint32_t i = 0; i < n; i++) { HD(b[i]); V(o[i]); }
    END();
    n_vkCmdBindVertexBuffers(cb, first, n, b, o);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t)
{
    BEGIN(cb, 5); HD(b); V(o); V(t); END();
    n_vkCmdBindIndexBuffer(cb, b, o, t);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t sz, const void *v)
{
    BEGIN(cb, 6); HD(l); V(st); V(off); V(sz);
    for (uint32_t i = 0; i < sz; i++) V(((const uint8_t *)v)[i]);
    END();
    n_vkCmdPushConstants(cb, l, st, off, sz, v);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdDrawIndexed(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e)
{
    BEGIN(cb, 7); V(a); V(b); V(c); V(d); V(e); END();
    n_vkCmdDrawIndexed(cb, a, b, c, d, e);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdDraw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    BEGIN(cb, 8); V(a); V(b); V(c); V(d); END();
    n_vkCmdDraw(cb, a, b, c, d);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdSetViewport(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkViewport *v)
{
    BEGIN(cb, 9); V(f); V(n);
    for (uint32_t i = 0; i < n; i++) { uint32_t w[6]; memcpy(w, &v[i], 24); for (int k = 0; k < 6; k++) V(w[k]); }
    END();
    n_vkCmdSetViewport(cb, f, n, v);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdSetScissor(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkRect2D *r)
{
    BEGIN(cb, 10); V(f); V(n);
    for (uint32_t i = 0; i < n; i++) { V(r[i].offset.x); V(r[i].offset.y); V(r[i].extent.width); V(r[i].extent.height); }
    END();
    n_vkCmdSetScissor(cb, f, n, r);
}
#define ONE(id, Name, T)                                                       \
    static VKAPI_ATTR void VKAPI_CALL l_Cmd##Name(VkCommandBuffer cb, T v)     \
    {                                                                          \
        BEGIN(cb, id); V(v); END();                                            \
        n_vkCmd##Name(cb, v);                                                  \
    }
ONE(11, SetCullMode, VkCullModeFlags)
ONE(12, SetFrontFace, VkFrontFace)
ONE(13, SetDepthTestEnable, VkBool32)
ONE(14, SetDepthWriteEnable, VkBool32)
ONE(15, SetDepthCompareOp, VkCompareOp)
ONE(16, SetStencilTestEnable, VkBool32)
ONE(17, SetPrimitiveTopology, VkPrimitiveTopology)
ONE(18, SetDepthBiasEnable, VkBool32)
#undef ONE
static VKAPI_ATTR void VKAPI_CALL l_CmdSetStencilOp(VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp a, VkStencilOp b, VkStencilOp c, VkCompareOp d)
{
    BEGIN(cb, 19); V(f); V(a); V(b); V(c); V(d); END();
    n_vkCmdSetStencilOp(cb, f, a, b, c, d);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdSetStencilReference(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t r)
{
    BEGIN(cb, 20); V(f); V(r); END();
    n_vkCmdSetStencilReference(cb, f, r);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdSetBlendConstants(VkCommandBuffer cb, const float b[4])
{
    BEGIN(cb, 21); uint32_t w[4]; memcpy(w, b, 16); for (int k = 0; k < 4; k++) V(w[k]); END();
    n_vkCmdSetBlendConstants(cb, b);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdSetDepthBias(VkCommandBuffer cb, float a, float b, float c)
{
    BEGIN(cb, 22); uint32_t w[3]; memcpy(&w[0], &a, 4); memcpy(&w[1], &b, 4); memcpy(&w[2], &c, 4); V(w[0]); V(w[1]); V(w[2]); END();
    n_vkCmdSetDepthBias(cb, a, b, c);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    BEGIN(cb, 23); V(d->memoryBarrierCount); V(d->bufferMemoryBarrierCount); V(d->imageMemoryBarrierCount);
    for (uint32_t i = 0; i < d->imageMemoryBarrierCount; i++) {
        const VkImageMemoryBarrier2 *b = &d->pImageMemoryBarriers[i];
        V(b->srcStageMask); V(b->srcAccessMask); V(b->dstStageMask); V(b->dstAccessMask); V(b->oldLayout); V(b->newLayout); HD(b->image);
    }
    END();
    n_vkCmdPipelineBarrier2(cb, d);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags t, VkDependencyFlags f, uint32_t nm,
                                                       const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                                                       const VkImageMemoryBarrier *im)
{
    BEGIN(cb, 24); V(s); V(t); V(f); V(nm); V(nb); V(ni);
    for (uint32_t i = 0; i < ni; i++) { V(im[i].oldLayout); V(im[i].newLayout); HD(im[i].image); }
    END();
    n_vkCmdPipelineBarrier(cb, s, t, f, nm, m, nb, b, ni, im);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *r)
{
    BEGIN(cb, 25); V(r->flags); V(r->renderArea.extent.width); V(r->renderArea.extent.height); V(r->colorAttachmentCount);
    for (uint32_t i = 0; i < r->colorAttachmentCount; i++) { HD(r->pColorAttachments[i].imageView); V(r->pColorAttachments[i].loadOp); V(r->pColorAttachments[i].storeOp); }
    if (r->pDepthAttachment) { HD(r->pDepthAttachment->imageView); V(r->pDepthAttachment->loadOp); V(r->pDepthAttachment->storeOp); }
    END();
    n_vkCmdBeginRendering(cb, r);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdEndRendering(VkCommandBuffer cb)
{
    BEGIN(cb, 26); END();
    n_vkCmdEndRendering(cb);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{
    BEGIN(cb, 27); V(x); V(y); V(z); END();
    n_vkCmdDispatch(cb, x, y, z);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdCopyBuffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r)
{
    BEGIN(cb, 28); HD(s); HD(d); V(n);
    for (uint32_t i = 0; i < n; i++) { V(r[i].srcOffset); V(r[i].dstOffset); V(r[i].size); }
    END();
    n_vkCmdCopyBuffer(cb, s, d, n, r);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    if (!counted()) return n_vkBeginCommandBuffer(cb, bi);
    pthread_mutex_lock(&lock);
    uint64_t *H = cur(cb);
    *H = 1469598103934665603ull;
    mix(H, 100 + bi->flags);
    pthread_mutex_unlock(&lock);
    return n_vkBeginCommandBuffer(cb, bi);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_EndCommandBuffer(VkCommandBuffer cb)
{
    if (!counted()) return n_vkEndCommandBuffer(cb);
    pthread_mutex_lock(&lock);
    uint64_t *H = cur(cb);
    nends++;
    mix(&hsum, *H);
    pthread_mutex_unlock(&lock);
    return n_vkEndCommandBuffer(cb);
}
static void dump(void)
{
    const char *p = getenv("CMDHASH_OUT");
    if (!p || !*p) return;
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "cmds=%llu hash=%016llx ends=%llu handles=%u\n", (unsigned long long)ncmds, (unsigned long long)hsum, (unsigned long long)nends, hnext);
    fclose(f);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f)
{
    pthread_mutex_lock(&lock);
    dump();
    pthread_mutex_unlock(&lock);
    return n_vkQueueSubmit2(q, n, s, f);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f)
{
    pthread_mutex_lock(&lock);
    dump();
    pthread_mutex_unlock(&lock);
    return n_vkQueueSubmit(q, n, s, f);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL l_GetDeviceProcAddr(VkDevice d, const char *name);

static VKAPI_ATTR VkResult VKAPI_CALL l_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *out)
{
    VkLayerDeviceCreateInfo *lci = (VkLayerDeviceCreateInfo *)ci->pNext;
    while (lci && !(lci->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && lci->function == VK_LAYER_LINK_INFO))
        lci = (VkLayerDeviceCreateInfo *)lci->pNext;
    if (!lci) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = lci->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = lci->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    lci->u.pLayerInfo = lci->u.pLayerInfo->pNext;
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(VK_NULL_HANDLE, "vkCreateDevice");
    VkResult r = create(pd, ci, a, out);
    if (r != VK_SUCCESS) return r;
    next_gdpa = gdpa;
#define N(name) n_##name = (PFN_##name)gdpa(*out, #name)
    N(vkCmdBindPipeline); N(vkCmdBindDescriptorSets); N(vkCmdBindVertexBuffers2); N(vkCmdBindVertexBuffers); N(vkCmdBindIndexBuffer);
    N(vkCmdPushConstants); N(vkCmdDrawIndexed); N(vkCmdDraw); N(vkCmdSetViewport); N(vkCmdSetScissor); N(vkCmdSetCullMode);
    N(vkCmdSetFrontFace); N(vkCmdSetDepthTestEnable); N(vkCmdSetDepthWriteEnable); N(vkCmdSetDepthCompareOp); N(vkCmdSetStencilTestEnable);
    N(vkCmdSetStencilOp); N(vkCmdSetPrimitiveTopology); N(vkCmdSetDepthBiasEnable); N(vkCmdSetStencilReference); N(vkCmdSetBlendConstants);
    N(vkCmdSetDepthBias); N(vkCmdPipelineBarrier2); N(vkCmdPipelineBarrier); N(vkCmdBeginRendering); N(vkCmdEndRendering);
    N(vkBeginCommandBuffer); N(vkEndCommandBuffer); N(vkQueueSubmit2); N(vkQueueSubmit); N(vkCmdDispatch); N(vkCmdCopyBuffer);
#undef N
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL l_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out)
{
    VkLayerInstanceCreateInfo *lci = (VkLayerInstanceCreateInfo *)ci->pNext;
    while (lci && !(lci->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && lci->function == VK_LAYER_LINK_INFO))
        lci = (VkLayerInstanceCreateInfo *)lci->pNext;
    if (!lci) return VK_ERROR_INITIALIZATION_FAILED;
    next_gipa = lci->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    lci->u.pLayerInfo = lci->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    return create(ci, a, out);
}

static PFN_vkVoidFunction own(const char *name)
{
#define O(n) if (!strcmp(name, "vk" #n)) return (PFN_vkVoidFunction)l_##n
    O(CmdBindPipeline); O(CmdBindDescriptorSets); O(CmdBindVertexBuffers2); O(CmdBindVertexBuffers); O(CmdBindIndexBuffer);
    O(CmdPushConstants); O(CmdDrawIndexed); O(CmdDraw); O(CmdSetViewport); O(CmdSetScissor); O(CmdSetCullMode); O(CmdSetFrontFace);
    O(CmdSetDepthTestEnable); O(CmdSetDepthWriteEnable); O(CmdSetDepthCompareOp); O(CmdSetStencilTestEnable); O(CmdSetStencilOp);
    O(CmdSetPrimitiveTopology); O(CmdSetDepthBiasEnable); O(CmdSetStencilReference); O(CmdSetBlendConstants); O(CmdSetDepthBias);
    O(CmdPipelineBarrier2); O(CmdPipelineBarrier); O(CmdBeginRendering); O(CmdEndRendering); O(BeginCommandBuffer); O(EndCommandBuffer);
    O(QueueSubmit2); O(QueueSubmit); O(CmdDispatch); O(CmdCopyBuffer);
#undef O
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL l_GetDeviceProcAddr(VkDevice d, const char *name)
{
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)l_GetDeviceProcAddr;
    PFN_vkVoidFunction n = next_gdpa(d, name);
    if (!n) return NULL;
    PFN_vkVoidFunction f = own(name);
    return f ? f : n;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkb_cmdhash_GetDeviceProcAddr(VkDevice d, const char *name) { return l_GetDeviceProcAddr(d, name); }

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkb_cmdhash_GetInstanceProcAddr(VkInstance inst, const char *name)
{
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)l_CreateInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)l_CreateDevice;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkb_cmdhash_GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)l_GetDeviceProcAddr;
    return next_gipa ? next_gipa(inst, name) : NULL;
}
