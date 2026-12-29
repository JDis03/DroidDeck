/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * primid (spirv_primid.h): one PrimitiveId input per entry point.
 */
#include "spirv_primid.h"

#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { BI_PRIMITIVE_ID = 7, OP_BITCAST = 124 };

typedef struct {
    uint32_t var, type; /* the variable and the type it points to */
} pid_var;

/* The PrimitiveId Input variables the first entry point lists, in its order (at most 8); -1 when one is not a plain variable. */
static int find(const spv_mod *m, pid_var *v, int max, int *ep, const char **why)
{
    *ep = spv_find_op(m, SpvOpEntryPoint, 0);
    if (*ep < 0) return 0;
    const spv_inst *e = &m->ins[*ep];
    /* operands: model, id, name (string words), interface ids */
    uint32_t k = 2;
    while (k < (uint32_t)e->n - 1) {
        uint32_t w = e->w[k++];
        if (!(w & 0xff000000u) || !(w & 0x00ff0000u) || !(w & 0x0000ff00u) || !(w & 0x000000ffu)) break;
    }
    int n = 0;
    for (; k < (uint32_t)e->n - 1; k++) {
        uint32_t id = e->w[k];
        if (spv_get_decoration(m, id, SpvDecorationBuiltIn) != BI_PRIMITIVE_ID) continue;
        int d = spv_find_def(m, id);
        if (d < 0 || m->ins[d].op != SpvOpVariable || m->ins[d].n < 4) return *why = "a PrimitiveId that is not a variable", -1;
        if (m->ins[d].w[2] != SpvStorageClassInput) continue;
        int pt = spv_find_def(m, m->ins[d].w[0]);
        if (pt < 0 || m->ins[pt].op != SpvOpTypePointer || m->ins[pt].n < 4) return *why = "a PrimitiveId of an unknown type", -1;
        if (n == max) return *why = "too many PrimitiveId inputs", -1;
        v[n].var = id;
        v[n].type = m->ins[pt].w[2];
        n++;
    }
    return n;
}

/* 1 when the two scalar types are 32-bit integers (int / uint): the same bits */
static int int32(const spv_mod *m, uint32_t t)
{
    int d = spv_find_def(m, t);
    return d >= 0 && m->ins[d].op == SpvOpTypeInt && m->ins[d].n >= 3 && m->ins[d].w[1] == 32;
}

int vkb_spv_primid_inputs(const uint32_t *code, size_t size)
{
    spv_mod m;
    if (spv_parse(&m, code, size)) return -1;
    pid_var v[8];
    int ep;
    const char *why = NULL;
    int n = find(&m, v, 8, &ep, &why);
    spv_free(&m);
    return n;
}

int vkb_spv_primid(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *dropped, const char **why)
{
    *out = NULL;
    *out_size = 0;
    if (dropped) *dropped = 0;
    spv_mod m;
    if (spv_parse(&m, code, size)) return *why = "not a SPIR-V module", -1;
    pid_var v[8];
    int ep, r = 0;
    int n = find(&m, v, 8, &ep, why);
    if (n <= 1) {
        spv_free(&m);
        return n < 0 ? -1 : 0;
    }
    for (int j = 1; j < n; j++)
        if (v[j].type != v[0].type && !(int32(&m, v[j].type) && int32(&m, v[0].type))) {
            spv_free(&m);
            return *why = "PrimitiveId inputs of different, not 32-bit integer types", -1;
        }
    /* every use of a dropped variable must be a load's pointer (or a name / decoration / the entry point) */
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpEntryPoint || in->op == SpvOpName || in->op == SpvOpDecorate) continue;
        for (int j = 1; j < n; j++) {
            if (in->op == SpvOpVariable && spv_result_id(in) == v[j].var) continue;
            for (uint16_t k = 0; k + 1 < in->n; k++) {
                if (in->w[k] != v[j].var) continue;
                if (in->op == SpvOpLoad && k == 2) continue;
                spv_free(&m);
                return *why = "a PrimitiveId input used other than by a load", -1;
            }
        }
    }
    /* loads of a dropped variable: load the kept one (same type), or load it and bitcast to the load's type */
    for (uint32_t i = 0; i < m.count; i++) {
        spv_inst *in = &m.ins[i];
        if (in->op != SpvOpLoad || in->n < 4) continue;
        for (int j = 1; j < n; j++) {
            if (in->w[2] != v[j].var) continue;
            if (v[j].type == v[0].type) {
                in->w[2] = v[0].var;
            } else {
                uint32_t tmp = spv_new_id(&m);
                uint32_t res = in->w[1], ty = in->w[0];
                uint32_t ld[3] = {v[0].type, tmp, v[0].var};
                uint32_t bc[3] = {ty, res, tmp};
                spv_remove(&m, i);
                spv_insert(&m, i, SpvOpLoad, ld, 3);
                spv_insert(&m, i + 1, OP_BITCAST, bc, 3);
                i++;
            }
            break;
        }
    }
    /* the dropped variables: out of the entry point, their names, decorations and definitions */
    for (int j = 1; j < n; j++) {
        spv_inst *e = &m.ins[ep];
        for (uint16_t k = (uint16_t)(e->n - 1); k > 2; k--) {
            if (e->w[k - 1] != v[j].var) continue;
            memmove(&e->w[k - 1], &e->w[k], (size_t)(e->n - 1 - k) * 4);
            e->n--;
            break;
        }
        for (uint32_t i = m.count; i-- > 0;) {
            const spv_inst *in = &m.ins[i];
            if (((in->op == SpvOpName || in->op == SpvOpDecorate) && in->n >= 2 && in->w[0] == v[j].var) ||
                (in->op == SpvOpVariable && spv_result_id(in) == v[j].var))
                spv_remove(&m, i);
        }
        if (dropped) (*dropped)++;
    }
    if (m.err) {
        spv_free(&m);
        return *why = "out of memory", -1;
    }
    *out_size = spv_write(&m, out);
    spv_free(&m);
    if (!*out_size) return *why = "could not write the module", -1;
    r = 1;
    return r;
}
