/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Per-call tracking with a reader on some devices only. The server keeps a few shadows while an
 * app's commands and descriptor calls go by: the command-state tracker of the emulations
 * (server_emu_cmdstate.c) and the null-descriptor layer's map of which layout each descriptor set
 * has (server_nulldesc.c). Each exists for one reader:
 *
 *   cmdstate records   the BC decoder (BCN), the vertex attribute divisor, the polygon mode
 *                      emulation (FILL_MODE), the dynamic rendering emulation (DYN_RENDER), the depth
 *                      clamp emulation (DEPTH_CLAMP), emulated push descriptors (PUSH_DESC)
 *   cmdstate compute   the BC decoder alone (vkb_emu_restore_compute): puts the app's compute
 *                      pipeline, sets and push constants back after a decode dispatch; and only
 *                      once the first BC image exists (server_emu_cmdstate.c: armed there)
 *   cmdstate gfx       the divisor emulation alone
 *   nulldesc hints     a null write by an app that enabled nullDescriptor (the shape of the
 *                      binding a stand-in must have)
 *
 * Which of them have a reader is known once per device, at vkCreateDevice, from the emulation flags
 * and the app's enabled features. A device without a reader does not install the tracking at all:
 * none of its work is done per call. The readers call vkb_percall_read_off when they find their
 * shadow off, which would mean the audit above missed a reader: it is counted and logged, and with
 * VKBRIDGE_PERCALL_STRICT=1 (host tests) the server aborts.
 *
 * VKBRIDGE_PERCALL_GATING (env or <cache dir>/env, read at each vkCreateDevice): 1 gates them;
 * unset or 0 (the default until a device run has shown the gate loses nothing) keeps every shadow,
 * as before this file existed. One log line per device says what is on and what is off.
 */
#define _GNU_SOURCE
#include "server_percall.h"
#include "server_emu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DECIDED (1u << 31) /* a device that was never decided keeps everything */
static uint32_t masks[VKB_MAX_TABLES];
static uint8_t gated[VKB_MAX_TABLES];
static uint64_t violations;
static uint64_t per_id[PC_COUNT];

static const char *const id_name[PC_COUNT] = {"cmdstate-records", "cmdstate-compute", "cmdstate-gfx", "nulldesc-hints"};

static int env_on(const char *name, int dflt)
{
    const char *v = vkb_srv_env(name);
    if (!v || !*v) return dflt;
    return strcmp(v, "0") != 0;
}

int vkb_percall_app_null_descriptor(const void *pnext)
{
    for (const VkBaseInStructure *b = pnext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT)
            return ((const VkPhysicalDeviceRobustness2FeaturesEXT *)b)->nullDescriptor != 0;
    return 0;
}

void vkb_percall_device_init(vkb_srv_table *t, uint32_t emu, int app_null)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    uint32_t all = (1u << PC_COUNT) - 1, m = all;
    int gate = env_on("VKBRIDGE_PERCALL_GATING", 0);
    if (gate) {
        m = 0;
        const uint32_t records = VKB_EMU_BCN | VKB_EMU_DIVISOR | VKB_EMU_FILL_MODE | VKB_EMU_DYN_RENDER | VKB_EMU_DEPTH_CLAMP | VKB_EMU_PUSH_DESC;
        if (emu & records) m |= 1u << PC_CB_RECORDS;
        if (emu & VKB_EMU_BCN) m |= 1u << PC_CB_COMPUTE;
        if (emu & VKB_EMU_DIVISOR) m |= 1u << PC_CB_GFX;
        if (app_null && (emu & VKB_EMU_ROBUSTNESS2)) m |= 1u << PC_NULLDESC_HINTS; /* the layer exists only where robustness2 is emulated */
    }
    gated[t->id] = (uint8_t)gate;
    __atomic_store_n(&masks[t->id], m | DECIDED, __ATOMIC_RELEASE);
    char on[160] = "", off[160] = "";
    for (int i = 0; i < PC_COUNT; i++) {
        char *dst = m >> i & 1 ? on : off;
        size_t n = strlen(dst);
        snprintf(dst + n, 160 - n, "%s%s", n ? "," : "", id_name[i]);
    }
    VKB_INFO("device %u: per-call tracking%s: on [%s]; no reader, not kept [%s] (emulation 0x%x, app nullDescriptor %d)", t->id,
             gate ? "" : " (VKBRIDGE_PERCALL_GATING off: all kept)", on, off, emu, app_null);
}

void vkb_percall_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    __atomic_store_n(&masks[t->id], 0, __ATOMIC_RELEASE);
}

int vkb_percall_need(const vkb_srv_table *t, int id)
{
    if (!t || t->id >= VKB_MAX_TABLES) return 1;
    uint32_t m = __atomic_load_n(&masks[t->id], __ATOMIC_ACQUIRE);
    return !(m & DECIDED) || (m >> id & 1);
}

int vkb_percall_gating_on(const vkb_srv_table *t)
{
    return t && t->id < VKB_MAX_TABLES && (__atomic_load_n(&masks[t->id], __ATOMIC_ACQUIRE) & DECIDED) && gated[t->id];
}

void vkb_percall_read_off(const vkb_srv_table *t, int id, const char *where)
{
    uint64_t k = __atomic_add_fetch(&violations, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&per_id[id], 1, __ATOMIC_RELAXED);
    if (k <= 5)
        VKB_WARN("per-call tracking: %s read at %s on device %u while not kept (VKBRIDGE_PERCALL_GATING=0 keeps it; %llu so far)", id_name[id],
                 where, t ? t->id : 0, (unsigned long long)k);
    if (env_on("VKBRIDGE_PERCALL_STRICT", 0)) {
        VKB_ERR("per-call tracking: %s read at %s while not kept (VKBRIDGE_PERCALL_STRICT=1): aborting", id_name[id], where);
        abort();
    }
}

uint64_t vkb_percall_violations(void)
{
    return __atomic_load_n(&violations, __ATOMIC_RELAXED);
}
