/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * layer8's shader edits (server_layer8.c): one 8-layer part of a layered rendering, by a constant base B.
 *   - the last stage before the rasterizer (vertex, tessellation evaluation, geometry) that writes Layer: before each OpReturn of its
 *     entry point (geometry: before each OpEmitVertex / OpEmitStreamVertex) Layer L becomes L - B, and a primitive whose L is not in
 *     B..B+7 is moved out of the clip volume (Position = (2, 2, 2, 1) for its vertices: every vertex of a layered primitive carries one
 *     layer, so all of them leave and the primitive is clipped away);
 *   - a fragment shader that reads Layer: every load of it gets B added back, so it sees the layer the app's draw chose.
 * Layer must be a plain 32-bit integer variable (not a block member); Position a variable or a block member. Anything else: refused.
 * Our own code from the SPIR-V specification.
 */
#include "spirv_layer8.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { OpBitcast = 124, OpSelect = 169, OpUGreaterThanEqual = 174, OpEmitVertex = 218, OpEmitStreamVertex = 220, OpReturnValue = 254 };
enum { BuiltInLayer = 9 };

static int var_storage(const spv_mod *m, uint32_t var, uint32_t *ptype)
{
    int i = spv_find_def(m, var);
    if (i < 0 || m->ins[i].op != SpvOpVariable) return -1;
    *ptype = m->ins[i].w[0];
    return (int)m->ins[i].w[2];
}

static uint32_t pointee(const spv_mod *m, uint32_t ptr_type)
{
    int i = spv_find_def(m, ptr_type);
    return i >= 0 && m->ins[i].op == SpvOpTypePointer ? m->ins[i].w[2] : 0;
}

/* the Layer variable (plain), 0 if none; -1 if Layer is a block member (refused) */
static int64_t layer_var(const spv_mod *m)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn && in->w[2] == BuiltInLayer) return in->w[0];
        if (in->op == SpvOpMemberDecorate && in->n >= 5 && in->w[2] == SpvDecorationBuiltIn && in->w[3] == BuiltInLayer) return -1;
    }
    return 0;
}

int vkb_spirv_layer8_kind(const uint32_t *code, size_t bytes)
{
    spv_mod m;
    if (spv_parse(&m, code, bytes)) return 0;
    int k = 0;
    int model = spv_execution_model(&m);
    int64_t lv = layer_var(&m);
    if (lv > 0) {
        uint32_t pt;
        int sc = var_storage(&m, (uint32_t)lv, &pt);
        if (sc == SpvStorageClassOutput && (model == SpvExecutionModelVertex || model == SpvExecutionModelTessellationEvaluation ||
                                            model == SpvExecutionModelGeometry))
            k = VKB_L8_WRITES;
        else if (sc == SpvStorageClassInput && model == SpvExecutionModelFragment)
            k = VKB_L8_READS;
    } else if (lv < 0 && model != SpvExecutionModelFragment)
        k = VKB_L8_REFUSED;
    spv_free(&m);
    return k;
}

/* the Position output: *var (a plain variable) or *var + *member (a block member) */
static int position(const spv_mod *m, uint32_t *var, int64_t *member)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn && in->w[2] == SpvBuiltInPosition) {
            uint32_t pt;
            if (var_storage(m, in->w[0], &pt) == SpvStorageClassOutput) {
                *var = in->w[0], *member = -1;
                return 1;
            }
        }
    }
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op != SpvOpMemberDecorate || in->n < 5 || in->w[2] != SpvDecorationBuiltIn || in->w[3] != SpvBuiltInPosition) continue;
        uint32_t st = in->w[0];
        for (uint32_t j = 0; j < m->count; j++) {
            const spv_inst *v = &m->ins[j];
            if (v->op != SpvOpVariable || v->w[2] != SpvStorageClassOutput) continue;
            if (pointee(m, v->w[0]) == st) {
                *var = v->w[1], *member = in->w[1];
                return 1;
            }
        }
    }
    return 0;
}

static uint32_t ins(spv_mod *m, uint32_t *at, uint16_t op, const uint32_t *ops, uint16_t n)
{
    spv_insert(m, *at, op, ops, n);
    (*at)++;
    return 0;
}

uint32_t *vkb_spirv_layer8(const uint32_t *code, size_t bytes, uint32_t base, size_t *out_bytes, const char **why)
{
    static const char *dummy;
    if (!why) why = &dummy;
    *why = NULL;
    spv_mod m;
    if (spv_parse(&m, code, bytes)) {
        *why = "the module does not parse";
        return NULL;
    }
    uint32_t *out = NULL;
    int model = spv_execution_model(&m);
    int64_t lv = layer_var(&m);
    uint32_t lptr_t = 0, lt = 0;
    int sc = lv > 0 ? var_storage(&m, (uint32_t)lv, &lptr_t) : -1;
    if (lv <= 0) {
        *why = lv < 0 ? "Layer is a block member" : "no Layer";
        goto done;
    }
    lt = pointee(&m, lptr_t);
    {
        int ti = spv_find_def(&m, lt);
        if (ti < 0 || m.ins[ti].op != SpvOpTypeInt || m.ins[ti].w[1] != 32) {
            *why = "Layer is not a 32-bit integer";
            goto done;
        }
    }
    uint32_t tu = spv_type_int(&m, 32, 0);
    uint32_t cbase = spv_const_u32(&m, base);
    int same = lt == tu;
    if (sc == SpvStorageClassInput && model == SpvExecutionModelFragment) {
        /* every OpLoad of Layer: the load renamed, B added under the old id */
        for (uint32_t i = 0; i < m.count; i++) {
            spv_inst *in = &m.ins[i];
            if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->w[2] == (uint32_t)lv) {
                *why = "Layer is reached through an access chain";
                goto done;
            }
            if (in->op != SpvOpLoad || in->w[2] != (uint32_t)lv) continue;
            uint32_t old = in->w[1], raw = spv_new_id(&m);
            in->w[1] = raw;
            uint32_t at = i + 1;
            if (same) {
                uint32_t a[] = {tu, old, raw, cbase};
                ins(&m, &at, SpvOpIAdd, a, 4);
            } else {
                uint32_t u = spv_new_id(&m), s = spv_new_id(&m);
                uint32_t a[] = {tu, u, raw}, b[] = {tu, s, u, cbase}, c[] = {lt, old, s};
                ins(&m, &at, OpBitcast, a, 3);
                ins(&m, &at, SpvOpIAdd, b, 4);
                ins(&m, &at, OpBitcast, c, 3);
            }
            i = at - 1;
        }
    } else if (sc == SpvStorageClassOutput && (model == SpvExecutionModelVertex || model == SpvExecutionModelTessellationEvaluation ||
                                               model == SpvExecutionModelGeometry)) {
        uint32_t pvar = 0;
        int64_t pmem = -1;
        if (!position(&m, &pvar, &pmem)) {
            *why = "no Position output";
            goto done;
        }
        uint32_t tb = spv_type_bool(&m), tf = spv_type_float(&m, 32), tv4 = spv_type_vector(&m, tf, 4), tb4 = spv_type_vector(&m, tb, 4);
        uint32_t pv4 = pmem >= 0 ? spv_type_pointer(&m, SpvStorageClassOutput, tv4) : 0;
        uint32_t cidx = pmem >= 0 ? spv_const_u32(&m, (uint32_t)pmem) : 0;
        uint32_t c8 = spv_const_u32(&m, 8), c0 = spv_const_u32(&m, 0), f2 = spv_const_f32(&m, 2.0f), f1 = spv_const_f32(&m, 1.0f);
        uint32_t far = spv_new_id(&m);
        {
            uint32_t at = spv_types_end(&m);
            uint32_t a[] = {tv4, far, f2, f2, f2, f1};
            spv_insert(&m, at, SpvOpConstantComposite, a, 6);
        }
        /* the entry point's function (vertex / tessellation evaluation: its returns) */
        uint32_t entry = 0;
        for (uint32_t i = 0; i < m.count; i++)
            if (m.ins[i].op == SpvOpEntryPoint) {
                entry = m.ins[i].w[1];
                break;
            }
        int geom = model == SpvExecutionModelGeometry, in_entry = 0, sites = 0;
        for (uint32_t i = 0; i < m.count; i++) {
            spv_inst *in = &m.ins[i];
            if (in->op == SpvOpFunction) in_entry = in->w[1] == entry;
            if (in->op == SpvOpFunctionEnd) in_entry = 0;
            int site = geom ? (in->op == OpEmitVertex || in->op == OpEmitStreamVertex) : (in_entry && in->op == SpvOpReturn);
            if (!geom && in_entry && in->op == OpReturnValue) {
                *why = "the entry point returns a value";
                goto done;
            }
            if (!site) continue;
            uint32_t at = i;
            uint32_t l = spv_new_id(&m), lu = same ? l : spv_new_id(&m), d = spv_new_id(&m), o = spv_new_id(&m), s = spv_new_id(&m);
            uint32_t si = same ? s : spv_new_id(&m), pp = pmem >= 0 ? spv_new_id(&m) : pvar, p = spv_new_id(&m), ob = spv_new_id(&m),
                     ps = spv_new_id(&m);
            uint32_t a1[] = {lt, l, (uint32_t)lv};
            ins(&m, &at, SpvOpLoad, a1, 3);
            if (!same) {
                uint32_t a[] = {tu, lu, l};
                ins(&m, &at, OpBitcast, a, 3);
            }
            uint32_t a2[] = {tu, d, lu, cbase}, a3[] = {tb, o, d, c8}, a4[] = {tu, s, o, c0, d};
            ins(&m, &at, SpvOpISub, a2, 4);
            ins(&m, &at, OpUGreaterThanEqual, a3, 4);
            ins(&m, &at, OpSelect, a4, 5);
            if (!same) {
                uint32_t a[] = {lt, si, s};
                ins(&m, &at, OpBitcast, a, 3);
            }
            uint32_t a5[] = {(uint32_t)lv, si};
            ins(&m, &at, SpvOpStore, a5, 2);
            if (pmem >= 0) {
                uint32_t a[] = {pv4, pp, pvar, cidx};
                ins(&m, &at, SpvOpAccessChain, a, 4);
            }
            uint32_t a6[] = {tv4, p, pp}, a7[] = {tb4, ob, o, o, o, o}, a8[] = {tv4, ps, ob, far, p}, a9[] = {pp, ps};
            ins(&m, &at, SpvOpLoad, a6, 3);
            ins(&m, &at, SpvOpCompositeConstruct, a7, 6);
            ins(&m, &at, OpSelect, a8, 5);
            ins(&m, &at, SpvOpStore, a9, 2);
            i = at; /* the site itself */
            sites++;
        }
        if (!sites) {
            *why = geom ? "no EmitVertex" : "no OpReturn in the entry point";
            goto done;
        }
    } else {
        *why = "Layer is neither written before the rasterizer nor read by a fragment shader";
        goto done;
    }
    *out_bytes = spv_write(&m, &out);
    if (!*out_bytes) {
        free(out);
        out = NULL;
        *why = "the module could not be written";
    }
done:
    spv_free(&m);
    return out;
}
