/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * pv_suspend (PowerVR, driverID IMAGINATION_PROPRIETARY): dynamic renderings that suspend and resume reach the driver as
 * whole render pass instances, because Imagination's driver faults on the chains.
 *
 * What was shown (Pixel 10 Pro XL, DXT-48-1536, driver 25.1; RE3 952060 on DX12, 11-13 runs):
 * vkd3d-proton 3.1 turns its "tiler_suspend_resume" on for this driver (device_workarounds.c, with Arm, Qualcomm and the
 * Mesa tilers): every rendering is begun SUSPENDING when a command list may end inside it, and finished by RESUMING
 * parts, often empty and in fixup command buffers of their own (BR(S) Draw ER, BR(R) ER; a command buffer that starts
 * with BR(R) ER). At vkQueueSubmit2 the driver follows such a chain into the next sub-command of the submit
 * (IterateDynamicRenderSegments, across command buffers) and reads that one's scissor/depth-bias state, which it does not
 * have: SIGSEGV at vulkan.powervr.so+0x1887fc (GrabScissorDepthBiasBuffers+0x4c, address 0x48), the device lost, RE3
 * back on DX11 and black (a player log, and every DX12 start on the Pixel). Arm's driver gets the same pattern and works.
 *
 * The fix, at the driver's boundary (beneath every layer, which still see the app's flags): a part that SUSPENDS ends as
 * a whole pass, every attachment stored and nothing resolved yet (resolves belong to the last part); a part that RESUMES
 * begins as a whole pass, every attachment loaded. Every part is sent, empty ones too: leaving the empty resumed parts out
 * (an earlier form, 11-13 run4) showed stale and black frames on the Pixel and a slower menu (19-20 fps against 36 with
 * every part sent, run5), so that shortcut is gone. Other drivers: nothing installed.
 * Arm's Mali (driverID ARM_PROPRIETARY with Arm's vendorID 0x13B5: Mali, Immortalis; NOT Huawei's Maleoon, which reports Arm's
 * driverID with its own vendor 0x19E5: another GPU and driver, unchanged until shown on one), since 11-20: vkd3d-proton 3.x
 * records the same chains for it, and Mali's fault records on them (RE8 on a G615 and the G925, Lies of P on the G925: "TRANSLATION_
 * FAULT ... Write" at VA ~ shader core x 0x8000 + a small offset = a per-core scratch slot written at base 0) went away on the
 * G720's RE8 load window with the chains made whole (VKBRIDGE_PV_SUSPEND=1 arms). Why it may work
 * (a hypothesis, not shown): a part resumed on another command buffer can run shaders with the scratch (stack) setup of the
 * command buffer that began the pass, or of vkd3d's empty fixup command buffer that has none (base 0); a whole pass gives each
 * part its own begin and its own scratch setup. Other drivers: nothing installed. A per-device line at the device's end counts
 * the parts made whole (0 for apps that never suspend: DXVK, Zink).
 * VKBRIDGE_PV_SUSPEND=0: off; =1: on whatever the driver (host tests). Our own code from the Vulkan specification.
 *
 * Two rules the whole passes must keep that the parts did not need (11-20; host/suspspec_test.sh checks both at the driver):
 *  - VKBRIDGE_PVSUSP_STORE_NONE (default on): a suspending part's depth or stencil attachment in a layout read-only for that
 *    aspect is stored with STORE_OP_NONE, not STORE: the pass may not write it (vkd3d binds read-only depth while shaders
 *    sample it in the same pass: soft particles, fog). Needs STORE_OP_NONE (Vulkan 1.3 on the device; else STORE as before).
 *  - VKBRIDGE_PVSUSP_BARRIER (default on): one barrier before each resumed part, because as whole passes the parts are
 *    separate render pass instances and dynamic rendering has no implicit dependency between them (the previous part's
 *    STORE and draws vs this part's LOAD and draws). The narrowest one that orders them: attachment stages only, BY_REGION
 *    (framebuffer-local, so a tiler need not flush whole tiles for it), colour only when the part has colour attachments,
 *    depth/stencil only when its layout is writable (a read-only depth was not written by the previous part: the parts of
 *    one instance have the same attachments and layouts); a part with nothing writable gets none. Counted in the
 *    device line; its cost on a device is for an A/B (VKBRIDGE_PVSUSP_BARRIER=0 vs 1, LoP / RE8 DX12).
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdlib.h>
#include <string.h>

#define MAXC 16

static PFN_vkCmdBeginRendering next_begin[VKB_MAX_TABLES];
static uint64_t n_whole, n_dev[VKB_MAX_TABLES];
static int arm_of[VKB_MAX_TABLES]; /* installed for Arm's driver (else PowerVR's, or forced) */
static int any_on, mali_off; /* for the report's row: installed on some device / switched off on a Mali */
static PFN_vkCmdPipelineBarrier next_barrier[VKB_MAX_TABLES]; /* NULL: VKBRIDGE_PVSUSP_BARRIER=0 at install */
static PFN_vkCmdPipelineBarrier real_barrier[VKB_MAX_TABLES];  /* the driver's, for a live flip to 1 */
static int store_none_ok[VKB_MAX_TABLES];                      /* the device has STORE_OP_NONE */
static int store_none_of[VKB_MAX_TABLES]; /* STORE_OP_NONE for read-only depth/stencil (switch on and the device has it) */
static uint64_t n_ronone, n_bar;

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

/* storeOp of a suspending part's depth (stencil 0) or stencil (1) attachment */
static VkAttachmentStoreOp susp_store(uint32_t id, const VkRenderingAttachmentInfo *a, int stencil)
{
    /* live (server_live.c): <cache dir>/live may flip it per part; each part is valid either way */
    int on = store_none_ok[id] && vkb_live_get(VKB_LIVE_PVSUSP_STORE_NONE, store_none_of[id]);
    if (on && a->imageView && ds_read_only(a->imageLayout, stencil)) {
        __atomic_add_fetch(&n_ronone, 1, __ATOMIC_RELAXED);
        return VK_ATTACHMENT_STORE_OP_NONE;
    }
    return VK_ATTACHMENT_STORE_OP_STORE;
}

/* The barrier before a resumed part made whole (see the top) */
static void resume_barrier(uint32_t id, VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    /* live (server_live.c): flipped per resumed part; a barrier more or less is valid either way */
    PFN_vkCmdPipelineBarrier b = vkb_live_get(VKB_LIVE_PVSUSP_BARRIER, next_barrier[id] != NULL) ? real_barrier[id] : NULL;
    if (!b) return;
    VkPipelineStageFlags stages = 0;
    VkAccessFlags src = 0, dst = 0;
    int colour = 0;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) colour |= ri->pColorAttachments[i].imageView != VK_NULL_HANDLE;
    if (colour) {
        stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        src |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dst |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    }
    int ds = (ri->pDepthAttachment && ri->pDepthAttachment->imageView && !ds_read_only(ri->pDepthAttachment->imageLayout, 0)) ||
             (ri->pStencilAttachment && ri->pStencilAttachment->imageView && !ds_read_only(ri->pStencilAttachment->imageLayout, 1));
    if (ds) {
        stages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        src |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dst |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if (!stages) return; /* nothing the previous part could have written */
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, src, dst};
    b(cb, stages, stages, VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
    __atomic_add_fetch(&n_bar, 1, __ATOMIC_RELAXED);
}

static void count(uint32_t id)
{
    if (id < VKB_MAX_TABLES) __atomic_add_fetch(&n_dev[id], 1, __ATOMIC_RELAXED);
    uint64_t w = __atomic_add_fetch(&n_whole, 1, __ATOMIC_RELAXED);
    if (w == 1)
        VKB_INFO("errata: pv_suspend: a suspended or resumed dynamic rendering reached the driver as whole passes (%s)",
                 id < VKB_MAX_TABLES && arm_of[id] ? "Mali default; VKBRIDGE_PV_SUSPEND=0 turns it off"
                                                   : "PowerVR faults on the chains: vulkan.powervr.so GrabScissorDepthBiasBuffers at submit");
}

static VKAPI_ATTR void VKAPI_CALL pvs_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    vkb_srv_table *t = vkb_srv_current_table();
    PFN_vkCmdBeginRendering next = t && t->id < VKB_MAX_TABLES ? next_begin[t->id] : NULL;
    if (!next) return;
    const VkRenderingFlags sr = VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT;
    if (!ri || !(ri->flags & sr) || ri->colorAttachmentCount > MAXC) {
        if (ri && (ri->flags & sr))
            VKB_ONCE(VKB_LOG_WARN, "errata: pv_suspend: a rendering with more than %d colour attachments suspends or resumes; sent as it is "
                                   "(logged once)", MAXC);
        next(cb, ri);
        return;
    }
    int resuming = (ri->flags & VK_RENDERING_RESUMING_BIT) != 0, suspending = (ri->flags & VK_RENDERING_SUSPENDING_BIT) != 0;
    VkRenderingInfo info = *ri;
    VkRenderingAttachmentInfo col[MAXC], dep, sten;
    info.flags &= ~sr;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) {
        col[i] = ri->pColorAttachments[i];
        if (resuming) col[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        if (suspending) {
            col[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            col[i].resolveMode = VK_RESOLVE_MODE_NONE;
            col[i].resolveImageView = VK_NULL_HANDLE;
        }
    }
    info.pColorAttachments = ri->colorAttachmentCount ? col : NULL;
    if (ri->pDepthAttachment) {
        dep = *ri->pDepthAttachment;
        if (resuming) dep.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        if (suspending) dep.storeOp = susp_store(t->id, &dep, 0), dep.resolveMode = VK_RESOLVE_MODE_NONE, dep.resolveImageView = VK_NULL_HANDLE;
        info.pDepthAttachment = &dep;
    }
    if (ri->pStencilAttachment) {
        sten = *ri->pStencilAttachment;
        if (resuming) sten.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        if (suspending) sten.storeOp = susp_store(t->id, &sten, 1), sten.resolveMode = VK_RESOLVE_MODE_NONE, sten.resolveImageView = VK_NULL_HANDLE;
        info.pStencilAttachment = &sten;
    }
    count(t->id);
    if (resuming) resume_barrier(t->id, cb, ri);
    next(cb, &info);
}

void vkb_pvsusp_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !t->dt.vkCmdBeginRendering) return;
    const char *v = vkb_srv_env("VKBRIDGE_PV_SUSPEND");
    VkDriverId did = vkb_driver_id(&t->real, t->physical, t->api_version);
    VkPhysicalDeviceProperties pp;
    memset(&pp, 0, sizeof(pp));
    if (t->real.vkGetPhysicalDeviceProperties) t->real.vkGetPhysicalDeviceProperties(t->physical, &pp);
    int mali = did == VK_DRIVER_ID_ARM_PROPRIETARY && pp.vendorID == 0x13B5u;
    int on = v && *v ? strcmp(v, "0") != 0 : did == VK_DRIVER_ID_IMAGINATION_PROPRIETARY || mali;
    if (!on) {
        if (mali) __atomic_store_n(&mali_off, 1, __ATOMIC_RELAXED);
        if (mali) VKB_INFO("errata: pv_suspend off on device %u (VKBRIDGE_PV_SUSPEND=0): suspend/resume chains reach Arm's driver as they are", t->id);
        return;
    }
    arm_of[t->id] = mali;
    __atomic_store_n(&any_on, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&n_dev[t->id], 0, __ATOMIC_RELAXED);
    next_begin[t->id] = t->dt.vkCmdBeginRendering;
    const char *sn = vkb_srv_env("VKBRIDGE_PVSUSP_STORE_NONE"), *sb = vkb_srv_env("VKBRIDGE_PVSUSP_BARRIER");
    uint32_t api = t->api_version < pp.apiVersion ? t->api_version : pp.apiVersion;
    int want_none = !(sn && !strcmp(sn, "0"));
    store_none_ok[t->id] = api >= VK_API_VERSION_1_3;
    store_none_of[t->id] = want_none && store_none_ok[t->id];
    real_barrier[t->id] = t->real.vkCmdPipelineBarrier;
    vkb_live_start(); /* both switches are live: <cache dir>/live flips them within a launch */
    next_barrier[t->id] = sb && !strcmp(sb, "0") ? NULL : t->real.vkCmdPipelineBarrier;
    VKB_INFO("errata: pv_suspend on device %u: read-only depth/stencil of suspending parts stored %s; %s before each resumed part",
             t->id, store_none_of[t->id] ? "NONE" : want_none ? "STORE (no STORE_OP_NONE below Vulkan 1.3)" : "STORE (VKBRIDGE_PVSUSP_STORE_NONE=0)",
             next_barrier[t->id] ? "an attachment barrier (by region)" : "no barrier (VKBRIDGE_PVSUSP_BARRIER=0)");
    t->dt.vkCmdBeginRendering = t->real.vkCmdBeginRendering = pvs_CmdBeginRendering;
}

/* when an installed device goes: the process's totals so far (a line only where it was installed) */
void vkb_pvsusp_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !next_begin[t->id]) return;
    next_begin[t->id] = NULL;
    VKB_INFO("errata: pv_suspend: device %u gone; %llu rendering part(s) begun as whole passes so far (this device: %llu); "
             "read-only depth/stencil stored NONE in %llu part(s); %llu barrier(s) before resumed parts", t->id,
             (unsigned long long)__atomic_load_n(&n_whole, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&n_dev[t->id], __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&n_ronone, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&n_bar, __ATOMIC_RELAXED));
}

/* The report's row (server_report.c): 1 = on somewhere (*parts so far), 0 = switched off on a Mali, -1 = never installed */
int vkb_pvsusp_report(uint64_t *parts)
{
    *parts = __atomic_load_n(&n_whole, __ATOMIC_RELAXED);
    return __atomic_load_n(&any_on, __ATOMIC_RELAXED) ? 1 : __atomic_load_n(&mali_off, __ATOMIC_RELAXED) ? 0 : -1;
}
