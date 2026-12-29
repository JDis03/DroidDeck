/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * fsr_null_strip: vkd3d-proton chains a VkRenderingFragmentShadingRateAttachmentInfoKHR into EVERY dynamic rendering on GPUs with
 * attachmentFragmentShadingRate (Mali-G925, G720: vkd3d 3b5dd10 command.c:23339-23351), with imageView VK_NULL_HANDLE when the game
 * set no shading-rate image. A NULL view means no shading-rate attachment (the spec), yet Arm's driver takes a slow path for it:
 * a Lies of P run on the G925 spent 85.9-86.4 ms on each attachment-less 16384x16384 pass carrying the struct (16:49, x36-38,
 * 62 % of GPU time; stuck load) and 0.16-0.36 ms on the same passes without it (VK_KHR_fragment_shading_rate hidden, 17:41-17:42).
 *
 * The strip: in the server's vkCmdBeginRendering, nearest the driver (beneath noattach and pv_suspend: it sees their renderings and
 * restarts too), a shading-rate struct with imageView NULL at the head of pNext (where vkd3d puts it) is left out; the rest of the chain
 * goes on as it was. A struct with a real view is kept; a null-view one deeper in the chain is kept and counted (the structs before it
 * cannot be copied without knowing their size). On by default on Mali (Arm's driver and vendor 0x13B5, pv_suspend's rule; Maleoon and
 * other GPUs untouched); VKBRIDGE_FSR_NULL_STRIP=1 turns it on anywhere, =0 off. A line at the first strip, the totals when a device goes;
 * vkb_fsrstrip_stripped() feeds noattach's 10-s line.
 *
 * Test observer (host only, VKBRIDGE_TEST_FSR_SEEN=1): installed nearest the driver, it counts the shading-rate structs that reach
 * it (no view / with a view) and prints them when the device goes, so a host test sees what the driver is given.
 * Our own code from the Vulkan specification.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdlib.h>
#include <string.h>

static PFN_vkCmdBeginRendering obs_next[VKB_MAX_TABLES], strip_next[VKB_MAX_TABLES];
static uint64_t n_stripped[VKB_MAX_TABLES], n_deep[VKB_MAX_TABLES];
static int said;
static uint64_t obs_null[VKB_MAX_TABLES], obs_view[VKB_MAX_TABLES];

static uint32_t tid(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < VKB_MAX_TABLES ? t->id : 0;
}

static VKAPI_ATTR void VKAPI_CALL obs_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    uint32_t id = tid();
    if (!obs_next[id]) return;
    for (const VkBaseInStructure *p = ri ? (const VkBaseInStructure *)ri->pNext : NULL; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR)
            __atomic_add_fetch(((const VkRenderingFragmentShadingRateAttachmentInfoKHR *)p)->imageView ? &obs_view[id] : &obs_null[id], 1,
                               __ATOMIC_RELAXED);
    obs_next[id](cb, ri);
}

uint64_t vkb_fsrstrip_stripped(uint32_t id)
{
    return id < VKB_MAX_TABLES ? __atomic_load_n(&n_stripped[id], __ATOMIC_RELAXED) : 0;
}

static int null_fsr(const VkBaseInStructure *p)
{
    return p && p->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR &&
           !((const VkRenderingFragmentShadingRateAttachmentInfoKHR *)p)->imageView;
}

static VKAPI_ATTR void VKAPI_CALL strip_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    uint32_t id = tid();
    PFN_vkCmdBeginRendering next = strip_next[id];
    if (!next) return;
    if (!ri || !ri->pNext) { next(cb, ri); return; }
    const VkBaseInStructure *head = (const VkBaseInStructure *)ri->pNext;
    if (null_fsr(head)) {
        VkRenderingInfo out = *ri;
        out.pNext = head->pNext;
        if (__atomic_add_fetch(&n_stripped[id], 1, __ATOMIC_RELAXED) == 1 && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
            VKB_INFO("fsr_null_strip: a shading-rate attachment struct with no view left out of a rendering before the driver (device %u; "
                     "VKBRIDGE_FSR_NULL_STRIP=0 keeps it)", id);
        next(cb, &out);
        return;
    }
    for (const VkBaseInStructure *p = head->pNext; p; p = p->pNext)
        if (null_fsr(p)) { __atomic_add_fetch(&n_deep[id], 1, __ATOMIC_RELAXED); break; }
    next(cb, ri);
}

void vkb_fsrstrip_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !t->dt.vkCmdBeginRendering) return;
    const char *obs = getenv("VKBRIDGE_TEST_FSR_SEEN");
    if (obs && *obs && strcmp(obs, "0") != 0) {
        obs_null[t->id] = obs_view[t->id] = 0;
        obs_next[t->id] = t->dt.vkCmdBeginRendering;
        t->dt.vkCmdBeginRendering = t->real.vkCmdBeginRendering = obs_CmdBeginRendering;
    }
    const char *v = vkb_srv_env("VKBRIDGE_FSR_NULL_STRIP");
    int on;
    if (v && *v) on = strcmp(v, "0") != 0;
    else {
        VkPhysicalDeviceProperties pp;
        memset(&pp, 0, sizeof(pp));
        if (t->real.vkGetPhysicalDeviceProperties) t->real.vkGetPhysicalDeviceProperties(t->physical, &pp);
        on = vkb_driver_id(&t->real, t->physical, t->api_version) == VK_DRIVER_ID_ARM_PROPRIETARY && pp.vendorID == 0x13B5u;
    }
    if (!on) {
        if (v && *v) VKB_INFO("fsr_null_strip off on device %u (VKBRIDGE_FSR_NULL_STRIP=0)", t->id);
        return;
    }
    n_stripped[t->id] = n_deep[t->id] = 0;
    strip_next[t->id] = t->dt.vkCmdBeginRendering;
    t->dt.vkCmdBeginRendering = t->real.vkCmdBeginRendering = strip_CmdBeginRendering;
}

void vkb_fsrstrip_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    if (strip_next[t->id]) {
        strip_next[t->id] = NULL;
        uint64_t s = __atomic_load_n(&n_stripped[t->id], __ATOMIC_RELAXED), d = __atomic_load_n(&n_deep[t->id], __ATOMIC_RELAXED);
        if (s || d)
            VKB_INFO("fsr_null_strip: device %u: %llu null-view shading-rate struct(s) left out before the driver, %llu deeper in the chain kept",
                     t->id, (unsigned long long)s, (unsigned long long)d);
    }
    if (obs_next[t->id]) {
        obs_next[t->id] = NULL;
        VKB_INFO("test: fsr observer, device %u: %llu shading-rate struct(s) with no view and %llu with a view reached the driver", t->id,
                 (unsigned long long)__atomic_load_n(&obs_null[t->id], __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&obs_view[t->id], __ATOMIC_RELAXED));
    }
}
