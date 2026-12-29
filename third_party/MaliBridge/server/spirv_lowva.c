/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * lowva: writes through raw device addresses below a limit counted, and skipped when guarded (spirv_lowva.h).
 */
#include "spirv_lowva.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

#include "spirv_opclass.inc"

enum {
    OP_TYPE_POINTER = 32, OP_TYPE_FORWARD_POINTER = 39, OP_CONSTANT = 43, OP_CONSTANT_NULL = 46, OP_FUNCTION = 54,
    OP_FUNCTION_END = 56, OP_STORE = 62, OP_COPY_MEMORY = 63, OP_COPY_MEMORY_SIZED = 64, OP_CONVERT_PTR_TO_U = 117,
    OP_CONVERT_U_TO_PTR = 120, OP_ULESS_THAN = 176, OP_ATOMIC_STORE = 228, OP_ATOMIC_IADD = 234, OP_PHI = 245,
    OP_LOOP_MERGE = 246, OP_SELECTION_MERGE = 247, OP_LABEL = 248, OP_BRANCH = 249, OP_BRANCH_CONDITIONAL = 250,
    OP_MEMORY_MODEL = 14, OP_ATOMIC_FLAG_TEST_AND_SET = 318, OP_ATOMIC_FLAG_CLEAR = 319,
};
enum { SC_PSB = 5349, AM_PSB64 = 5348, MM_VULKAN = 3, CAP_INT64 = 11, SCOPE_DEVICE = 1, SCOPE_QUEUE_FAMILY = 5 };

#define MAX_BOUND (1u << 22)

/* Writes: 0 not one, 1 the pointer is w[0] (no result), 2 the pointer is w[2] (an atomic with a result) */
static int write_kind(uint32_t op)
{
    switch (op) {
    case OP_STORE: case OP_COPY_MEMORY: case OP_COPY_MEMORY_SIZED: case OP_ATOMIC_STORE: case OP_ATOMIC_FLAG_CLEAR:
        return 1;
    case 229: case 230: case 231: case 232: case 233: case 234: case 235: case 236: case 237: case 238: case 239:
    case 240: case 241: case 242: case OP_ATOMIC_FLAG_TEST_AND_SET: case 5614: case 5615: case 6035:
        return 2; /* Exchange, CompareExchange(Weak), IIncrement .. Xor, FlagTestAndSet, FMinEXT, FMaxEXT, FAddEXT */
    default:
        return 0;
    }
}

/* psb[id] = 1 for the ids whose type is a PhysicalStorageBuffer pointer (types and values); NULL on failure */
static uint8_t *psb_values(const uint32_t *w, size_t n, uint32_t bound)
{
    uint8_t *ptype = calloc(bound, 1), *val = calloc(bound, 1);
    if (!ptype || !val) {
        free(ptype), free(val);
        return NULL;
    }
    for (size_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) break;
        if ((op == OP_TYPE_POINTER || op == OP_TYPE_FORWARD_POINTER) && len >= 3 && w[i + 1] < bound && w[i + 2] == SC_PSB)
            ptype[w[i + 1]] = 1;
        else if (spv_op_class(op) == 2 && len >= 3 && w[i + 1] < bound && w[i + 2] < bound && ptype[w[i + 1]])
            val[w[i + 2]] = 1;
        i += len;
    }
    free(ptype);
    return val;
}

static uint32_t ptr_operand(const uint32_t *ops, int kind) { return kind == 2 ? ops[2] : ops[0]; }

unsigned vkb_spv_lowva_writes(const uint32_t *code, size_t size)
{
    size_t n = size / 4;
    if (n < 5 || code[0] != 0x07230203u || !code[3] || code[3] > MAX_BOUND) return 0;
    uint32_t bound = code[3];
    /* most modules have no PhysicalStorageBuffer pointer type at all: one cheap look first */
    int any = 0;
    for (size_t i = 5; i < n && !any;) {
        uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
        if (!len || i + len > n) return 0;
        if (op == OP_FUNCTION) break;
        any = (op == OP_TYPE_POINTER || op == OP_TYPE_FORWARD_POINTER) && len >= 3 && code[i + 2] == SC_PSB;
        i += len;
    }
    if (!any) return 0;
    uint8_t *psb = psb_values(code, n, bound);
    if (!psb) return 0;
    unsigned writes = 0;
    for (size_t i = 5; i < n;) {
        uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
        if (!len || i + len > n) break;
        int k = write_kind(op);
        if (k && len >= (k == 2 ? 4u : 2u)) {
            uint32_t p = ptr_operand(code + i + 1, k);
            if (p < bound && psb[p]) writes++;
        }
        i += len;
    }
    free(psb);
    return writes;
}

static void emit(spv_mod *o, uint16_t op, const uint32_t *ops, uint16_t n) { spv_insert(o, o->count, op, ops, n); }

static uint32_t add_const64(spv_mod *m, uint32_t type, uint64_t v)
{
    uint32_t id = spv_new_id(m), ops[4] = {type, id, (uint32_t)v, (uint32_t)(v >> 32)};
    spv_insert(m, spv_types_end(m), OP_CONSTANT, ops, 4);
    return id;
}

static uint32_t null_of(spv_mod *m, uint32_t type, uint32_t (*cache)[2], unsigned *nc)
{
    for (unsigned k = 0; k < *nc; k++)
        if (cache[k][0] == type) return cache[k][1];
    uint32_t id = spv_new_id(m), ops[2] = {type, id};
    spv_insert(m, spv_types_end(m), OP_CONSTANT_NULL, ops, 2);
    if (*nc < 16) cache[*nc][0] = type, cache[*nc][1] = id, (*nc)++;
    return id;
}

int vkb_spv_lowva(const uint32_t *code, size_t size, uint64_t counter_va, uint64_t limit, int guard, int add_int64, uint32_t **out,
                  size_t *out_size, vkb_lowva_stats *st, const char **why)
{
    memset(st, 0, sizeof(*st));
    *why = NULL;
    if (!vkb_spv_lowva_writes(code, size)) return 0;
    spv_mod m;
    if (spv_parse(&m, code, size) < 0) {
        spv_free(&m);
        *why = "not parsed";
        return -1;
    }
    int r = -1;
    uint32_t bound0 = m.header[3];
    uint8_t *psb = psb_values(code, size / 4, bound0);
    uint8_t *loophdr = calloc(bound0, 1);
    uint32_t *tail = calloc(bound0, sizeof(uint32_t));
    spv_mod o;
    memset(&o, 0, sizeof(o));
    if (!psb || !loophdr || !tail) {
        *why = "out of memory";
        goto done;
    }
    int mm = spv_find_op(&m, OP_MEMORY_MODEL, 0);
    if (mm < 0 || m.ins[mm].n < 3 || m.ins[mm].w[0] != AM_PSB64) {
        *why = "addressing model is not PhysicalStorageBuffer64";
        goto done;
    }
    int vulkan_mm = m.ins[mm].w[1] == MM_VULKAN;
    if (!spv_has_capability(&m, CAP_INT64)) {
        if (!add_int64) {
            *why = "no 64-bit integers (Int64 not declared, shaderInt64 not on the device)";
            goto done;
        }
        spv_add_capability(&m, CAP_INT64);
    }
    /* loop header blocks (they hold an OpLoopMerge): their writes are left */
    uint32_t lbl = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        if (m.ins[i].op == OP_LABEL) lbl = m.ins[i].w[0];
        else if (m.ins[i].op == OP_LOOP_MERGE && lbl < bound0) loophdr[lbl] = 1;
    }
    uint32_t t_ulong = spv_type_int(&m, 64, 0), t_uint = spv_type_int(&m, 32, 0), t_bool = spv_type_bool(&m);
    uint32_t t_pu = spv_type_pointer(&m, SC_PSB, t_uint);
    uint32_t c_one = spv_const_u32(&m, 1), c_none = spv_const_u32(&m, 0);
    uint32_t c_scope = spv_const_u32(&m, vulkan_mm ? SCOPE_QUEUE_FAMILY : SCOPE_DEVICE);
    uint32_t c_limit = add_const64(&m, t_ulong, limit), c_counter = add_const64(&m, t_ulong, counter_va);
    /* the null results of skipped atomics, made before the walk (m does not change under it) */
    uint32_t nulls[16][2];
    unsigned nnull = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        spv_inst *in = &m.ins[i];
        if (write_kind(in->op) == 2 && in->n >= 4 && in->w[2] < bound0 && psb[in->w[2]] && guard) {
            null_of(&m, in->w[0], nulls, &nnull);
            if (nnull == 16) break;
        }
    }
    if (m.err) {
        *why = "out of memory";
        goto done;
    }
    uint32_t cur = 0, orig = 0;
    /* the module after the types were added: instruction indices of m are walked once, in order */
    for (uint32_t i = 0; i < m.count; i++) {
        spv_inst *in = &m.ins[i];
        if (in->op == OP_LABEL) cur = orig = in->w[0];
        int k = write_kind(in->op);
        uint32_t p = k && in->n - 1 >= (k == 2 ? 3 : 1) ? ptr_operand(in->w, k) : 0;
        if (!k || !p || p >= bound0 || !psb[p] || !cur) {
            emit(&o, in->op, in->w, (uint16_t)(in->n - 1));
            continue;
        }
        if (orig < bound0 && loophdr[orig]) {
            st->left++;
            emit(&o, in->op, in->w, (uint16_t)(in->n - 1));
            continue;
        }
        if (in->op == OP_STORE) st->stores++;
        else if (in->op == OP_COPY_MEMORY || in->op == OP_COPY_MEMORY_SIZED) st->copies++;
        else st->atomics++;
        uint32_t a = spv_new_id(&m), lo = spv_new_id(&m), hit = spv_new_id(&m), ok = guard ? spv_new_id(&m) : 0,
                 mg = spv_new_id(&m), c = spv_new_id(&m), cr = spv_new_id(&m);
        uint32_t w1[3] = {t_ulong, a, p};
        emit(&o, OP_CONVERT_PTR_TO_U, w1, 3);
        uint32_t w2[4] = {t_bool, lo, a, c_limit};
        emit(&o, OP_ULESS_THAN, w2, 4);
        uint32_t w3[2] = {mg, 0};
        emit(&o, OP_SELECTION_MERGE, w3, 2);
        uint32_t w4[3] = {lo, hit, guard ? ok : mg};
        emit(&o, OP_BRANCH_CONDITIONAL, w4, 3);
        emit(&o, OP_LABEL, &hit, 1);
        uint32_t w5[3] = {t_pu, c, c_counter};
        emit(&o, OP_CONVERT_U_TO_PTR, w5, 3);
        uint32_t w6[6] = {t_uint, cr, c, c_scope, c_none, c_one};
        emit(&o, OP_ATOMIC_IADD, w6, 6);
        emit(&o, OP_BRANCH, &mg, 1);
        if (guard) {
            emit(&o, OP_LABEL, &ok, 1);
            uint32_t res = 0, rtype = 0, nr = 0;
            if (k == 2) {
                rtype = in->w[0], res = in->w[1], nr = spv_new_id(&m);
                in->w[1] = nr; /* the write's own result renamed; the OpPhi takes its old id */
            }
            emit(&o, in->op, in->w, (uint16_t)(in->n - 1));
            emit(&o, OP_BRANCH, &mg, 1);
            emit(&o, OP_LABEL, &mg, 1);
            if (k == 2) {
                uint32_t z = 0;
                for (unsigned q = 0; q < nnull; q++)
                    if (nulls[q][0] == rtype) z = nulls[q][1];
                if (!z) {
                    *why = "atomics of more than 16 result types";
                    goto done;
                }
                uint32_t w7[6] = {rtype, res, nr, ok, z, hit};
                emit(&o, OP_PHI, w7, 6);
            }
        } else {
            emit(&o, OP_LABEL, &mg, 1);
            emit(&o, in->op, in->w, (uint16_t)(in->n - 1));
        }
        cur = mg;
        if (orig < bound0) tail[orig] = mg;
    }
    if (m.err || o.err) {
        *why = "out of memory";
        goto done;
    }
    if (!st->stores && !st->atomics && !st->copies) {
        r = 0;
        goto done;
    }
    /* OpPhis whose parent was a split block: its last part branches there now */
    for (uint32_t i = 0; i < o.count; i++) {
        if (o.ins[i].op != OP_PHI) continue;
        for (uint32_t j = 3; j < (uint32_t)(o.ins[i].n - 1); j += 2) {
            uint32_t par = o.ins[i].w[j];
            if (par < bound0 && tail[par]) o.ins[i].w[j] = tail[par];
        }
    }
    memcpy(o.header, m.header, sizeof(o.header)); /* the bound, with the ids made during the walk */
    size_t bytes = spv_write(&o, out);
    if (!bytes) {
        *why = "out of memory";
        goto done;
    }
    *out_size = bytes;
    r = 1;
done:
    spv_free(&o);
    spv_free(&m);
    free(psb);
    free(loophdr);
    free(tail);
    return r;
}
