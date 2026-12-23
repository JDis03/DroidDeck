/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Diagnostic SPIR-V rewrites for splitting a costly pass (Witcher 3 fps, 11-22). Test switches of the hang layer
 * (server_hang.c), never on unless asked for: they change the picture.
 *   vkb_spv_tess_force_one: a tessellation control shader's TessLevelOuter / TessLevelInner stores become min(level, 1):
 *     every patch tessellated at level 1 (a patch the app culls with level 0 stays culled), so the fixed cost of Mali's
 * tessellation path is measured apart from the triangle amplification (The Witcher 3's terrain on a Mali-G925 tablet:
 *     9.6 ms a frame in one 3-draw pass, VKD3D_LIMIT_TESS_FACTORS 16 and 8 NULL).
 *   vkb_spv_trivial_fs: a fragment shader's entry point body becomes constant stores to its Location outputs
 *     (0.5 for float components, 0 for integer ones) and a return, so its draws keep their vertex, tessellation and
 *     tiler work and lose the fragment shading (the terrain's G-buffer shader). Shaders writing depth, the sample mask or
 *     stencil are left alone (the constant shader would change depth testing, not only shading).
 */
#include "spirv_diag.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { OpSelect = 169, OpCopyMemory = 63, OpPhi = 245 };
enum { BuiltInTessLevelOuter = 11, BuiltInTessLevelInner = 12, BuiltInFragDepth = 22, BuiltInSampleMask = 20, BuiltInFragStencilRef = 5014 };

static int builtin_of(const spv_mod *m, uint32_t id)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[0] == id && in->w[1] == SpvDecorationBuiltIn) return (int)in->w[2];
    }
    return -1;
}

/* The pointee type of a pointer-typed id (a variable or an access chain), or 0. */
static uint32_t pointee(const spv_mod *m, uint32_t ptr)
{
    int d = spv_find_def(m, ptr);
    if (d < 0 || m->ins[d].n < 3) return 0;
    int t = spv_find_def(m, m->ins[d].w[0]);
    if (t < 0 || m->ins[t].op != SpvOpTypePointer || m->ins[t].n < 4) return 0;
    return m->ins[t].w[2];
}

int vkb_spv_tess_force_one(const uint32_t *code, size_t bytes, uint32_t **out, size_t *out_bytes, int *stores)
{
    spv_mod m;
    *out = NULL;
    *stores = 0;
    if (spv_parse(&m, code, bytes)) return -1;
    if (spv_execution_model(&m) != SpvExecutionModelTessellationControl) {
        spv_free(&m);
        return 0;
    }
    uint32_t bound = m.header[3];
    uint8_t *lvl = calloc(bound + 1, 1); /* ids pointing into a tess level variable */
    if (!lvl) {
        spv_free(&m);
        return -1;
    }
    int nvars = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpVariable && in->n >= 4 && in->w[2] == SpvStorageClassOutput) {
            int b = builtin_of(&m, in->w[1]);
            if (b == BuiltInTessLevelOuter || b == BuiltInTessLevelInner) lvl[in->w[1]] = 1, nvars++;
        }
    }
    if (!nvars) {
        free(lvl);
        spv_free(&m);
        return 0;
    }
    /* access chains into them (in order: a chain's base is defined before it) */
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 4 && in->w[2] <= bound && lvl[in->w[2]] &&
            in->w[1] <= bound)
            lvl[in->w[1]] = 1;
    }
    uint32_t tf = spv_type_float(&m, 32), tb = spv_type_bool(&m), one = spv_const_f32(&m, 1.0f);
    int bad = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        spv_inst *in = &m.ins[i];
        if (in->op == OpCopyMemory && in->n >= 3 && in->w[0] <= bound && lvl[in->w[0]]) bad++;
        if (in->op != SpvOpStore || in->n < 3 || in->w[0] > bound || !lvl[in->w[0]]) continue;
        uint32_t ptr = in->w[0], obj = in->w[1], ty = pointee(&m, ptr);
        if (ty == tf) {
            uint32_t lt = spv_new_id(&m), sel = spv_new_id(&m);
            uint32_t o1[4] = {tb, lt, obj, one}, o2[5] = {tf, sel, lt, obj, one};
            spv_insert(&m, i, SpvOpFOrdLessThan, o1, 4);
            spv_insert(&m, i + 1, OpSelect, o2, 5);
            i += 2;
            m.ins[i].w[1] = sel;
            (*stores)++;
            continue;
        }
        int td = ty ? spv_find_def(&m, ty) : -1;
        uint32_t len = td >= 0 && m.ins[td].op == SpvOpTypeArray && m.ins[td].w[1] == tf ? spv_array_length(&m, ty) : 0;
        if (!len || len > 8) {
            bad++;
            continue;
        }
        uint32_t parts[8], at = i;
        for (uint32_t k = 0; k < len; k++) {
            uint32_t ex = spv_new_id(&m), lt = spv_new_id(&m), sel = spv_new_id(&m);
            uint32_t o0[4] = {tf, ex, obj, k}, o1[4] = {tb, lt, ex, one}, o2[5] = {tf, sel, lt, ex, one};
            spv_insert(&m, at++, SpvOpCompositeExtract, o0, 4);
            spv_insert(&m, at++, SpvOpFOrdLessThan, o1, 4);
            spv_insert(&m, at++, OpSelect, o2, 5);
            parts[k] = sel;
        }
        uint32_t cc = spv_new_id(&m), oc[2 + 8] = {ty, cc};
        memcpy(oc + 2, parts, len * 4);
        spv_insert(&m, at++, SpvOpCompositeConstruct, oc, (uint16_t)(2 + len));
        i = at;
        m.ins[i].w[1] = cc;
        (*stores)++;
    }
    free(lvl);
    if (!*stores) {
        spv_free(&m);
        return bad ? -2 : 0;
    }
    *out_bytes = spv_write(&m, out);
    spv_free(&m);
    return *out_bytes ? 1 : -1;
}

int vkb_spv_trivial_fs(const uint32_t *code, size_t bytes, uint32_t **out, size_t *out_bytes, int *outputs)
{
    spv_mod m;
    *out = NULL;
    *outputs = 0;
    if (spv_parse(&m, code, bytes)) return -1;
    int ep = spv_find_op(&m, SpvOpEntryPoint, 0);
    if (ep < 0 || spv_execution_model(&m) != SpvExecutionModelFragment || m.ins[ep].n < 3) {
        spv_free(&m);
        return 0;
    }
    uint32_t entry = m.ins[ep].w[1];
    /* outputs: Location ones get constants; depth / sample mask / stencil: not rewritten */
    uint32_t outv[16], outt[16];
    int nout = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op != SpvOpVariable || in->n < 4 || in->w[2] != SpvStorageClassOutput) continue;
        int b = builtin_of(&m, in->w[1]);
        if (b == BuiltInFragDepth || b == BuiltInSampleMask || b == BuiltInFragStencilRef) {
            spv_free(&m);
            return -2;
        }
        if (spv_get_decoration(&m, in->w[1], SpvDecorationLocation) < 0 || nout >= 16) continue;
        outv[nout] = in->w[1];
        outt[nout++] = pointee(&m, in->w[1]);
    }
    /* constants of each output's type: float / int scalars and vectors */
    uint32_t outc[16];
    int nconst = 0;
    for (int k = 0; k < nout; k++) {
        outc[k] = 0;
        int td = outt[k] ? spv_find_def(&m, outt[k]) : -1;
        if (td < 0) continue;
        uint32_t comp = outt[k], n = 1;
        if (m.ins[td].op == SpvOpTypeVector) comp = m.ins[td].w[1], n = m.ins[td].w[2];
        int cd = spv_find_def(&m, comp);
        if (cd < 0 || (m.ins[cd].op != SpvOpTypeFloat && m.ins[cd].op != SpvOpTypeInt) || m.ins[cd].w[1] != 32 || n > 4) continue;
        uint32_t c;
        if (m.ins[cd].op == SpvOpTypeFloat) c = spv_const_f32(&m, 0.5f);
        else {
            uint32_t ops[3] = {comp, spv_new_id(&m), 0};
            spv_insert(&m, spv_types_end(&m), SpvOpConstant, ops, 3);
            c = ops[1];
        }
        if (n > 1) {
            uint32_t ops[6] = {outt[k], spv_new_id(&m), c, c, c, c};
            spv_insert(&m, spv_types_end(&m), SpvOpConstantComposite, ops, (uint16_t)(2 + n));
            c = ops[1];
        }
        outc[k] = c;
        nconst++;
    }
    /* the entry function: keep its label and variables, drop the rest of its body */
    int fn = -1;
    for (uint32_t i = 0; i < m.count; i++)
        if (m.ins[i].op == SpvOpFunction && m.ins[i].n >= 3 && m.ins[i].w[1] == entry) {
            fn = (int)i;
            break;
        }
    if (fn < 0 || (uint32_t)fn + 1 >= m.count || m.ins[fn + 1].op != SpvOpLabel) {
        spv_free(&m);
        return -1;
    }
    uint32_t body = (uint32_t)fn + 2;
    while (body < m.count && (m.ins[body].op == SpvOpVariable || m.ins[body].op == SpvOpLine || m.ins[body].op == SpvOpNoLine)) body++;
    uint32_t end = body;
    while (end < m.count && m.ins[end].op != SpvOpFunctionEnd) end++;
    if (end >= m.count) {
        spv_free(&m);
        return -1;
    }
    uint32_t bound = m.header[3];
    uint8_t *gone = calloc(bound + 1, 1);
    if (!gone) {
        spv_free(&m);
        return -1;
    }
    for (uint32_t i = end; i-- > body;) {
        uint32_t id = spv_result_id(&m.ins[i]);
        if (id && id <= bound) gone[id] = 1;
        spv_remove(&m, i);
    }
    uint32_t at = body;
    for (int k = 0; k < nout; k++)
        if (outc[k]) {
            uint32_t ops[2] = {outv[k], outc[k]};
            spv_insert(&m, at++, SpvOpStore, ops, 2);
            (*outputs)++;
        }
    spv_insert(&m, at, SpvOpReturn, NULL, 0);
    /* names and decorations of the removed ids */
    for (uint32_t i = spv_annotations_end(&m); i-- > 0;) {
        const spv_inst *in = &m.ins[i];
        if ((in->op == SpvOpName || in->op == SpvOpDecorate || in->op == SpvOpDecorateId || in->op == SpvOpDecorateString) && in->n >= 2 &&
            in->w[0] <= bound && gone[in->w[0]])
            spv_remove(&m, i);
    }
    free(gone);
    (void)nconst;
    *out_bytes = spv_write(&m, out);
    spv_free(&m);
    return *out_bytes ? 1 : -1;
}
