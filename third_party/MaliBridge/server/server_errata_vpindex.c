/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * vs_vpindex (MK-50, issue #72): Mali-G615 MC6 with driver r44p1 ignores a ViewportIndex written by the vertex shader
 * (gl_ViewportIndex / SPIR-V BuiltIn ViewportIndex): every primitive lands in viewport 0 while the driver reports
 * multiViewport, 16 viewports and shaderOutputViewportIndex (Blender EEVEE's shadows: all cascades in one quadrant).
 *
 * The fix is what the clients are shown: Vulkan 1.2's shaderOutputViewportIndex off, so apps take their path without it
 * (DXVK: D3D11 VPAndRTArrayIndexFromAnyShaderFeedingRasterizer off, d3d11_features.cpp; Blender: its fallback), and an app
 * that enables it anyway has it taken off its vkCreateDevice (logged). multiViewport, maxViewports and shaderOutputLayer
 * stay: several viewports set from the API work on that driver, the layer output is not the bug, and DXVK REQUIRES
 * multiViewport (dxvk_device_info.cpp: ENABLE_FEATURE(core.features, multiViewport, true)) - hiding it, as a quick fix
 * might, would refuse every D3D11 device on those phones. VKBRIDGE_VPINDEX_HIDE=all also hides multiViewport (and
 * maxViewports 1) for a non-DXVK app that needs it so; =index (the default) the index alone.
 *
 * When (server_errata.c): the reported driver by its range (r44p1, a deviceName with "G615"), both modes; and on ANY driver
 * where the startup probe viewport_flip drew both instances of its two-viewport draw (instance i -> ViewportIndex i, from
 * the vertex shader) in viewport 0 (VKB_PROBE_FLAG_MK_VPINDEX): the behaviour itself, not a name list, decides from the
 * first probe run on. VKBRIDGE_ERRATA=+/-vs_vpindex forces it. The extension VK_EXT_shader_viewport_index_layer stays
 * offered (it also carries the layer output DXVK 1.x takes from it); a 1.x DXVK on that driver can still emit the index.
 */
#define _GNU_SOURCE
#include "server_errata.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* what each wrapper calls next: every instance table starts from the driver's entry points (the same for all), so one each
 * (as server_emu.c's depthClamp wrappers keep theirs) */
static PFN_vkGetPhysicalDeviceFeatures2 prev_f2;
static PFN_vkGetPhysicalDeviceFeatures prev_f1;
static PFN_vkGetPhysicalDeviceProperties2 prev_p2;
static PFN_vkGetPhysicalDeviceProperties prev_p1;

static int hide_all(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_VPINDEX_HIDE");
    return v && !strcmp(v, "all");
}

static int hidden(vkb_srv_table *t, VkPhysicalDevice pd)
{
    char why[320];
    if (!vkb_errata_vpindex_hidden(t, pd, why, sizeof(why))) return 0;
    vkb_errata_info_once("errata: vs_vpindex: shaderOutputViewportIndex hidden from clients%s (%s) - MK-50",
                         hide_all() ? ", multiViewport too (VKBRIDGE_VPINDEX_HIDE=all)" : "; multiViewport kept (DXVK requires it)", why);
    return 1;
}

/* takes the index (and with =all multiViewport) off a features chain; returns how many were on; what gets their names */
static int features_off(VkPhysicalDeviceFeatures *core, void *chain, char *what, size_t cap)
{
    int n = 0;
    if (core && hide_all() && core->multiViewport) {
        core->multiViewport = VK_FALSE;
        n++;
        if (what) snprintf(what + strlen(what), cap - strlen(what), "%smultiViewport", what[0] ? ", " : "");
    }
    for (VkBaseOutStructure *b = chain; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            VkPhysicalDeviceVulkan12Features *s = (void *)b;
            if (s->shaderOutputViewportIndex) {
                s->shaderOutputViewportIndex = VK_FALSE;
                n++;
                if (what) snprintf(what + strlen(what), cap - strlen(what), "%sshaderOutputViewportIndex", what[0] ? ", " : "");
            }
        }
    return n;
}

static VKAPI_ATTR void VKAPI_CALL vp_GetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *f)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (!prev_f2) return;
    prev_f2(pd, f);
    if (t && hidden(t, pd)) features_off(&f->features, f->pNext, NULL, 0);
}

static VKAPI_ATTR void VKAPI_CALL vp_GetPhysicalDeviceFeatures(VkPhysicalDevice pd, VkPhysicalDeviceFeatures *f)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (!prev_f1) return;
    prev_f1(pd, f);
    if (t && hide_all() && hidden(t, pd)) f->multiViewport = VK_FALSE;
}

static VKAPI_ATTR void VKAPI_CALL vp_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (!prev_p2) return;
    prev_p2(pd, p);
    if (t && hide_all() && hidden(t, pd)) p->properties.limits.maxViewports = 1;
}

static VKAPI_ATTR void VKAPI_CALL vp_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (!prev_p1) return;
    prev_p1(pd, p);
    if (t && hide_all() && hidden(t, pd)) p->limits.maxViewports = 1;
}

void vkb_errata_vpindex_instance_install(vkb_srv_table *t)
{
    if (!t) return;
/* written out, not by a macro, so codegen/gen_server_hook_list.py sees each hook */
    if (t->dt.vkGetPhysicalDeviceFeatures2 && t->dt.vkGetPhysicalDeviceFeatures2 != vp_GetPhysicalDeviceFeatures2) {
        prev_f2 = t->dt.vkGetPhysicalDeviceFeatures2;
        t->dt.vkGetPhysicalDeviceFeatures2 = vp_GetPhysicalDeviceFeatures2;
    }
    if (t->dt.vkGetPhysicalDeviceFeatures && t->dt.vkGetPhysicalDeviceFeatures != vp_GetPhysicalDeviceFeatures) {
        prev_f1 = t->dt.vkGetPhysicalDeviceFeatures;
        t->dt.vkGetPhysicalDeviceFeatures = vp_GetPhysicalDeviceFeatures;
    }
    if (t->dt.vkGetPhysicalDeviceProperties2 && t->dt.vkGetPhysicalDeviceProperties2 != vp_GetPhysicalDeviceProperties2) {
        prev_p2 = t->dt.vkGetPhysicalDeviceProperties2;
        t->dt.vkGetPhysicalDeviceProperties2 = vp_GetPhysicalDeviceProperties2;
    }
    if (t->dt.vkGetPhysicalDeviceProperties && t->dt.vkGetPhysicalDeviceProperties != vp_GetPhysicalDeviceProperties) {
        prev_p1 = t->dt.vkGetPhysicalDeviceProperties;
        t->dt.vkGetPhysicalDeviceProperties = vp_GetPhysicalDeviceProperties;
    }
}

void vkb_errata_vpindex_device_create_info(vkb_srv_table *inst, VkPhysicalDevice pd, VkDeviceCreateInfo *ci)
{
    char why[320];
    if (!vkb_errata_vpindex_hidden(inst, pd, why, sizeof(why))) return;
    char what[120] = "";
    VkPhysicalDeviceFeatures *core = (VkPhysicalDeviceFeatures *)ci->pEnabledFeatures;
    for (VkBaseOutStructure *b = (void *)ci->pNext; b && !core; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) core = &((VkPhysicalDeviceFeatures2 *)b)->features;
    /* the chain and the features live in the request's arena: ours to change */
    if (features_off(core, (void *)ci->pNext, what, sizeof(what)))
        VKB_INFO("errata: vs_vpindex: the app enabled %s anyway; taken off its device (%s) - MK-50", what, why);
}

void vkb_errata_vpindex_install(vkb_srv_table *t, vkb_errata_dev *e)
{
    (void)t;
    if (e->on >> VKB_ERRATUM_VP_REPLAY & 1) {
        vkb_errata_info_once("errata: vs_vpindex: shaderOutputViewportIndex stays offered: vp_replay (MK-51) draws each viewport");
        return;
    }
    vkb_errata_info_once("errata: vs_vpindex: shaderOutputViewportIndex not offered to this device's clients and taken off its "
                         "creation; apps draw each viewport their own way");
}

void vkb_errata_vpreplay_install(vkb_srv_table *t, vkb_errata_dev *e)
{
    (void)t, (void)e;
    vkb_errata_info_once("errata: vp_replay: draws of a vertex shader's ViewportIndex with several viewports replayed once per viewport "
                         "(server_vpreplay.c)");
}
