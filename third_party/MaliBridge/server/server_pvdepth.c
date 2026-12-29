/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * pv_depth_nearest (PowerVR): depth comparison samplers filter with NEAREST where the driver cannot filter the depth formats
 * linearly.
 *
 * What was shown (Pixel 10 Pro XL, DXT-48-1536, driver 25.1, 11-13): every depth format a D3D game's shadow maps use reports no
 * SAMPLED_IMAGE_FILTER_LINEAR (D24_UNORM_S8_UINT, X8_D24_UNORM, D32_SFLOAT, D32_SFLOAT_S8_UINT: optimal features 0xce01; only
 * D16_UNORM has it, 0xde01). D3D11/12 require filtered comparison sampling of those formats (hardware PCF), so DXVK and
 * vkd3d-proton hand the driver comparison samplers with LINEAR filters on them, which Vulkan leaves undefined there. RE3 952060
 * on the Pixel, DX11 and DX12 alike: a near-black world with scattered lit pixels and a saturated character, white once bloom
 * spreads it.
 *
 * The fix: on such a driver, a sampler made with compareEnable gets NEAREST min/mag filters (the comparison itself stays: one
 * texel compared, as D3D's point comparison filter does); other samplers are untouched. A lead (seen on the Pixel once, no bug
 * shown fixed yet): installed only with VKBRIDGE_PV_DEPTH_NEAREST=1, and then only where the driver is Imagination's and a depth
 * format lacks linear filtering; never on another driver. Default: not installed (as before).
 * VKBRIDGE_TEST_PV_DEPTH_UNFILTERED=1 (host tests only): the depth formats are taken as not linearly filterable.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <string.h>

static PFN_vkCreateSampler next_create[VKB_MAX_TABLES];
static uint64_t n_changed[VKB_MAX_TABLES];

static VKAPI_ATTR VkResult VKAPI_CALL pvd_CreateSampler(VkDevice d, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *s)
{
    vkb_srv_table *t = vkb_srv_current_table();
    PFN_vkCreateSampler next = t && t->id < VKB_MAX_TABLES ? next_create[t->id] : NULL;
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    if (!ci || !ci->compareEnable || (ci->magFilter == VK_FILTER_NEAREST && ci->minFilter == VK_FILTER_NEAREST)) return next(d, ci, a, s);
    VkSamplerCreateInfo c = *ci;
    c.magFilter = c.minFilter = VK_FILTER_NEAREST;
    if (__atomic_add_fetch(&n_changed[t->id], 1, __ATOMIC_RELAXED) == 1)
        VKB_INFO("errata: pv_depth_nearest: depth comparison samplers filter NEAREST on device %u (this driver filters no D24/D32 depth format "
                 "linearly; linear PCF there is undefined)", t->id);
    return next(d, &c, a, s);
}

void vkb_pvdepth_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !t->dt.vkCreateSampler) return;
    const char *v = vkb_srv_env("VKBRIDGE_PV_DEPTH_NEAREST");
    if (!(v && !strcmp(v, "1"))) return; /* a lead: off unless asked */
    int on = vkb_driver_id(&t->real, t->physical, t->api_version) == VK_DRIVER_ID_IMAGINATION_PROPRIETARY;
    if (on && t->real.vkGetPhysicalDeviceFormatProperties) {
        static const VkFormat f[] = {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D32_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT};
        int unfiltered = 0;
#ifndef __ANDROID__
        const char *tu = vkb_srv_env("VKBRIDGE_TEST_PV_DEPTH_UNFILTERED");
        if (tu && !strcmp(tu, "1")) unfiltered = 1;
#endif
        for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
            VkFormatProperties fp;
            memset(&fp, 0, sizeof(fp));
            t->real.vkGetPhysicalDeviceFormatProperties(t->physical, f[i], &fp);
            if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
                !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                unfiltered++;
        }
        on = unfiltered > 0;
    }
    if (!on) return;
    VKB_INFO("errata: pv_depth_nearest on device %u (VKBRIDGE_PV_DEPTH_NEAREST=1; Imagination driver, a D24/D32 depth format without linear filtering)", t->id);
    __atomic_store_n(&n_changed[t->id], 0, __ATOMIC_RELAXED);
    next_create[t->id] = t->dt.vkCreateSampler;
    t->dt.vkCreateSampler = t->real.vkCreateSampler = pvd_CreateSampler;
}

/* when an installed device goes: how many comparison samplers were made NEAREST (a line only where it was installed) */
void vkb_pvdepth_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !next_create[t->id]) return;
    next_create[t->id] = NULL;
    VKB_INFO("errata: pv_depth_nearest: device %u gone; %llu comparison sampler(s) made NEAREST", t->id,
             (unsigned long long)__atomic_load_n(&n_changed[t->id], __ATOMIC_RELAXED));
}
