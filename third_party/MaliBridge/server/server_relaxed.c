/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * VKBRIDGE_STRIP_RELAXED=1 (off by default; W3 stacked TEST build lever e): every module reaches the driver without its
 * RelaxedPrecision decorations. vkd3d-proton turns DXIL min16 types into 32-bit math decorated RelaxedPrecision on our Mali
 * (minStorageBufferOffsetAlignment 64 > 16 rules out its native 16-bit path, RIVALFULL F3), and Arm's compiler may then run
 * that math in fp16; without the decoration it keeps fp32 (the precision the game's DXIL asked at least). A picture lever
 * (RE8's G925-only flicker, W3 flashes), measured for its fps cost before any default. Lines: on, and a device's totals at its end.
 * Our own code from the SPIR-V specification.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_relaxed.h"

#include <stdlib.h>
#include <string.h>

static PFN_vkCreateShaderModule next_csm[VKB_MAX_TABLES];
static uint64_t n_mod[VKB_MAX_TABLES], n_dec[VKB_MAX_TABLES];

static VKAPI_ATTR VkResult VKAPI_CALL rl_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *al, VkShaderModule *m)
{
    vkb_srv_table *t = vkb_srv_current_table();
    uint32_t id = t && t->id < VKB_MAX_TABLES && next_csm[t->id] ? t->id : 0;
    if (!next_csm[id])
        for (uint32_t i = 0; i < VKB_MAX_TABLES; i++)
            if (next_csm[i]) { id = i; break; }
    if (!next_csm[id]) return VK_ERROR_INITIALIZATION_FAILED;
    if (!ci || !ci->pCode || ci->codeSize < 20) return next_csm[id](d, ci, al, m);
    uint32_t *w = malloc(ci->codeSize);
    if (!w) return next_csm[id](d, ci, al, m);
    memcpy(w, ci->pCode, ci->codeSize);
    uint32_t dropped = 0;
    size_t words = vkb_relaxed_strip(w, ci->codeSize / 4, &dropped);
    VkResult r;
    if (dropped) {
        VkShaderModuleCreateInfo c = *ci;
        c.pCode = w;
        c.codeSize = words * 4;
        r = next_csm[id](d, &c, al, m);
        __atomic_add_fetch(&n_mod[id], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&n_dec[id], dropped, __ATOMIC_RELAXED);
    } else {
        r = next_csm[id](d, ci, al, m);
    }
    free(w);
    return r;
}

void vkb_relaxed_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !t->dt.vkCreateShaderModule) return;
    const char *v = vkb_srv_env("VKBRIDGE_STRIP_RELAXED");
    if (!v || strcmp(v, "1")) return;
    n_mod[t->id] = n_dec[t->id] = 0;
    next_csm[t->id] = t->dt.vkCreateShaderModule;
    t->dt.vkCreateShaderModule = t->real.vkCreateShaderModule = rl_CreateShaderModule;
    VKB_INFO("relaxed: device %u: RelaxedPrecision decorations dropped from every module (VKBRIDGE_STRIP_RELAXED=1)", t->id);
}

void vkb_relaxed_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !next_csm[t->id]) return;
    next_csm[t->id] = NULL;
    VKB_INFO("relaxed: device %u: %llu RelaxedPrecision decoration(s) dropped in %llu module(s)", t->id,
             (unsigned long long)n_dec[t->id], (unsigned long long)n_mod[t->id]);
}
