/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * wls_guard: Workgroup (shared) memory indices kept inside their variable (see spirv_wlsguard.h).
 * One word scan first: a module without a Workgroup variable is handed back untouched at once.
 */
#include "spirv_wlsguard.h"
#include "spirv_edit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OP_TYPE_MATRIX = 24, OP_CONSTANT_NULL = 46, OP_COPY_MEMORY = 63, OP_COPY_MEMORY_SIZED = 64, OP_PTR_ACCESS_CHAIN = 67,
    OP_IN_BOUNDS_PTR_ACCESS_CHAIN = 70, OP_VECTOR_SHUFFLE = 79, OP_COPY_OBJECT = 83, OP_BITCAST = 124, OP_IMUL = 132,
    OP_UDIV = 134, OP_UMOD = 137, OP_SELECT = 169, OP_UGT = 172, OP_SGT = 173, OP_UGE = 174, OP_SGE = 175, OP_ULT = 176,
    OP_SLT = 177, OP_ULE = 178, OP_SLE = 179, OP_SHR = 194, OP_SHL = 196, OP_AND = 199, OP_ATOMIC_FIRST = 227,
    OP_ATOMIC_STORE = 228, OP_ATOMIC_LAST = 242, OP_PHI = 245, OP_SWITCH = 251, OP_RETURN_VALUE = 254,
    OP_ATOMIC_FMIN = 5614, OP_ATOMIC_FMAX = 5615, OP_ATOMIC_FADD = 6035,
    STORAGE_WORKGROUP = 4, CAP_WG_EXPLICIT_LAYOUT = 4428, EXEC_LOCAL_SIZE = 17, EXEC_LOCAL_SIZE_ID = 38,
    BUILTIN_WORKGROUP_SIZE = 25, BUILTIN_LOCAL_INVOCATION_ID = 27, BUILTIN_LOCAL_INVOCATION_INDEX = 29, GLSL_UMIN = 38,
};

#define UNK UINT64_MAX

typedef struct {
    uint32_t pos;   /* operand index in the chain's words */
    uint32_t idx;   /* the index id */
    uint32_t type;  /* its type */
    uint32_t len;   /* the array level's length */
    uint8_t outer;  /* the variable's own (outer) level */
    uint8_t need;   /* 0 in range (proved), 1 needs a bound, 2 a 64-bit index (left) */
    uint8_t proof;  /* in range by an id / loop proof (not a constant) */
    uint32_t bound; /* the UMin's constant value, when one is placed */
    uint32_t cid;   /* ... its id */
} wls_level;

typedef struct {
    uint32_t id;
    int var;              /* Workgroup variable index, or -1 */
    uint8_t kind;         /* 0 on a variable, 1 on another chain (inner levels only), 2 on another pointer */
    uint32_t first, n;    /* levels */
    unsigned loads, stores, atomics, other;
    uint8_t status;       /* 0 skipped, 1 bounded, 2 unguarded (some index left) */
    uint8_t umins;
} wls_chain;

typedef struct {
    uint32_t id, ptr, pointee, init, elem, len;
    int array;            /* pointee is an OpTypeArray of constant length */
    int pad_ok, wants_pad, padded;
    unsigned outer_uses;  /* chains rooted here with an outer index needing a bound */
} wls_var;

typedef struct {
    spv_mod *m;
    uint32_t bound;
    int32_t *def;          /* id -> instruction index */
    uint64_t *memo;
    uint8_t *memo_set;
    uint32_t lidx, lid;    /* LocalInvocationIndex / LocalInvocationId inputs */
    uint32_t glsl;         /* the GLSL.std.450 import, or 0 */
    int64_t loc[3], wg;    /* workgroup size (-1 unknown) */
    /* the current function's blocks and dominators */
    uint32_t fn;           /* its OpFunction index + 1 (0: none built) */
    int dom_ok;
    int32_t *blk_of;       /* label id -> block, -1 */
    uint32_t nb, *labels, *term; /* blocks: label id, terminator index */
    int32_t *idom, *po;
    uint32_t *npred;
    uint32_t cur_label;
} wctx;

static const spv_inst *def_of(const wctx *c, uint32_t id)
{
    return id < c->bound && c->def[id] >= 0 ? &c->m->ins[c->def[id]] : NULL;
}

static int int_width(const wctx *c, uint32_t type)
{
    const spv_inst *t = def_of(c, type);
    return t && t->op == SpvOpTypeInt ? (int)t->w[1] : 0;
}

/* The value of an integer OpConstant (32 or 64 bits) */
static int const_val(const wctx *c, uint32_t id, uint64_t *v)
{
    const spv_inst *d = def_of(c, id);
    if (!d || d->op != SpvOpConstant) return 0;
    int w = int_width(c, d->w[0]);
    if (w == 32 && d->n == 4) {
        *v = d->w[2];
        return 1;
    }
    if (w == 64 && d->n == 5) {
        *v = (uint64_t)d->w[2] | (uint64_t)d->w[3] << 32;
        return 1;
    }
    return 0;
}

/* ---- the current function's blocks and dominators (Cooper, Harvey, Kennedy) ---- */

static void dom_free(wctx *c)
{
    free(c->labels), free(c->term), free(c->idom), free(c->po), free(c->npred);
    c->labels = c->term = c->npred = NULL;
    c->idom = c->po = NULL;
    c->nb = 0;
    c->dom_ok = 0;
}

static unsigned succs(const wctx *c, const spv_inst *t, uint32_t *s, unsigned max)
{
    unsigned n = 0;
    if (t->op == SpvOpBranch) s[n++] = t->w[0];
    else if (t->op == SpvOpBranchConditional) s[n++] = t->w[1], s[n++] = t->w[2];
    else if (t->op == OP_SWITCH) {
        const spv_inst *sel = def_of(c, t->w[0]);
        unsigned lw = sel && int_width(c, sel->w[0]) == 64 ? 2 : 1;
        s[n++] = t->w[1];
        for (uint32_t k = 2 + lw; k < (uint32_t)t->n - 1 && n < max; k += lw + 1) s[n++] = t->w[k];
    }
    return n;
}

static int intersect(const wctx *c, int a, int b)
{
    while (a != b) {
        while (c->po[a] < c->po[b]) a = c->idom[a];
        while (c->po[b] < c->po[a]) b = c->idom[b];
    }
    return a;
}

/* Builds the blocks of the function starting at instruction fn; 0 when it cannot */
static int dom_build(wctx *c, uint32_t fn)
{
    if (c->fn == fn + 1) return c->dom_ok;
    for (uint32_t k = 0; k < c->nb; k++) c->blk_of[c->labels[k]] = -1;
    dom_free(c);
    c->fn = fn + 1;
    spv_mod *m = c->m;
    uint32_t end = fn;
    while (end < m->count && m->ins[end].op != SpvOpFunctionEnd) end++;
    uint32_t nb = 0;
    for (uint32_t i = fn; i < end; i++) nb += m->ins[i].op == SpvOpLabel;
    if (!nb || nb > 65536) return 0;
    c->labels = calloc(nb, 4), c->term = calloc(nb, 4), c->npred = calloc(nb, 4);
    c->idom = malloc(nb * 4), c->po = malloc(nb * 4);
    uint32_t *succ_n = calloc(nb, 4), *succ = NULL, *stack = NULL, *it = NULL;
    uint32_t **preds = NULL;
    uint32_t *predn = NULL;
    int ok = 0;
    if (!c->labels || !c->term || !c->npred || !c->idom || !c->po || !succ_n) goto out;
    for (uint32_t i = fn; i < end; i++) {
        if (m->ins[i].op == SpvOpLabel) {
            if (m->ins[i].w[0] >= c->bound) goto out;
            c->blk_of[m->ins[i].w[0]] = (int32_t)c->nb;
            c->labels[c->nb++] = m->ins[i].w[0];
        } else if (c->nb) {
            c->term[c->nb - 1] = i; /* the last instruction of the block */
        }
    }
    /* successors: at most 64 a block (larger switches: no proofs in this function) */
    succ = calloc((size_t)nb * 64, 4);
    predn = calloc(nb, 4);
    preds = calloc(nb, sizeof(*preds));
    if (!succ || !predn || !preds) goto out;
    for (uint32_t b = 0; b < nb; b++) {
        const spv_inst *t = &m->ins[c->term[b]];
        if (t->op == OP_SWITCH && t->n > 2 + 64 * 3) goto out;
        uint32_t s[64];
        unsigned n = succs(c, t, s, 64);
        for (unsigned k = 0; k < n; k++) {
            if (s[k] >= c->bound || c->blk_of[s[k]] < 0) goto out;
            uint32_t sb = (uint32_t)c->blk_of[s[k]];
            int dup = 0;
            for (unsigned j = 0; j < succ_n[b]; j++) dup |= succ[b * 64 + j] == sb;
            if (dup) continue;
            succ[b * 64 + succ_n[b]++] = sb;
            predn[sb]++;
        }
    }
    for (uint32_t b = 0; b < nb; b++) {
        c->npred[b] = predn[b];
        preds[b] = calloc(predn[b] ? predn[b] : 1, 4);
        if (!preds[b]) goto out;
        predn[b] = 0;
    }
    for (uint32_t b = 0; b < nb; b++)
        for (unsigned j = 0; j < succ_n[b]; j++) {
            uint32_t sb = succ[b * 64 + j];
            preds[sb][predn[sb]++] = b;
        }
    /* post order (iterative DFS from the entry block) */
    stack = malloc(nb * 4), it = calloc(nb, 4);
    uint8_t *seen = calloc(nb, 1);
    uint32_t *order = malloc(nb * 4);
    if (!stack || !it || !seen || !order) {
        free(seen), free(order);
        goto out;
    }
    for (uint32_t b = 0; b < nb; b++) c->po[b] = -1, c->idom[b] = -1;
    uint32_t sp = 0, np = 0;
    stack[sp++] = 0;
    seen[0] = 1;
    while (sp) {
        uint32_t b = stack[sp - 1];
        if (it[b] < succ_n[b]) {
            uint32_t s = succ[b * 64 + it[b]++];
            if (!seen[s]) seen[s] = 1, stack[sp++] = s;
        } else {
            sp--;
            c->po[b] = (int32_t)np;
            order[np++] = b;
        }
    }
    c->idom[0] = 0;
    for (int changed = 1; changed;) {
        changed = 0;
        for (int k = (int)np - 2; k >= 0; k--) { /* reverse post order, the entry (last) left out */
            uint32_t b = order[k];
            int nd = -1;
            for (uint32_t j = 0; j < c->npred[b]; j++) {
                uint32_t p = preds[b][j];
                if (c->idom[p] < 0) continue;
                nd = nd < 0 ? (int)p : intersect(c, (int)p, nd);
            }
            if (nd >= 0 && c->idom[b] != nd) c->idom[b] = nd, changed = 1;
        }
    }
    free(seen), free(order);
    ok = 1;
out:
    if (preds)
        for (uint32_t b = 0; b < nb; b++) free(preds[b]);
    free(preds), free(predn), free(succ), free(succ_n), free(stack), free(it);
    c->dom_ok = ok;
    return ok;
}

/* Block a dominates block b (b reachable) */
static int dominates(const wctx *c, int a, int b)
{
    if (a < 0 || b < 0 || c->idom[b] < 0) return 0;
    for (int x = b;; x = c->idom[x]) {
        if (x == a) return 1;
        if (x == 0) return 0;
    }
}

/* ---- index ranges ---- */

static uint64_t maxval(wctx *c, uint32_t id, int depth, int *dep);

/* id = IAdd(phi, step) with a constant step >= 1 */
static int is_inc(wctx *c, uint32_t id, uint32_t phi, uint64_t *step)
{
    const spv_inst *d = def_of(c, id);
    if (!d || d->op != SpvOpIAdd || d->n != 5) return 0;
    uint32_t o = d->w[2] == phi ? d->w[3] : d->w[3] == phi ? d->w[2] : 0;
    return o && const_val(c, o, step) && *step >= 1 && *step < 0x80000000u;
}

/* A loop counter (phi of a constant start and itself plus a constant step) at the current access:
 * the largest value a loop test on a constant bound lets through, when that test's edge dominates
 * the access. Signed tests also need the counter never negative: start >= 0 and every step taken
 * under the test (the back edge's block dominated by it), bound + step < 2^31. */
static uint64_t phi_bound(wctx *c, const spv_inst *phi)
{
    if (phi->n != 7 || !c->fn || !c->dom_ok) return UNK;
    uint32_t pid = phi->w[1];
    uint64_t c0 = 0, step = 0;
    uint32_t inc_parent = 0;
    int found = 0;
    for (int k = 0; k < 2 && !found; k++) {
        uint32_t v = phi->w[2 + 2 * k], ov = phi->w[2 + 2 * (1 - k)];
        if (const_val(c, v, &c0) && c0 < 0x80000000u && is_inc(c, ov, pid, &step)) inc_parent = phi->w[3 + 2 * (1 - k)], found = 1;
    }
    if (!found || c->cur_label >= c->bound) return UNK;
    int ab = c->blk_of[c->cur_label];
    int ib = inc_parent < c->bound ? c->blk_of[inc_parent] : -1;
    uint64_t best = UNK;
    for (uint32_t b = 0; b < c->nb; b++) {
        const spv_inst *t = &c->m->ins[c->term[b]];
        if (t->op != SpvOpBranchConditional || t->w[1] == t->w[2]) continue;
        const spv_inst *cmp = def_of(c, t->w[0]);
        if (!cmp || cmp->n != 5 || cmp->op < OP_UGT || cmp->op > OP_SLE) continue;
        uint16_t op = cmp->op;
        uint64_t k;
        if (cmp->w[2] == pid && const_val(c, cmp->w[3], &k)) {
        } else if (cmp->w[3] == pid && const_val(c, cmp->w[2], &k)) {
            /* k op v: swapped to v op' k */
            static const uint16_t sw[8] = {OP_ULT, OP_SLT, OP_ULE, OP_SLE, OP_UGT, OP_SGT, OP_UGE, OP_SGE};
            op = sw[op - OP_UGT];
        } else
            continue;
        int is_signed = op == OP_SGT || op == OP_SGE || op == OP_SLT || op == OP_SLE;
        if (k > 0xffffffffu || (is_signed && k >= 0x80000000u)) continue;
        uint32_t edge;
        uint64_t B;
        switch (op) {
        case OP_ULT: case OP_SLT: if (!k) continue; edge = t->w[1], B = k - 1; break;
        case OP_ULE: case OP_SLE: edge = t->w[1], B = k; break;
        case OP_UGT: case OP_SGT: edge = t->w[2], B = k; break; /* not (v > k) */
        default: if (!k) continue; edge = t->w[2], B = k - 1; break; /* not (v >= k) */
        }
        int eb = edge < c->bound ? c->blk_of[edge] : -1;
        if (eb < 0 || c->npred[eb] != 1 || !dominates(c, eb, ab)) continue;
        if (is_signed && (ib < 0 || !dominates(c, eb, ib) || B + step >= 0x80000000u)) continue;
        if (B < best) best = B;
    }
    return best;
}

static uint64_t maxval(wctx *c, uint32_t id, int depth, int *dep)
{
    if (id >= c->bound || depth > 12) return UNK;
    if (c->memo_set[id]) return c->memo[id];
    const spv_inst *d = def_of(c, id);
    if (!d) return UNK;
    int my = 0;
    uint64_t r = UNK, a, b, k;
    switch (d->op) {
    case SpvOpConstant:
        if (const_val(c, id, &k) && int_width(c, d->w[0]) == 32) r = k;
        break;
    case SpvOpLoad:
        if (d->n < 4) break;
        if (c->lidx && d->w[2] == c->lidx && c->wg > 0) r = (uint64_t)c->wg - 1;
        else if (c->lid) {
            const spv_inst *p = def_of(c, d->w[2]);
            if (p && (p->op == SpvOpAccessChain || p->op == SpvOpInBoundsAccessChain) && p->n == 5 && p->w[2] == c->lid &&
                const_val(c, p->w[3], &k) && k < 3 && c->loc[k] > 0)
                r = (uint64_t)c->loc[k] - 1;
        }
        break;
    case SpvOpCompositeExtract:
        if (d->n == 5 && c->lid && d->w[3] < 3 && c->loc[d->w[3]] > 0) {
            const spv_inst *l = def_of(c, d->w[2]);
            if (l && l->op == SpvOpLoad && l->n >= 4 && l->w[2] == c->lid) r = (uint64_t)c->loc[d->w[3]] - 1;
        }
        break;
    case SpvOpIAdd:
        a = maxval(c, d->w[2], depth + 1, &my), b = maxval(c, d->w[3], depth + 1, &my);
        if (a != UNK && b != UNK && a + b <= 0xffffffffu) r = a + b;
        break;
    case OP_IMUL:
        a = maxval(c, d->w[2], depth + 1, &my), b = maxval(c, d->w[3], depth + 1, &my);
        if (a != UNK && b != UNK && (a == 0 || b <= 0xffffffffu / a)) r = a * b;
        break;
    case OP_SHL:
        a = maxval(c, d->w[2], depth + 1, &my);
        if (a != UNK && const_val(c, d->w[3], &k) && k < 32 && (a << k) <= 0xffffffffu) r = a << k;
        break;
    case OP_SHR:
        if (const_val(c, d->w[3], &k) && k < 32) {
            a = maxval(c, d->w[2], depth + 1, &my);
            r = (a == UNK ? 0xffffffffu : a) >> k;
        }
        break;
    case OP_AND:
        a = maxval(c, d->w[2], depth + 1, &my), b = maxval(c, d->w[3], depth + 1, &my);
        r = a < b ? a : b;
        break;
    case OP_UDIV:
        if (const_val(c, d->w[3], &k) && k >= 1) {
            a = maxval(c, d->w[2], depth + 1, &my);
            r = (a == UNK ? 0xffffffffu : a) / k;
        }
        break;
    case OP_UMOD:
        if (const_val(c, d->w[3], &k) && k >= 1) {
            a = maxval(c, d->w[2], depth + 1, &my);
            r = a < k - 1 ? a : k - 1;
        }
        break;
    case OP_BITCAST:
    case OP_COPY_OBJECT:
        if (int_width(c, d->w[0]) == 32) {
            const spv_inst *s = def_of(c, d->w[2]);
            if (s && int_width(c, s->w[0]) == 32) r = maxval(c, d->w[2], depth + 1, &my);
        }
        break;
    case OP_SELECT:
        a = maxval(c, d->w[3], depth + 1, &my), b = maxval(c, d->w[4], depth + 1, &my);
        if (a != UNK && b != UNK) r = a > b ? a : b;
        break;
    case SpvOpExtInst: /* GLSL.std.450 UMin (this pass's own bound: a second run finds it in range) */
        if (d->n == 7 && c->glsl && d->w[2] == c->glsl && d->w[3] == GLSL_UMIN && int_width(c, d->w[0]) == 32) {
            a = maxval(c, d->w[4], depth + 1, &my), b = maxval(c, d->w[5], depth + 1, &my);
            r = a < b ? a : b;
        }
        break;
    case OP_PHI:
        my = 1; /* depends on where it is used */
        r = phi_bound(c, d);
        break;
    default:
        break;
    }
    if (my) *dep = 1;
    else c->memo_set[id] = 1, c->memo[id] = r;
    return r;
}

/* ---- id operands of an instruction (literal words left out where they can be told apart) ---- */

static unsigned id_ops(const spv_inst *in, uint32_t *pos, unsigned max)
{
    unsigned n = 0, from = 0, to = in->n - 1;
    switch (in->op) {
    case SpvOpLoad: if (in->n >= 4) pos[n++] = 2; return n;
    case SpvOpStore: case OP_COPY_MEMORY: if (in->n >= 3) pos[n++] = 0, pos[n++] = 1; return n;
    case OP_COPY_MEMORY_SIZED: if (in->n >= 4) pos[n++] = 0, pos[n++] = 1, pos[n++] = 2; return n;
    case SpvOpCompositeExtract: if (in->n >= 4) pos[n++] = 2; return n;
    case SpvOpCompositeInsert: case OP_VECTOR_SHUFFLE: if (in->n >= 5) pos[n++] = 2, pos[n++] = 3; return n;
    case OP_SWITCH: case SpvOpBranchConditional: case OP_RETURN_VALUE: if (in->n >= 2) pos[n++] = 0; return n;
    case SpvOpExtInst: from = 4; break;
    case SpvOpLabel: case SpvOpBranch: case SpvOpSelectionMerge: case 246 /* LoopMerge */: case SpvOpLine: case SpvOpNoLine:
    case SpvOpFunction: case SpvOpFunctionEnd: case SpvOpFunctionParameter: case SpvOpReturn: case SpvOpKill: case 255:
        return 0;
    case SpvOpVariable: if (in->n >= 5) pos[n++] = 3; return n;
    case OP_ATOMIC_STORE: from = 0; break;
    default: from = spv_result_id(in) ? 2 : 0; break;
    }
    for (unsigned k = from; k < to && n < max; k++) pos[n++] = k;
    return n;
}

static int is_atomic(uint16_t op) { return (op >= OP_ATOMIC_FIRST && op <= OP_ATOMIC_LAST) || op == OP_ATOMIC_FMIN || op == OP_ATOMIC_FMAX || op == OP_ATOMIC_FADD; }

/* Bytes of a type in Workgroup memory (no layout padding counted) */
static uint64_t type_bytes(const wctx *c, uint32_t t, int depth)
{
    const spv_inst *d = def_of(c, t);
    if (!d || depth > 16) return 0;
    uint64_t v;
    switch (d->op) {
    case SpvOpTypeBool: return 4;
    case SpvOpTypeInt: case SpvOpTypeFloat: return d->w[1] / 8;
    case SpvOpTypeVector: return d->w[2] * type_bytes(c, d->w[1], depth + 1);
    case OP_TYPE_MATRIX: return d->w[2] * type_bytes(c, d->w[1], depth + 1);
    case SpvOpTypeArray: return const_val(c, d->w[2], &v) ? v * type_bytes(c, d->w[1], depth + 1) : 0;
    case SpvOpTypeStruct: {
        uint64_t s = 0;
        for (uint32_t k = 1; k < (uint32_t)d->n - 1; k++) s += type_bytes(c, d->w[k], depth + 1);
        return s;
    }
    case SpvOpTypePointer: return 8;
    default: return 0;
    }
}

/* An array length in the type that is not a plain constant (a specialization constant) */
static int spec_length(const wctx *c, uint32_t t, int depth)
{
    const spv_inst *d = def_of(c, t);
    if (!d || depth > 16) return 0;
    if (d->op == SpvOpTypeArray) {
        const spv_inst *l = def_of(c, d->w[2]);
        if (!l || l->op != SpvOpConstant) return 1;
        return spec_length(c, d->w[1], depth + 1);
    }
    if (d->op == SpvOpTypeStruct) {
        for (uint32_t k = 1; k < (uint32_t)d->n - 1; k++)
            if (spec_length(c, d->w[k], depth + 1)) return 1;
    }
    return 0;
}

/* An OpConstant of this integer type and value, found in or added to the globals before `limit` */
static uint32_t const_typed(spv_mod *m, uint32_t type, uint32_t v, uint32_t at)
{
    for (uint32_t i = 0; i < at; i++)
        if (m->ins[i].op == SpvOpConstant && m->ins[i].n == 4 && m->ins[i].w[0] == type && m->ins[i].w[2] == v) return m->ins[i].w[1];
    uint32_t id = spv_new_id(m), ops[3] = {type, id, v};
    spv_insert(m, at, SpvOpConstant, ops, 3);
    return id;
}

static uint32_t find_before(const spv_mod *m, uint32_t at, uint16_t op, const uint32_t *w, unsigned skip, unsigned nw)
{
    /* an instruction of op whose operands after the first `skip` (the result id) match w */
    for (uint32_t i = 0; i < at; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op != op || (unsigned)in->n - 1 != skip + nw) continue;
        if (!memcmp(in->w + skip, w, nw * 4)) return i + 1;
    }
    return 0;
}

static void var_name(const spv_mod *m, uint32_t id, char *out, size_t n)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpName && in->n >= 3 && in->w[0] == id) {
            size_t max = ((size_t)in->n - 2) * 4, k = 0;
            const char *s = (const char *)(in->w + 1);
            while (k < max && k + 1 < n && s[k]) out[k] = s[k], k++;
            out[k] = 0;
            if (k) return;
        }
    }
    snprintf(out, n, "v%u", id);
}

int vkb_spv_wls_guard(const uint32_t *code, size_t size, unsigned flags, unsigned shared_limit, uint32_t **out, size_t *out_size,
                      vkb_wlsguard_stats *st, const char **why)
{
    vkb_wlsguard_stats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof(*st));
    *why = NULL;
    if (!shared_limit) shared_limit = 32768;
    /* the word scan: a Workgroup variable at all? */
    size_t nw = size / 4;
    if (nw < 5 || code[0] != 0x07230203u) return 0;
    int any = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t len = code[i] >> 16, op = code[i] & 0xffff;
        if (!len || i + len > nw) return 0;
        if (op == SpvOpFunction) break;
        if (op == SpvOpVariable && len >= 4 && code[i + 3] == STORAGE_WORKGROUP) any = 1;
        i += len;
    }
    if (!any) return 0;
    spv_mod m;
    if (spv_parse(&m, code, size) < 0) {
        spv_free(&m);
        *why = "not SPIR-V";
        return -1;
    }
    int r = 0;
    wctx c;
    memset(&c, 0, sizeof(c));
    c.m = &m;
    c.bound = m.header[3];
    wls_var *vars = NULL;
    wls_chain *chains = NULL;
    wls_level *levels = NULL;
    int32_t *chain_of = NULL;
    unsigned nv = 0, nc = 0, nl = 0, capc = 0, capl = 0;
    if (c.bound > (1u << 24)) {
        *why = "id bound too large";
        r = -1;
        goto done;
    }
    c.def = malloc((size_t)c.bound * 4);
    c.memo = malloc((size_t)c.bound * 8);
    c.memo_set = calloc(c.bound, 1);
    c.blk_of = malloc((size_t)c.bound * 4);
    chain_of = malloc((size_t)c.bound * 4);
    if (!c.def || !c.memo || !c.memo_set || !c.blk_of || !chain_of) {
        *why = "out of memory";
        r = -1;
        goto done;
    }
    for (uint32_t i = 0; i < c.bound; i++) c.def[i] = -1, c.blk_of[i] = -1, chain_of[i] = -1;
    for (uint32_t i = 0; i < m.count; i++) {
        uint32_t id = spv_result_id(&m.ins[i]);
        if (id && id < c.bound && c.def[id] < 0) c.def[id] = (int32_t)i;
    }
    if (spv_has_capability(&m, CAP_WG_EXPLICIT_LAYOUT)) {
        *why = "WorkgroupMemoryExplicitLayoutKHR";
        r = -1;
        goto done;
    }
    /* the Workgroup variables */
    uint32_t tend = spv_types_end(&m);
    for (uint32_t i = 0; i < tend; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpVariable && in->n >= 4 && in->w[2] == STORAGE_WORKGROUP) nv++;
    }
    vars = calloc(nv ? nv : 1, sizeof(*vars));
    if (!vars) {
        *why = "out of memory";
        r = -1;
        goto done;
    }
    nv = 0;
    uint64_t wg_bytes = 0;
    for (uint32_t i = 0; i < tend; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op != SpvOpVariable || in->n < 4 || in->w[2] != STORAGE_WORKGROUP) continue;
        wls_var *v = &vars[nv++];
        v->id = in->w[1];
        v->ptr = in->w[0];
        v->init = in->n >= 5 ? in->w[3] : 0;
        const spv_inst *p = def_of(&c, v->ptr);
        v->pointee = p && p->op == SpvOpTypePointer ? p->w[2] : 0;
        if (spec_length(&c, v->pointee, 0)) {
            *why = "a Workgroup array with a specialization-constant length";
            r = -1;
            goto done;
        }
        wg_bytes += type_bytes(&c, v->pointee, 0);
        const spv_inst *t = def_of(&c, v->pointee);
        uint64_t len;
        if (t && t->op == SpvOpTypeArray && const_val(&c, t->w[2], &len) && len && len < 0xffffffffu) {
            v->array = 1;
            v->len = (uint32_t)len;
            v->elem = t->w[1];
            v->pad_ok = 1;
            if (v->init) {
                const spv_inst *iv = def_of(&c, v->init);
                if (!iv || (iv->op != OP_CONSTANT_NULL && iv->op != SpvOpConstantComposite)) v->pad_ok = 0;
            }
        }
    }
    st->vars = nv;
    st->wg_bytes = (unsigned)(wg_bytes > 0xffffffffu ? 0xffffffffu : wg_bytes);
    /* one entry point, its workgroup size and invocation-id inputs */
    int entries = 0;
    uint32_t main_fn = 0;
    for (uint32_t i = 0; i < m.count; i++)
        if (m.ins[i].op == SpvOpEntryPoint) entries++, main_fn = m.ins[i].w[1];
    c.wg = c.loc[0] = c.loc[1] = c.loc[2] = -1;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpExecutionMode && in->n >= 6 && in->w[0] == main_fn && in->w[1] == EXEC_LOCAL_SIZE)
            c.loc[0] = in->w[2], c.loc[1] = in->w[3], c.loc[2] = in->w[4];
        if (in->op == SpvOpExecutionModeId && in->n >= 6 && in->w[0] == main_fn && in->w[1] == EXEC_LOCAL_SIZE_ID) {
            uint64_t x, y, z;
            if (const_val(&c, in->w[2], &x) && const_val(&c, in->w[3], &y) && const_val(&c, in->w[4], &z)) c.loc[0] = x, c.loc[1] = y, c.loc[2] = z;
        }
    }
    for (uint32_t i = 0; i < m.count; i++)
        if (m.ins[i].op == SpvOpExtInstImport && m.ins[i].n >= 6 && !memcmp(&m.ins[i].w[1], "GLSL.std.450", 13)) c.glsl = m.ins[i].w[0];
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op != SpvOpDecorate || in->n < 4 || in->w[1] != SpvDecorationBuiltIn) continue;
        if (in->w[2] == BUILTIN_LOCAL_INVOCATION_INDEX) c.lidx = in->w[0];
        if (in->w[2] == BUILTIN_LOCAL_INVOCATION_ID) c.lid = in->w[0];
        if (in->w[2] == BUILTIN_WORKGROUP_SIZE) {
            /* takes precedence over LocalSize; a specialization-constant size: no workgroup-size proofs */
            const spv_inst *d = def_of(&c, in->w[0]);
            uint64_t x, y, z;
            if (d && d->op == SpvOpConstantComposite && d->n == 6 && const_val(&c, d->w[2], &x) && const_val(&c, d->w[3], &y) &&
                const_val(&c, d->w[4], &z))
                c.loc[0] = x, c.loc[1] = y, c.loc[2] = z;
            else
                c.loc[0] = c.loc[1] = c.loc[2] = -1;
        }
    }
    if (c.loc[0] > 0 && c.loc[1] > 0 && c.loc[2] > 0) c.wg = c.loc[0] * c.loc[1] * c.loc[2];
    else c.loc[0] = c.loc[1] = c.loc[2] = -1;
    /* the access chains into Workgroup memory */
    uint32_t fn_start = 0;
    for (uint32_t i = tend; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpFunction) fn_start = i;
        if (in->op == SpvOpLabel) c.cur_label = in->w[0];
        if (in->op == OP_PTR_ACCESS_CHAIN || in->op == OP_IN_BOUNDS_PTR_ACCESS_CHAIN) {
            const spv_inst *pt = def_of(&c, in->w[0]);
            if (pt && pt->op == SpvOpTypePointer && pt->w[1] == STORAGE_WORKGROUP) {
                *why = "an OpPtrAccessChain into Workgroup memory";
                r = -1;
                goto done;
            }
        }
        if ((in->op != SpvOpAccessChain && in->op != SpvOpInBoundsAccessChain) || in->n < 5) continue;
        const spv_inst *bd = def_of(&c, in->w[2]);
        const spv_inst *pt = bd ? def_of(&c, bd->w[0]) : NULL;
        if (!pt || pt->op != SpvOpTypePointer || pt->w[1] != STORAGE_WORKGROUP) continue;
        int var = -1;
        for (unsigned k = 0; k < nv; k++)
            if (vars[k].id == in->w[2]) var = (int)k;
        uint8_t kind = var >= 0 ? 0 : (bd->op == SpvOpAccessChain || bd->op == SpvOpInBoundsAccessChain) ? 1 : 2;
        if (entries != 1) {
            *why = "several entry points";
            r = -1;
            goto done;
        }
        uint32_t t = pt->w[2], first = nl;
        int lvl0 = 1, have_dom = -1;
        for (uint32_t k = 3; k < (uint32_t)in->n - 1; k++, lvl0 = 0) {
            const spv_inst *td = def_of(&c, t);
            if (!td) break;
            uint32_t idx = in->w[k];
            if (td->op == SpvOpTypeArray) {
                uint64_t len, v;
                if (!const_val(&c, td->w[2], &len) || !len || len > 0xffffffffu) break;
                if (nl == capl) {
                    capl = capl ? capl * 2 : 256;
                    wls_level *nlv = realloc(levels, capl * sizeof(*nlv));
                    if (!nlv) {
                        *why = "out of memory";
                        r = -1;
                        goto done;
                    }
                    levels = nlv;
                }
                wls_level *L = &levels[nl++];
                memset(L, 0, sizeof(*L));
                L->pos = k, L->idx = idx, L->len = (uint32_t)len, L->outer = lvl0 && kind != 1;
                const spv_inst *id_def = def_of(&c, idx);
                L->type = id_def ? id_def->w[0] : 0;
                if (const_val(&c, idx, &v)) {
                    L->need = v >= len;
                } else if (int_width(&c, L->type) != 32) {
                    L->need = 2;
                } else {
                    if (have_dom < 0) have_dom = dom_build(&c, fn_start);
                    int dep = 0;
                    uint64_t mv = maxval(&c, idx, 0, &dep);
                    L->need = mv > len - 1;
                    L->proof = !L->need;
                }
                t = td->w[1];
            } else if (td->op == SpvOpTypeStruct) {
                uint64_t v;
                if (!const_val(&c, idx, &v) || v + 2 >= td->n) break;
                t = td->w[1 + v];
            } else if (td->op == SpvOpTypeVector || td->op == OP_TYPE_MATRIX) {
                t = td->w[1];
            } else
                break;
        }
        if (nl == first) continue;
        if (nc == capc) {
            capc = capc ? capc * 2 : 128;
            wls_chain *ncv = realloc(chains, capc * sizeof(*ncv));
            if (!ncv) {
                *why = "out of memory";
                r = -1;
                goto done;
            }
            chains = ncv;
        }
        wls_chain *ch = &chains[nc];
        memset(ch, 0, sizeof(*ch));
        ch->id = in->w[1], ch->var = var, ch->kind = kind, ch->first = first, ch->n = nl - first;
        if (ch->id < c.bound) chain_of[ch->id] = (int32_t)nc;
        nc++;
    }
    /* uses: of the chains (loads, stores, atomics, anything else) and of the variables other than as a chain's base */
    for (uint32_t i = tend; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        uint32_t pos[64];
        unsigned np = id_ops(in, pos, 64);
        for (unsigned j = 0; j < np; j++) {
            uint32_t id = in->w[pos[j]];
            if (id >= c.bound) continue;
            int ci = chain_of[id];
            if (ci >= 0) {
                wls_chain *ch = &chains[ci];
                if (in->op == SpvOpLoad && pos[j] == 2) ch->loads++;
                else if (in->op == SpvOpStore && pos[j] == 0) ch->stores++;
                else if (is_atomic(in->op) && pos[j] == (in->op == OP_ATOMIC_STORE ? 0u : 2u)) ch->atomics++;
                else ch->other++;
            }
            for (unsigned k = 0; k < nv; k++) {
                if (vars[k].id != id) continue;
                int chain_base = (in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && pos[j] == 2 && in->n >= 5;
                if (!chain_base) vars[k].pad_ok = 0;
            }
        }
    }
    /* which variables are padded */
    uint64_t pad_bytes = 0;
    for (unsigned q = 0; q < nc; q++) {
        wls_chain *ch = &chains[q];
        if (ch->var < 0) continue;
        for (uint32_t j = 0; j < ch->n; j++)
            if (levels[ch->first + j].outer && levels[ch->first + j].need == 1) vars[ch->var].outer_uses++;
    }
    for (unsigned k = 0; k < nv; k++)
        if (vars[k].array && vars[k].pad_ok && vars[k].outer_uses) {
            vars[k].wants_pad = 1;
            pad_bytes += type_bytes(&c, vars[k].elem, 0);
        }
    if (pad_bytes && wg_bytes + pad_bytes > shared_limit) st->size_fallback = 1;
    for (unsigned k = 0; k < nv; k++) vars[k].padded = vars[k].wants_pad && !st->size_fallback;
    /* each chain: the bounds */
    for (unsigned q = 0; q < nc; q++) {
        wls_chain *ch = &chains[q];
        int needed = 0, left = 0, proof = 0;
        int loads_only = ch->loads && !ch->stores && !ch->atomics && !ch->other;
        for (uint32_t j = 0; j < ch->n; j++) {
            wls_level *L = &levels[ch->first + j];
            proof |= L->proof;
            if (!L->need) continue;
            needed = 1;
            if (L->need == 2) {
                left = 1;
                st->idx64++;
                continue;
            }
            if (!L->outer) {
                L->bound = L->len - 1;
            } else if (ch->kind == 0 && vars[ch->var].padded) {
                L->bound = L->len; /* the pad element */
            } else if (loads_only) {
                L->bound = L->len - 1;
            } else {
                left = 1;
                continue;
            }
            L->need = 3; /* a UMin is placed */
            ch->umins++;
            st->umins++;
        }
        st->total++;
        if (!needed) {
            ch->status = 0;
            st->skipped++;
            if (proof) st->skip_proof++;
            else st->skip_const++;
        } else if (left) {
            ch->status = 2;
            st->unguarded++;
        } else {
            ch->status = 1;
            st->bounded++;
            st->loads += ch->loads, st->stores += ch->stores, st->atomics += ch->atomics;
        }
    }
    /* the padded variables, for the log */
    size_t pl = 0;
    for (unsigned k = 0; k < nv; k++) {
        if (!vars[k].padded) continue;
        st->vars_padded++;
        char nm[40], one[80];
        var_name(&m, vars[k].id, nm, sizeof(nm));
        int n = snprintf(one, sizeof(one), "%s%s[%u]->%u", pl ? " " : "", nm, vars[k].len, vars[k].len + 1);
        if (pl + (size_t)n + 4 < sizeof(st->padded)) {
            memcpy(st->padded + pl, one, (size_t)n + 1);
            pl += (size_t)n;
        } else if (pl + 4 < sizeof(st->padded) && !strstr(st->padded, "...")) {
            memcpy(st->padded + pl, " ...", 5);
            pl += 4;
        }
    }
    if (!st->umins || (flags & VKB_WLS_AUDIT)) goto done; /* r = 0 */
    /* the edit: the import, the bound constants, then the padded variables, then the UMins */
    uint32_t glsl = spv_glsl_std450(&m);
    for (unsigned q = 0; q < nc; q++)
        for (uint32_t j = 0; j < chains[q].n; j++) {
            wls_level *L = &levels[chains[q].first + j];
            if (L->need == 3) L->cid = const_typed(&m, L->type, L->bound, spv_types_end(&m));
        }
    for (unsigned k = 0; k < nv; k++) {
        wls_var *v = &vars[k];
        if (!v->padded) continue;
        int vi = -1;
        for (uint32_t i = 0; i < spv_types_end(&m); i++)
            if (m.ins[i].op == SpvOpVariable && m.ins[i].w[1] == v->id) vi = (int)i;
        if (vi < 0) {
            m.err = 1;
            break;
        }
        uint32_t at = (uint32_t)vi;
        /* the new length (the old length's type), the array, its pointer: found before the variable or made just before it */
        int ad = spv_find_def(&m, v->pointee);
        int ld = ad >= 0 ? spv_find_def(&m, m.ins[ad].w[2]) : -1;
        if (ld < 0) {
            m.err = 1;
            break;
        }
        uint32_t lt = m.ins[ld].w[0];
        uint32_t before = m.count;
        uint32_t nlen = const_typed(&m, lt, v->len + 1, at);
        at += m.count - before;
        uint32_t arr = 0;
        for (uint32_t i = 0; i < at; i++) {
            const spv_inst *in = &m.ins[i];
            if (in->op == SpvOpTypeArray && in->n == 4 && in->w[1] == v->elem && in->w[2] == nlen && spv_get_decoration(&m, in->w[0], 6) < 0) {
                arr = in->w[0];
                break;
            }
        }
        if (!arr) {
            arr = spv_new_id(&m);
            uint32_t ops[3] = {arr, v->elem, nlen};
            spv_insert(&m, at++, SpvOpTypeArray, ops, 3);
        }
        uint32_t pw[2] = {STORAGE_WORKGROUP, arr}, ptr;
        uint32_t f = find_before(&m, at, SpvOpTypePointer, pw, 1, 2);
        if (f) ptr = m.ins[f - 1].w[0];
        else {
            ptr = spv_new_id(&m);
            uint32_t ops[3] = {ptr, STORAGE_WORKGROUP, arr};
            spv_insert(&m, at++, SpvOpTypePointer, ops, 3);
        }
        uint32_t ninit = 0;
        if (v->init) {
            int id_ = spv_find_def(&m, v->init);
            if (id_ < 0) {
                m.err = 1;
                break;
            }
            if (m.ins[id_].op == OP_CONSTANT_NULL) {
                ninit = spv_new_id(&m);
                uint32_t ops[2] = {arr, ninit};
                spv_insert(&m, at++, OP_CONSTANT_NULL, ops, 2);
            } else {
                uint32_t enull = 0;
                for (uint32_t i = 0; i < at && !enull; i++)
                    if (m.ins[i].op == OP_CONSTANT_NULL && m.ins[i].n == 3 && m.ins[i].w[0] == v->elem) enull = m.ins[i].w[1];
                if (!enull) {
                    enull = spv_new_id(&m);
                    uint32_t ops[2] = {v->elem, enull};
                    spv_insert(&m, at++, OP_CONSTANT_NULL, ops, 2);
                }
                id_ = spv_find_def(&m, v->init);
                const spv_inst *old = &m.ins[id_];
                uint32_t no = old->n - 1; /* type, id, constituents */
                uint32_t *ops = malloc(((size_t)no + 1) * 4);
                if (!ops) {
                    m.err = 1;
                    break;
                }
                memcpy(ops, old->w, (size_t)no * 4);
                ninit = spv_new_id(&m);
                ops[0] = arr, ops[1] = ninit, ops[no] = enull;
                spv_insert(&m, at++, SpvOpConstantComposite, ops, (uint16_t)(no + 1));
                free(ops);
            }
        }
        spv_inst *var = &m.ins[at];
        if (var->op != SpvOpVariable || var->w[1] != v->id) {
            m.err = 1;
            break;
        }
        var->w[0] = ptr;
        if (ninit) var->w[3] = ninit;
    }
    /* the UMins, before each chain */
    for (uint32_t i = spv_types_end(&m); i < m.count && !m.err; i++) {
        spv_inst *in = &m.ins[i];
        if ((in->op != SpvOpAccessChain && in->op != SpvOpInBoundsAccessChain) || in->n < 5 || in->w[1] >= c.bound) continue;
        int ci = chain_of[in->w[1]];
        if (ci < 0 || !chains[ci].umins) continue;
        wls_chain *ch = &chains[ci];
        for (uint32_t j = 0; j < ch->n; j++) {
            wls_level *L = &levels[ch->first + j];
            if (L->need != 3) continue;
            uint32_t nid = spv_new_id(&m);
            uint32_t ops[6] = {L->type, nid, glsl, GLSL_UMIN, L->idx, L->cid};
            spv_insert(&m, i++, SpvOpExtInst, ops, 6);
            m.ins[i].w[L->pos] = nid;
        }
    }
    if (m.err) {
        *why = "out of memory or a malformed module";
        r = -1;
        goto done;
    }
    *out_size = spv_write(&m, out);
    r = *out_size ? 1 : -1;
    if (r < 0) *why = "could not write the module";
done:
    for (uint32_t k = 0; k < c.nb; k++) c.blk_of[c.labels[k]] = -1;
    dom_free(&c);
    free(c.def), free(c.memo), free(c.memo_set), free(c.blk_of);
    free(chain_of), free(vars), free(chains), free(levels);
    spv_free(&m);
    return r;
}

void vkb_wlsguard_line(const vkb_wlsguard_stats *st, char *buf, size_t n)
{
    snprintf(buf, n,
             "%u of %u Workgroup array accesses bounded (%u loads, %u stores, %u atomics), %u skipped as provably in range "
             "(%u constant, %u by invocation id or loop), %u unguarded (%u 64-bit), vars padded: %s%s",
             st->bounded, st->total, st->loads, st->stores, st->atomics, st->skipped, st->skip_const, st->skip_proof, st->unguarded,
             st->idx64, st->vars_padded ? st->padded : "none", st->size_fallback ? " (shared-memory limit: loads clamped to N-1 instead)" : "");
}
