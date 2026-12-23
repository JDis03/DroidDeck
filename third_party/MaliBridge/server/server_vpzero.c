/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * VKBRIDGE_TEST_VPINDEX_ZERO=1 (host builds only, a test imitation): the GitHub #72 driver picture on any driver. Mali-G615
 * MC6 r44p1 offers multiViewport and shaderOutputViewportIndex but draws every primitive in viewport 0 whatever the vertex
 * shader writes to ViewportIndex. Beneath the errata (so beneath every fix and emulation), each module whose code stores to
 * an Output variable decorated BuiltIn ViewportIndex is made with those stores storing 0 instead (OpConstantNull of the
 * variable's type). Stages given inline in a pipeline are left as they are (the bridge's layers above make modules of them).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { OP_CONSTANT_NULL = 46, BUILTIN_VIEWPORT_INDEX = 10 };

static PFN_vkCreateShaderModule vz_next;
static unsigned long vz_modules;

/* 1: rewritten into *out (malloc'd) */
static int zero_stores(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size)
{
    spv_mod m;
    if (spv_parse(&m, code, size)) {
        spv_free(&m);
        return 0;
    }
    int changed = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        spv_inst *d = &m.ins[i];
        if (d->op != SpvOpDecorate || d->n < 4 || d->w[1] != SpvDecorationBuiltIn || d->w[2] != BUILTIN_VIEWPORT_INDEX) continue;
        uint32_t var = d->w[0];
        int vi = spv_find_def(&m, var);
        if (vi < 0 || m.ins[vi].op != SpvOpVariable || m.ins[vi].n < 4 || m.ins[vi].w[2] != SpvStorageClassOutput) continue;
        int pi = spv_find_def(&m, m.ins[vi].w[0]);
        if (pi < 0 || m.ins[pi].op != SpvOpTypePointer) continue;
        uint32_t type = m.ins[pi].w[2], null = spv_new_id(&m);
        uint32_t at = spv_types_end(&m);
        spv_insert(&m, at, OP_CONSTANT_NULL, (uint32_t[]){type, null}, 2);
        if (at <= i) i++;
        for (uint32_t k = 0; k < m.count; k++)
            if (m.ins[k].op == SpvOpStore && m.ins[k].n >= 3 && m.ins[k].w[0] == var) m.ins[k].w[1] = null, changed = 1;
    }
    int r = 0;
    if (changed && !m.err && (*out_size = spv_write(&m, out))) r = 1;
    spv_free(&m);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL vz_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                            VkShaderModule *out)
{
    uint32_t *code = NULL;
    size_t size = 0;
    if (!ci->pCode || !zero_stores(ci->pCode, ci->codeSize, &code, &size)) return vz_next(d, ci, a, out);
    VkShaderModuleCreateInfo c = *ci;
    c.pCode = code, c.codeSize = size;
    if (!__atomic_fetch_add(&vz_modules, 1, __ATOMIC_RELAXED))
        VKB_WARN("test: VKBRIDGE_TEST_VPINDEX_ZERO: a module's ViewportIndex stores made to store 0 (the GitHub #72 driver imitated; "
                 "logged once)");
    VkResult r = vz_next(d, &c, a, out);
    free(code);
    return r;
}

void vkb_vpzero_imitate_init(vkb_srv_table *t)
{
#ifndef __ANDROID__
    const char *v = getenv("VKBRIDGE_TEST_VPINDEX_ZERO");
    if (!v || strcmp(v, "1") || !t->real.vkCreateShaderModule || t->real.vkCreateShaderModule == vz_CreateShaderModule) return;
    if (!vz_next) vz_next = t->real.vkCreateShaderModule;
    if (t->dt.vkCreateShaderModule == t->real.vkCreateShaderModule) t->dt.vkCreateShaderModule = vz_CreateShaderModule;
    t->real.vkCreateShaderModule = vz_CreateShaderModule;
#else
    (void)t;
#endif
}
