/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * suspcheck_layer: a Vulkan layer for the SERVER's side of host tests that checks, at the driver, the rules of dynamic
 * renderings that suspend and resume, and of the whole passes server_pvsusp.c makes of them (lavapipe accepts every
 * breach silently, Mali's driver may not). host/suspspec_test.sh loads it into the server only
 * (VK_INSTANCE_LAYERS=VK_LAYER_VKB_suspcheck). Counted per process, written to $SUSPCHECK_OUT after every
 * vkEndCommandBuffer and vkQueueSubmit, counted from the last vkCreateDevice (one line: "between=N ro_store=N unordered=N parts=N
 * whole=N first=<name>"):
 *   between    a command recorded after a rendering part that SUSPENDS and before the part that RESUMES it in the same
 *              command buffer (the specification: no action or synchronization command may come between them; a command
 *              buffer may END suspended, but nothing may follow the suspending part in it);
 *   ro_store   a render pass instance (not suspending) whose depth or stencil attachment is in a read-only layout for that
 *              aspect with storeOp STORE (a store into an attachment the pass may not write; vkd3d binds read-only depth
 *              while shaders sample it);
 *   unordered  a render pass instance (not resuming) that LOADs an attachment the previous instance in the same command
 *              buffer wrote (any attachment of a non-read-only layout, storeOp STORE), with no barrier between them whose
 *              source covers attachment writes (dynamic rendering has no implicit dependency between instances);
 *   parts / whole  renderings begun with suspend/resume flags / without.
 * The tests record one command buffer at a time, in submission order.
 */
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))
#define MAXCB 64
#define MAXV 18

typedef struct cbs {
    VkCommandBuffer cb;
    int susp_open;     /* the last part suspended; waiting for its resume */
    int cur_suspends;  /* the open rendering began SUSPENDING */
    VkImageView cur[MAXV];   /* the open instance's stored, writable attachments */
    int ncur;
} cbs;
/* the previous instance's stored, writable attachments with no barrier since: across command buffers too, in recording
 * order (the tests record in submission order; command buffer boundaries add no dependency) */
static VkImageView wrote[MAXV];
static int nwrote;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static cbs table[MAXCB];
static uint64_t n_between, n_ro, n_unord, n_parts, n_whole;
static char first[128];
static PFN_vkGetInstanceProcAddr next_gipa;
static PFN_vkGetDeviceProcAddr next_gdpa;
static PFN_vkCmdBeginRendering next_begin, next_begin_khr;
static PFN_vkCmdEndRendering next_end, next_end_khr;
static PFN_vkCmdPipelineBarrier next_barrier;
static PFN_vkCmdPipelineBarrier2 next_barrier2, next_barrier2_khr;
static PFN_vkCmdCopyQueryPoolResults next_copyq;
static PFN_vkCmdFillBuffer next_fill;
static PFN_vkCmdWriteTimestamp next_ts;
static PFN_vkCmdWriteTimestamp2 next_ts2;
static PFN_vkCmdResetQueryPool next_resetq;
static PFN_vkCmdSetEvent next_setev;
static PFN_vkCmdResetEvent next_resetev;
static PFN_vkCmdDispatch next_dispatch;
static PFN_vkCmdCopyBuffer next_copyb;
static PFN_vkBeginCommandBuffer next_begin_cb;
static PFN_vkEndCommandBuffer next_end_cb;
static PFN_vkQueueSubmit next_submit;
static PFN_vkQueueSubmit2 next_submit2;

static void dump(void)
{
    const char *p = getenv("SUSPCHECK_OUT");
    if (!p || !*p) return;
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "between=%llu ro_store=%llu unordered=%llu parts=%llu whole=%llu first=%s\n", (unsigned long long)n_between,
            (unsigned long long)n_ro, (unsigned long long)n_unord, (unsigned long long)n_parts, (unsigned long long)n_whole,
            first[0] ? first : "-");
    fclose(f);
}

/* with lock held */
static cbs *st(VkCommandBuffer cb)
{
    cbs *free_slot = NULL;
    for (int i = 0; i < MAXCB; i++) {
        if (table[i].cb == cb) return &table[i];
        if (!table[i].cb && !free_slot) free_slot = &table[i];
    }
    if (!free_slot) free_slot = &table[(uintptr_t)cb % MAXCB];
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->cb = cb;
    return free_slot;
}

static void cmd(VkCommandBuffer cb, const char *name)
{
    pthread_mutex_lock(&lock);
    cbs *s = st(cb);
    if (s->susp_open) {
        n_between++;
        if (!first[0]) snprintf(first, sizeof(first), "%s", name);
    }
    pthread_mutex_unlock(&lock);
}

static int ds_read_only(VkImageLayout l, int stencil)
{
    switch (l) {
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
    case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:
        return 1;
    case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
    case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
        return !stencil;
    case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
    case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
        return stencil;
    default:
        return 0;
    }
}

static void begin_common(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    pthread_mutex_lock(&lock);
    cbs *s = st(cb);
    int resuming = (ri->flags & VK_RENDERING_RESUMING_BIT) != 0, suspending = (ri->flags & VK_RENDERING_SUSPENDING_BIT) != 0;
    if (resuming || suspending) n_parts++;
    else n_whole++;
    if (s->susp_open && !resuming) { /* a new instance while one is suspended: the breach is the begin itself */
        n_between++;
        if (!first[0]) snprintf(first, sizeof(first), "vkCmdBeginRendering (not resuming)");
    }
    s->susp_open = 0;
    s->cur_suspends = suspending;
    s->ncur = 0;
    const VkRenderingAttachmentInfo *a[MAXV];
    int stencil[MAXV], na = 0;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && na < MAXV - 2; i++) a[na] = &ri->pColorAttachments[i], stencil[na++] = -1;
    if (ri->pDepthAttachment) a[na] = ri->pDepthAttachment, stencil[na++] = 0;
    if (ri->pStencilAttachment) a[na] = ri->pStencilAttachment, stencil[na++] = 1;
    for (int i = 0; i < na; i++) {
        if (!a[i]->imageView) continue;
        int ro = stencil[i] >= 0 && ds_read_only(a[i]->imageLayout, stencil[i]);
        if (!suspending && ro && a[i]->storeOp == VK_ATTACHMENT_STORE_OP_STORE) n_ro++;
        if (!resuming && a[i]->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
            for (int k = 0; k < nwrote; k++)
                if (wrote[k] == a[i]->imageView) {
                    n_unord++;
                    break;
                }
        if (!ro && (suspending || a[i]->storeOp == VK_ATTACHMENT_STORE_OP_STORE) && s->ncur < MAXV) s->cur[s->ncur++] = a[i]->imageView;
    }
    pthread_mutex_unlock(&lock);
}

static void end_common(VkCommandBuffer cb)
{
    pthread_mutex_lock(&lock);
    cbs *s = st(cb);
    s->susp_open = s->cur_suspends;
    memcpy(wrote, s->cur, sizeof(s->cur));
    nwrote = s->ncur;
    pthread_mutex_unlock(&lock);
}

static const VkAccessFlags2 ATT_W = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;

static void barrier_common(VkCommandBuffer cb, const char *name, VkAccessFlags2 src)
{
    cmd(cb, name);
    pthread_mutex_lock(&lock);
    if (src & ATT_W) nwrote = 0;
    pthread_mutex_unlock(&lock);
}

static VKAPI_ATTR void VKAPI_CALL l_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    begin_common(cb, ri);
    next_begin(cb, ri);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdBeginRenderingKHR(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    begin_common(cb, ri);
    (next_begin_khr ? next_begin_khr : next_begin)(cb, ri);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdEndRendering(VkCommandBuffer cb)
{
    next_end(cb);
    end_common(cb);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdEndRenderingKHR(VkCommandBuffer cb)
{
    (next_end_khr ? next_end_khr : next_end)(cb);
    end_common(cb);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags f,
                                                       uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                                                       const VkImageMemoryBarrier *im)
{
    VkAccessFlags2 src = 0;
    for (uint32_t i = 0; i < nm; i++) src |= m[i].srcAccessMask;
    for (uint32_t i = 0; i < ni; i++) src |= im[i].srcAccessMask;
    barrier_common(cb, "vkCmdPipelineBarrier", src);
    next_barrier(cb, ss, ds, f, nm, m, nb, b, ni, im);
}
static VkAccessFlags2 src2(const VkDependencyInfo *d)
{
    VkAccessFlags2 src = 0;
    for (uint32_t i = 0; i < d->memoryBarrierCount; i++) src |= d->pMemoryBarriers[i].srcAccessMask;
    for (uint32_t i = 0; i < d->imageMemoryBarrierCount; i++) src |= d->pImageMemoryBarriers[i].srcAccessMask;
    return src;
}
static VKAPI_ATTR void VKAPI_CALL l_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    barrier_common(cb, "vkCmdPipelineBarrier2", src2(d));
    next_barrier2(cb, d);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdPipelineBarrier2KHR(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    barrier_common(cb, "vkCmdPipelineBarrier2KHR", src2(d));
    (next_barrier2_khr ? next_barrier2_khr : next_barrier2)(cb, d);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdCopyQueryPoolResults(VkCommandBuffer cb, VkQueryPool p, uint32_t f, uint32_t n, VkBuffer b, VkDeviceSize o,
                                                            VkDeviceSize s, VkQueryResultFlags fl)
{
    cmd(cb, "vkCmdCopyQueryPoolResults");
    next_copyq(cb, p, f, n, b, o, s, fl);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdFillBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize s, uint32_t d)
{
    cmd(cb, "vkCmdFillBuffer");
    next_fill(cb, b, o, s, d);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdWriteTimestamp(VkCommandBuffer cb, VkPipelineStageFlagBits st_, VkQueryPool p, uint32_t q)
{
    cmd(cb, "vkCmdWriteTimestamp");
    next_ts(cb, st_, p, q);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdWriteTimestamp2(VkCommandBuffer cb, VkPipelineStageFlags2 st_, VkQueryPool p, uint32_t q)
{
    cmd(cb, "vkCmdWriteTimestamp2");
    next_ts2(cb, st_, p, q);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdResetQueryPool(VkCommandBuffer cb, VkQueryPool p, uint32_t f, uint32_t n)
{
    cmd(cb, "vkCmdResetQueryPool");
    next_resetq(cb, p, f, n);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdSetEvent(VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags s)
{
    cmd(cb, "vkCmdSetEvent");
    next_setev(cb, e, s);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdResetEvent(VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags s)
{
    cmd(cb, "vkCmdResetEvent");
    next_resetev(cb, e, s);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{
    cmd(cb, "vkCmdDispatch");
    next_dispatch(cb, x, y, z);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdCopyBuffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r)
{
    cmd(cb, "vkCmdCopyBuffer");
    next_copyb(cb, s, d, n, r);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    pthread_mutex_lock(&lock);
    cbs *s = st(cb);
    s->susp_open = s->cur_suspends = s->ncur = 0;
    pthread_mutex_unlock(&lock);
    return next_begin_cb(cb, bi);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_EndCommandBuffer(VkCommandBuffer cb)
{
    VkResult r = next_end_cb(cb);
    pthread_mutex_lock(&lock);
    dump();
    pthread_mutex_unlock(&lock);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL l_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f)
{
    pthread_mutex_lock(&lock);
    dump();
    pthread_mutex_unlock(&lock);
    return next_submit(q, n, s, f);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f)
{
    pthread_mutex_lock(&lock);
    dump();
    pthread_mutex_unlock(&lock);
    return next_submit2(q, n, s, f);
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
    next_gdpa = gdpa; /* one driver below: the same entry points for every device */
    pthread_mutex_lock(&lock); /* counts are per device (one test program each), whether the loader kept the layer loaded or not */
    n_between = n_ro = n_unord = n_parts = n_whole = 0;
    first[0] = 0;
    nwrote = 0;
    memset(table, 0, sizeof(table));
    pthread_mutex_unlock(&lock);
#define G(v, n) v = (void *)gdpa(*out, n)
    G(next_begin, "vkCmdBeginRendering"); G(next_begin_khr, "vkCmdBeginRenderingKHR");
    G(next_end, "vkCmdEndRendering"); G(next_end_khr, "vkCmdEndRenderingKHR");
    G(next_barrier, "vkCmdPipelineBarrier"); G(next_barrier2, "vkCmdPipelineBarrier2"); G(next_barrier2_khr, "vkCmdPipelineBarrier2KHR");
    G(next_copyq, "vkCmdCopyQueryPoolResults"); G(next_fill, "vkCmdFillBuffer"); G(next_ts, "vkCmdWriteTimestamp");
    G(next_ts2, "vkCmdWriteTimestamp2"); G(next_resetq, "vkCmdResetQueryPool"); G(next_setev, "vkCmdSetEvent");
    G(next_resetev, "vkCmdResetEvent"); G(next_dispatch, "vkCmdDispatch"); G(next_copyb, "vkCmdCopyBuffer");
    G(next_begin_cb, "vkBeginCommandBuffer"); G(next_end_cb, "vkEndCommandBuffer"); G(next_submit, "vkQueueSubmit");
    G(next_submit2, "vkQueueSubmit2");
#undef G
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
    O(CmdBeginRendering); O(CmdBeginRenderingKHR); O(CmdEndRendering); O(CmdEndRenderingKHR);
    O(CmdPipelineBarrier); O(CmdPipelineBarrier2); O(CmdPipelineBarrier2KHR); O(CmdCopyQueryPoolResults); O(CmdFillBuffer);
    O(CmdWriteTimestamp); O(CmdWriteTimestamp2); O(CmdResetQueryPool); O(CmdSetEvent); O(CmdResetEvent); O(CmdDispatch);
    O(CmdCopyBuffer); O(BeginCommandBuffer); O(EndCommandBuffer); O(QueueSubmit); O(QueueSubmit2);
#undef O
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL l_GetDeviceProcAddr(VkDevice d, const char *name)
{
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)l_GetDeviceProcAddr;
    PFN_vkVoidFunction n = next_gdpa(d, name);
    if (!n) return NULL; /* not offered below: not offered here either */
    PFN_vkVoidFunction f = own(name);
    return f ? f : n;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkb_suspcheck_GetDeviceProcAddr(VkDevice d, const char *name) { return l_GetDeviceProcAddr(d, name); }

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkb_suspcheck_GetInstanceProcAddr(VkInstance inst, const char *name)
{
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)l_CreateInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)l_CreateDevice;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkb_suspcheck_GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)l_GetDeviceProcAddr;
    return next_gipa ? next_gipa(inst, name) : NULL;
}
