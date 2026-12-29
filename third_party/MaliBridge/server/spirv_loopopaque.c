/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * loopopaque (spirv_loopopaque.h): a literal loop bound >= 17 in a loop-exit test becomes a select on a runtime value.
 */
#include "spirv_loopopaque.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { OP_I_EQUAL = 170, OP_I_NOT_EQUAL = 171, OP_U_GREATER_THAN = 172, OP_S_GREATER_THAN = 173, OP_U_GREATER_THAN_EQUAL = 174,
       OP_S_GREATER_THAN_EQUAL = 175, OP_U_LESS_THAN = 176, OP_S_LESS_THAN = 177, OP_U_LESS_THAN_EQUAL = 178,
       OP_S_LESS_THAN_EQUAL = 179, OP_SELECT = 169, OP_LOOP_MERGE = 246, BI_LOCAL_INVOCATION_INDEX = 29 };

static int is_cmp(uint16_t op)
{
    return op >= OP_I_EQUAL && op <= OP_S_LESS_THAN_EQUAL;
}

static const spv_inst *def_of(const spv_mod *m, uint32_t id)
{
    int d = spv_find_def(m, id);
    return d < 0 ? NULL : &m->ins[d];
}

/* an OpConstant of a 32-bit integer type with a value in the matched range: its value; *sign: the type's signedness */
static int big_const(const spv_mod *m, uint32_t id, uint32_t *val, uint32_t *type)
{
    const spv_inst *c = def_of(m, id);
    if (!c || c->op != SpvOpConstant || c->n != 4) return 0;
    const spv_inst *t = def_of(m, c->w[0]);
    if (!t || t->op != SpvOpTypeInt || t->w[1] != 32) return 0;
    uint32_t v = c->w[2];
    if (v < VKB_LOOPOPAQUE_MIN || (t->w[2] && v > 0x7fffffffu)) return 0;
    *val = v, *type = c->w[0];
    return 1;
}

/* the exit-test compare of the loop whose header OpLoopMerge is at index li: its result id, or 0 */
static uint32_t exit_cond(const spv_mod *m, uint32_t li)
{
    if (li + 1 >= m->count) return 0;
    const spv_inst *t = &m->ins[li + 1];
    if (t->op == SpvOpBranchConditional) return t->w[0];
    if (t->op != SpvOpBranch) return 0;
    int lab = spv_find_def(m, t->w[0]);
    if (lab < 0 || m->ins[lab].op != SpvOpLabel) return 0;
    for (uint32_t i = (uint32_t)lab + 1; i < m->count; i++) {
        uint16_t op = m->ins[i].op;
        if (op == SpvOpBranchConditional) return m->ins[i].w[0];
        if (op == SpvOpBranch || op == SpvOpReturn || op == SpvOpKill || op == SpvOpLabel || op == SpvOpFunctionEnd || op == 254 || op == 255) return 0;
    }
    return 0;
}

static int matched(const spv_mod *m, uint32_t cond, int *pos)
{
    const spv_inst *c = def_of(m, cond);
    uint32_t v, t;
    if (!c || !is_cmp(c->op) || c->n != 5) return 0;
    for (int p = 3; p >= 2; p--) /* the bound is the second operand as a rule */
        if (big_const(m, c->w[p], &v, &t)) {
            *pos = p;
            return 1;
        }
    return 0;
}

/* the compares to rewrite: result ids (deduplicated), at most `cap` */
static unsigned collect(const spv_mod *m, uint32_t *ids, unsigned cap)
{
    unsigned n = 0;
    for (uint32_t i = 0; i < m->count; i++) {
        if (m->ins[i].op != OP_LOOP_MERGE) continue;
        uint32_t cond = exit_cond(m, i);
        int pos;
        if (!cond || !matched(m, cond, &pos)) continue;
        unsigned k = 0;
        while (k < n && ids[k] != cond) k++;
        if (k == n && n < cap) ids[n++] = cond;
    }
    return n;
}

static int is_compute(const spv_mod *m)
{
    return spv_execution_model(m) == SpvExecutionModelGLCompute;
}

int vkb_spv_loopopaque_count(const uint32_t *code, size_t size)
{
    spv_mod m;
    memset(&m, 0, sizeof(m));
    if (spv_parse(&m, code, size) != 0) return -1;
    uint32_t ids[256];
    int n = is_compute(&m) ? (int)collect(&m, ids, 256) : 0;
    spv_free(&m);
    return n;
}

static int in_interface(const spv_mod *m, uint32_t var)
{
    int ep = spv_find_op(m, SpvOpEntryPoint, 0);
    if (ep < 0) return 0;
    const spv_inst *in = &m->ins[ep];
    uint32_t k = 2;
    while (k < (uint32_t)in->n - 1u) {
        uint32_t wd = in->w[k++];
        if (!(wd & 0xff) || !(wd & 0xff00) || !(wd & 0xff0000) || !(wd & 0xff000000)) break; /* the name's last word */
    }
    for (; k < (uint32_t)in->n - 1u; k++)
        if (in->w[k] == var) return 1;
    return 0;
}

static uint32_t local_index_var(spv_mod *m)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn && in->w[2] == BI_LOCAL_INVOCATION_INDEX) {
            uint32_t var = in->w[0];
            if (!in_interface(m, var)) spv_add_interface(m, var);
            return var;
        }
    }
    uint32_t var = spv_new_id(m), deco[3] = {var, SpvDecorationBuiltIn, BI_LOCAL_INVOCATION_INDEX};
    spv_insert(m, spv_annotations_end(m), SpvOpDecorate, deco, 3);
    uint32_t ptr = spv_type_pointer(m, SpvStorageClassInput, spv_type_int(m, 32, 0));
    uint32_t def[3] = {ptr, var, SpvStorageClassInput};
    spv_insert(m, spv_types_end(m), SpvOpVariable, def, 3);
    spv_add_interface(m, var);
    return var;
}

/* an OpConstant of this 32-bit integer type, made when there is none */
static uint32_t const_of(spv_mod *m, uint32_t type, uint32_t val)
{
    for (uint32_t i = 0; i < m->count; i++)
        if (m->ins[i].op == SpvOpConstant && m->ins[i].n == 4 && m->ins[i].w[0] == type && m->ins[i].w[2] == val) return m->ins[i].w[1];
    uint32_t id = spv_new_id(m), ops[3] = {type, id, val};
    spv_insert(m, spv_types_end(m), SpvOpConstant, ops, 3);
    return id;
}

int vkb_spv_loopopaque(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *bounds, const char **why)
{
    spv_mod m;
    uint32_t ids[256];
    memset(&m, 0, sizeof(m));
    if (bounds) *bounds = 0;
    if (why) *why = NULL;
    *out = NULL, *out_size = 0;
    if (spv_parse(&m, code, size) != 0) {
        if (why) *why = "the module does not parse";
        return -1;
    }
    unsigned n = is_compute(&m) ? collect(&m, ids, 256) : 0;
    if (!n) {
        spv_free(&m);
        return 0;
    }
    uint32_t var = local_index_var(&m), uintt = spv_type_int(&m, 32, 0), boolt = spv_type_bool(&m), all = spv_const_u32(&m, 0xFFFFFFFFu);
    unsigned done = 0;
    for (unsigned k = 0; k < n; k++) {
        int d = spv_find_def(&m, ids[k]), pos;
        uint32_t v, t;
        if (d < 0 || !matched(&m, ids[k], &pos) || !big_const(&m, m.ins[d].w[pos], &v, &t)) continue;
        uint32_t lo = const_of(&m, t, v - 1);
        d = spv_find_def(&m, ids[k]); /* the constant went in before it */
        uint32_t ld = spv_new_id(&m), eq = spv_new_id(&m), sel = spv_new_id(&m);
        uint32_t o_ld[3] = {uintt, ld, var}, o_eq[4] = {boolt, eq, ld, all}, o_sel[5] = {t, sel, eq, lo, m.ins[d].w[pos]};
        spv_insert(&m, (uint32_t)d, SpvOpLoad, o_ld, 3);
        spv_insert(&m, (uint32_t)d + 1, (uint16_t)OP_I_EQUAL, o_eq, 4);
        spv_insert(&m, (uint32_t)d + 2, (uint16_t)OP_SELECT, o_sel, 5);
        m.ins[d + 3].w[pos] = sel; /* the compare moved down by three */
        done++;
    }
    if (!done) {
        spv_free(&m);
        return 0;
    }
    *out_size = spv_write(&m, out);
    spv_free(&m);
    if (!*out_size) {
        if (why) *why = "the module could not be written";
        return -1;
    }
    if (bounds) *bounds = done;
    return 1;
}
