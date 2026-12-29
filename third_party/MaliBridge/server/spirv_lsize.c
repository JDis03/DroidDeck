/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The workgroup size of a compute module rewritten (see spirv_lsize.h).
 *     before:  OpExecutionMode %main LocalSize 8 8 1
 *              %gl_WorkGroupSize = OpConstantComposite %v3uint %uint_8 %uint_8 %uint_1   (BuiltIn WorkgroupSize)
 *     after:   OpExecutionMode %main LocalSize 16 8 1
 *              %gl_WorkGroupSize = OpConstantComposite %v3uint %uint_16 %uint_8 %uint_1  (moved after %uint_16 if that is new)
 */
#include "spirv_lsize.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { MODE_LOCAL_SIZE = 17, MODE_LOCAL_SIZE_ID = 38, BUILTIN_WORKGROUP_SIZE = 25, OP_SPEC_CONSTANT_COMPOSITE = 51 };

int vkb_spv_local_size(const uint32_t *code, size_t size, uint32_t x, uint32_t y, uint32_t z, uint32_t **out, size_t *out_size,
                       const char **why)
{
    const char *nowhy;
    if (!why) why = &nowhy;
    *why = NULL;
    *out = NULL;
    *out_size = 0;
    if (size < 20 || (size & 3) || code[0] != 0x07230203u) {
        *why = "not a SPIR-V module";
        return -1;
    }
    spv_mod m;
    if (spv_parse(&m, code, size) || m.err) {
        spv_free(&m);
        *why = "cannot parse";
        return -1;
    }
    int eps = 0, ls = -1;
    uint32_t entry = 0, wgs = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpEntryPoint && in->n >= 3) {
            eps++;
            if (in->w[0] == SpvExecutionModelGLCompute) entry = in->w[1];
        } else if ((in->op == SpvOpExecutionMode || in->op == SpvOpExecutionModeId) && in->n >= 3 &&
                   (in->w[1] == MODE_LOCAL_SIZE || in->w[1] == MODE_LOCAL_SIZE_ID)) {
            if (in->op == SpvOpExecutionModeId || in->w[1] == MODE_LOCAL_SIZE_ID) {
                spv_free(&m);
                *why = "the workgroup size by LocalSizeId";
                return -1;
            }
            ls = (int)i;
        } else if (in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn && in->w[2] == BUILTIN_WORKGROUP_SIZE) {
            wgs = in->w[0];
        }
    }
    if (eps != 1 || !entry || ls < 0 || m.ins[ls].n != 6 || m.ins[ls].w[0] != entry) {
        spv_free(&m);
        *why = eps != 1 ? "not one entry point" : !entry ? "no GLCompute entry point" : "no LocalSize";
        return -1;
    }
    int cd = wgs ? spv_find_def(&m, wgs) : -1;
    if (wgs && (cd < 0 || m.ins[cd].op != SpvOpConstantComposite || m.ins[cd].n != 6)) {
        spv_free(&m);
        *why = cd >= 0 && m.ins[cd].op == OP_SPEC_CONSTANT_COMPOSITE ? "the workgroup size from specialization constants"
                                                                     : "a WorkgroupSize that is not a plain constant";
        return -1;
    }
    const uint32_t want[3] = {x, y, z};
    int same = m.ins[ls].w[2] == x && m.ins[ls].w[3] == y && m.ins[ls].w[4] == z;
    if (same && cd >= 0) {
        for (int k = 0; k < 3; k++) {
            int c = spv_find_def(&m, m.ins[cd].w[2 + k]);
            same = same && c >= 0 && m.ins[c].op == SpvOpConstant && m.ins[c].n == 4 && m.ins[c].w[2] == want[k];
        }
    }
    if (same) {
        spv_free(&m);
        return 0;
    }
    m.ins[ls].w[2] = x, m.ins[ls].w[3] = y, m.ins[ls].w[4] = z;
    if (cd >= 0) {
        /* the composite's constituents: u32 constants of the new size, found or added (added ones go at the end of the
         * globals, so the composite moves there too: a constant is defined before its use) */
        uint32_t ops[5];
        memcpy(ops, m.ins[cd].w, sizeof(ops));
        uint32_t before = m.header[3];
        for (int k = 0; k < 3; k++) ops[2 + k] = spv_const_u32(&m, want[k]);
        if (m.header[3] != before) {
            cd = spv_find_def(&m, wgs);
            if (cd >= 0) spv_remove(&m, (uint32_t)cd);
            spv_insert(&m, spv_types_end(&m), SpvOpConstantComposite, ops, 5);
        } else {
            memcpy(m.ins[cd].w, ops, sizeof(ops));
        }
    }
    if (m.err) {
        spv_free(&m);
        *why = "edit failed";
        return -1;
    }
    *out_size = spv_write(&m, out);
    spv_free(&m);
    if (!*out_size) {
        *why = "write failed";
        return -1;
    }
    return 1;
}
