/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * See spirv_inline.h.
 */
#include "spirv_inline.h"

#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

#include "spirv_opclass.inc"

enum { OP_FUNCTION_CALL = 57, OP_PHI = 245, OP_LOOP_MERGE = 246, OP_RETURN_VALUE = 254, OP_COPY_OBJECT = 83, OP_SWITCH = 251,
       OP_UNREACHABLE = 255, OP_FN_END = 56 };
#define MAX_CALLS 512

/* The function-body instructions this pass knows how to copy (their id and literal operands are known below). */
static int known_op(uint16_t op)
{
    if (op == 1 || op == 12 || (op >= 57 && op <= 62) || (op >= 65 && op <= 67) || op == 70 || (op >= 79 && op <= 84) || op == 86) return 1;
    if ((op >= 87 && op <= 100) || (op >= 103 && op <= 107)) return 1; /* image sampling, fetch, gather, read, write, queries */
    if ((op >= 109 && op <= 116) || op == 124 || (op >= 126 && op <= 148) || (op >= 154 && op <= 157)) return 1;
    if ((op >= 164 && op <= 191) || (op >= 194 && op <= 205) || (op >= 207 && op <= 215) || op == 224 || op == 225) return 1;
    if ((op >= 227 && op <= 242) || op == OP_PHI || op == OP_LOOP_MERGE || (op >= 247 && op <= 250) || (op >= 252 && op <= 255)) return 1;
    return op == 4416 || op == 8 || op == 317;
}

/* Whether operand word k (w[k], after the opcode word) is an id (also the result type and result id). */
static int is_id(uint16_t op, uint32_t k)
{
    switch (op) {
    case 12: return k != 3;                  /* ExtInst: the instruction number */
    case 79: return k < 4;                   /* VectorShuffle: components */
    case 81: return k < 3;                   /* CompositeExtract: indexes */
    case 82: return k < 4;                   /* CompositeInsert */
    case 61: return k < 3;                   /* Load: memory access */
    case 62: return k < 2;                   /* Store */
    case 59: return k != 2;                  /* Variable: storage class */
    case 87: case 88: case 91: case 92: case 95: case 98: return k != 4; /* image operands mask; the ids after it */
    case 89: case 90: case 93: case 94: case 96: case 97: return k != 5;
    case 99: return k != 3;                  /* ImageWrite */
    case OP_LOOP_MERGE: return k < 2;
    case 247: return k < 1;
    case 250: return k < 3;
    default: return 1;
    }
}

typedef struct {
    spv_mod m;
    const char *why;
    uint32_t bound0;
    uint8_t *qual; /* by function id: takes a UniformConstant pointer parameter (or, with all: any function but an entry point) */
    int all;       /* vkb_spv_inline_all: every function called is inlined (the compile-timeout fallback, server_guard.c FB_INLINE) */
} ictx;

static int def_idx(const spv_mod *m, uint32_t id) { return spv_find_def(m, id); }

static int is_uc_pointer(const spv_mod *m, uint32_t type)
{
    int d = def_idx(m, type);
    return d >= 0 && m->ins[d].op == SpvOpTypePointer && m->ins[d].w[1] == 0 /* UniformConstant */;
}

static void mark_qualifying(ictx *c)
{
    spv_mod *m = &c->m;
    if (c->all) { /* every function but the entry points */
        for (uint32_t i = 0; i < m->count; i++)
            if (m->ins[i].op == SpvOpFunction && m->ins[i].w[1] < c->bound0) c->qual[m->ins[i].w[1]] = 1;
        for (uint32_t i = 0; i < m->count; i++)
            if (m->ins[i].op == 15 /* OpEntryPoint */ && m->ins[i].n >= 2 && m->ins[i].w[1] < c->bound0) c->qual[m->ins[i].w[1]] = 0;
        return;
    }
    for (uint32_t i = 0; i < m->count; i++) {
        if (m->ins[i].op != SpvOpFunction) continue;
        uint32_t fid = m->ins[i].w[1];
        for (uint32_t j = i + 1; j < m->count && m->ins[j].op == SpvOpFunctionParameter; j++)
            if (is_uc_pointer(m, m->ins[j].w[0]) && fid < c->bound0) c->qual[fid] = 1;
    }
}

typedef struct {
    spv_mod t;                 /* the clone, as a module of its own */
    uint32_t *vars;            /* hoisted variables: type, id */
    unsigned nvars, capvars;
    uint32_t *ret; /* return values and their blocks, in pairs */
    unsigned nret, capret;
} clone_out;

static int add2(uint32_t **a, unsigned *n, unsigned *cap, uint32_t x, uint32_t y)
{
    if (*n + 2 > *cap) {
        unsigned nc = *cap ? *cap * 2 : 16;
        uint32_t *p = realloc(*a, nc * sizeof(uint32_t));
        if (!p) return -1;
        *a = p, *cap = nc;
    }
    (*a)[(*n)++] = x;
    (*a)[(*n)++] = y;
    return 0;
}

static void emit(clone_out *o, uint16_t op, const uint32_t *w, uint16_t n) { spv_insert(&o->t, o->t.count, op, w, n); }

/* Inlines the call at instruction index ci. 1: done, -1: not possible (c->why). */
static int inline_at(ictx *c, uint32_t ci)
{
    spv_mod *m = &c->m;
    const spv_inst *call = &m->ins[ci];
    uint32_t callee_id = call->w[2];
    int fs = -1, lb = -1, tb = -1, cs = -1, ce = -1;
    for (int i = (int)ci; i >= 0; i--) {
        if (lb < 0 && m->ins[i].op == SpvOpLabel) lb = i;
        if (m->ins[i].op == SpvOpFunction) { fs = i; break; }
    }
    for (uint32_t i = ci + 1; i < m->count; i++) {
        uint16_t op = m->ins[i].op;
        if (op == OP_LOOP_MERGE) { c->why = "a call in a loop header block"; return -1; }
        if ((op >= 249 && op <= 255) || op == 4416) { tb = (int)i; break; }
    }
    for (uint32_t i = 0; i < m->count; i++)
        if (m->ins[i].op == SpvOpFunction && m->ins[i].w[1] == callee_id) { cs = (int)i; break; }
    if (fs < 0 || lb < 0 || tb < 0 || cs < 0) { c->why = "a call outside a block, or an unknown callee"; return -1; }
    for (int i = cs; i < (int)m->count; i++)
        if (m->ins[i].op == OP_FN_END) { ce = i; break; }
    if (ce < 0) { c->why = "a function without its end"; return -1; }
    /* the callee: parameters, then blocks */
    uint32_t nparam = 0;
    int fl = -1;
    for (int i = cs + 1; i < ce; i++) {
        if (m->ins[i].op == SpvOpFunctionParameter) nparam++;
        else if (m->ins[i].op == SpvOpLabel) { fl = i; break; }
    }
    if (fl < 0 || call->n < 4 || (uint32_t)(call->n - 4) != nparam) { c->why = "a call whose arguments do not match the callee"; return -1; }
    unsigned nret = 0, loops = 0;
    for (int i = fl; i < ce; i++) {
        uint16_t op = m->ins[i].op;
        if (!known_op(op)) { c->why = "an instruction the pass does not copy"; return -1; }
        if (op == OP_SWITCH) { c->why = "OpSwitch in a callee"; return -1; }
        if (op == SpvOpReturn || op == OP_RETURN_VALUE) nret++;
        if (op == OP_LOOP_MERGE) loops++;
    }
    int last_op = m->ins[ce - 1].op;
    int simple = nret == 1 && (last_op == SpvOpReturn || last_op == OP_RETURN_VALUE);
    if (!nret) { c->why = "a callee that never returns"; return -1; }
    if (!simple && loops) { c->why = "a callee with several returns and loops"; return -1; }
    int dcall_t = def_idx(m, call->w[0]);
    int has_value = dcall_t >= 0 && m->ins[dcall_t].op != 19 /* OpTypeVoid */;

    uint32_t *map = calloc(c->bound0 + 1, sizeof(uint32_t));
    if (!map) { c->why = "out of memory"; return -1; }
    uint32_t pi = 0;
    for (int i = cs + 1; i < fl; i++)
        if (m->ins[i].op == SpvOpFunctionParameter) map[m->ins[i].w[1]] = call->w[3 + pi++];
    /* new ids for everything the callee defines */
    for (int i = fl; i < ce; i++) {
        const spv_inst *in = &m->ins[i];
        int cls = in->op == SpvOpLabel ? 1 : spv_op_class(in->op);
        uint32_t d = cls == 1 ? in->w[0] : cls == 2 ? in->w[1] : 0;
        if (in->op == SpvOpVariable) d = in->w[1];
        if (d && d < c->bound0) map[d] = spv_new_id(m);
    }
#define MAPID(x) (((x) < c->bound0 && map[(x)]) ? map[(x)] : (x))
    uint32_t tail = spv_new_id(m), lh = 0, lc = 0;
    if (!simple) lh = spv_new_id(m), lc = spv_new_id(m);
    uint32_t label_b = m->ins[lb].w[0];
    uint32_t entry = MAPID(m->ins[fl].w[0]);

    clone_out o;
    memset(&o, 0, sizeof(o));
    uint32_t w[64];
    w[0] = simple ? entry : lh;
    emit(&o, SpvOpBranch, w, 1);
    if (!simple) {
        w[0] = lh;
        emit(&o, SpvOpLabel, w, 1);
        w[0] = tail, w[1] = lc, w[2] = 0;
        emit(&o, OP_LOOP_MERGE, w, 3);
        w[0] = entry;
        emit(&o, SpvOpBranch, w, 1);
    }
    uint32_t cur = 0;
    int bad = 0;
    for (int i = fl; i < ce && !bad; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == 8 || in->op == 317) continue; /* OpLine, OpNoLine */
        if (in->op == SpvOpLabel) cur = MAPID(in->w[0]);
        if (in->op == SpvOpReturn || in->op == OP_RETURN_VALUE) {
            if (in->op == OP_RETURN_VALUE && add2(&o.ret, &o.nret, &o.capret, MAPID(in->w[0]), cur)) bad = 1;
            w[0] = tail;
            emit(&o, SpvOpBranch, w, 1);
            continue;
        }
        if (in->op == SpvOpVariable) {
            if (in->n > 4 && in->w[3]) {
                w[0] = MAPID(in->w[1]), w[1] = MAPID(in->w[3]);
                if (add2(&o.vars, &o.nvars, &o.capvars, in->w[0], MAPID(in->w[1]))) bad = 1;
                emit(&o, SpvOpStore, w, 2);
            } else if (add2(&o.vars, &o.nvars, &o.capvars, in->w[0], MAPID(in->w[1]))) bad = 1;
            continue;
        }
        if (in->n - 1 > 64) { bad = 1; break; }
        for (uint32_t k = 0; k + 1 < in->n; k++) {
            uint32_t v = in->w[k];
            w[k] = is_id(in->op, k) ? MAPID(v) : v;
        }
        emit(&o, in->op, w, (uint16_t)(in->n - 1));
    }
    if (bad || o.t.err) {
        c->why = "out of memory, or an instruction too long";
        spv_free(&o.t), free(o.vars), free(o.ret), free(map);
        return -1;
    }
    if (!simple) {
        w[0] = lc;
        emit(&o, SpvOpLabel, w, 1);
        w[0] = lh;
        emit(&o, SpvOpBranch, w, 1);
    }
    w[0] = tail;
    emit(&o, SpvOpLabel, w, 1);
    if (has_value && o.nret >= 2) {
        uint32_t pw[2 + 2 * 16];
        pw[0] = call->w[0], pw[1] = call->w[1];
        unsigned n = 2;
        for (unsigned r = 0; r + 1 < o.nret && n + 2 <= sizeof(pw) / 4; r += 2) pw[n++] = o.ret[r], pw[n++] = o.ret[r + 1];
        emit(&o, OP_PHI, pw, (uint16_t)n);
    } else if (has_value) {
        w[0] = call->w[0], w[1] = call->w[1], w[2] = o.nret ? o.ret[0] : 0;
        emit(&o, OP_COPY_OBJECT, w, 3);
    }
    /* phis that took this block as a predecessor now take the tail (it holds the branches that leave) */
    int fe = -1;
    for (uint32_t i = (uint32_t)fs; i < m->count; i++)
        if (m->ins[i].op == OP_FN_END) { fe = (int)i; break; }
    for (int i = fs; i < fe; i++)
        if (m->ins[i].op == OP_PHI)
            for (uint32_t k = 3; k < m->ins[i].n - 1u; k += 2)
                if (m->ins[i].w[k] == label_b) m->ins[i].w[k] = tail;
    /* decorations of what was cloned (RelaxedPrecision and such) */
    uint32_t ndec = m->count;
    uint32_t *dec = malloc((size_t)(ndec ? ndec : 1) * 3 * sizeof(uint32_t));
    unsigned nd = 0;
    if (!dec) { c->why = "out of memory"; spv_free(&o.t), free(o.vars), free(o.ret), free(map); return -1; }
    for (uint32_t i = 0; i < (uint32_t)fs; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 3 && in->w[0] < c->bound0 && map[in->w[0]]) {
            int is_param = 0;
            for (int j = cs + 1; j < fl; j++)
                if (m->ins[j].op == SpvOpFunctionParameter && m->ins[j].w[1] == in->w[0]) is_param = 1;
            if (!is_param && in->n <= 4 && !(in->w[1] == 34 || in->w[1] == 33)) {
                dec[nd * 3] = map[in->w[0]], dec[nd * 3 + 1] = in->w[1], dec[nd * 3 + 2] = in->n > 3 ? in->w[2] : 0;
                dec[nd * 3 + 2] |= (uint32_t)(in->n - 1) << 28; /* word count kept in the top bits for the insert below (small) */
                nd++;
            }
        }
    }
    /* splice: the call becomes the clone */
    spv_remove(m, ci);
    for (uint32_t i = 0; i < o.t.count; i++) spv_insert(m, ci + i, o.t.ins[i].op, o.t.ins[i].w, (uint16_t)(o.t.ins[i].n - 1));
    /* hoisted variables: the caller's first block, after its variables */
    if (o.nvars) {
        uint32_t at = 0;
        for (uint32_t i = (uint32_t)fs; i < m->count; i++)
            if (m->ins[i].op == SpvOpLabel) {
                at = i + 1;
                while (at < m->count && m->ins[at].op == SpvOpVariable) at++;
                break;
            }
        for (unsigned v = 0; v < o.nvars; v += 2) {
            uint32_t vw[3] = {o.vars[v], o.vars[v + 1], SpvStorageClassFunction};
            spv_insert(m, at++, SpvOpVariable, vw, 3);
        }
    }
    for (unsigned d = 0; d < nd; d++) {
        uint32_t cnt = dec[d * 3 + 2] >> 28, dw[3] = {dec[d * 3], dec[d * 3 + 1], dec[d * 3 + 2] & 0x0fffffffu};
        spv_insert(m, spv_annotations_end(m), SpvOpDecorate, dw, (uint16_t)cnt);
    }
    int err = m->err;
    free(dec), spv_free(&o.t), free(o.vars), free(o.ret), free(map);
    if (err) { c->why = "out of memory"; return -1; }
    return 1;
}

/* Removes function fid and every name/decoration of what it defined. */
static void drop_function(ictx *c, uint32_t fid)
{
    spv_mod *m = &c->m;
    int fs = -1, fe = -1;
    for (uint32_t i = 0; i < m->count; i++)
        if (m->ins[i].op == SpvOpFunction && m->ins[i].w[1] == fid) { fs = (int)i; break; }
    if (fs < 0) return;
    for (uint32_t i = (uint32_t)fs; i < m->count; i++)
        if (m->ins[i].op == OP_FN_END) { fe = (int)i; break; }
    if (fe < 0) return;
    uint32_t cap = 0, n = 0, *ids = NULL;
    for (int i = fs; i <= fe; i++) {
        uint32_t d = m->ins[i].op == SpvOpLabel ? m->ins[i].w[0] : spv_result_id(&m->ins[i]);
        if (m->ins[i].op == SpvOpFunction || m->ins[i].op == SpvOpFunctionParameter) d = m->ins[i].w[1];
        if (!d) continue;
        if (n == cap) {
            uint32_t *p = realloc(ids, (cap ? cap * 2 : 64) * sizeof(uint32_t));
            if (!p) { free(ids); return; }
            ids = p, cap = cap ? cap * 2 : 64;
        }
        ids[n++] = d;
    }
    for (int i = fe; i >= fs; i--) spv_remove(m, (uint32_t)i);
    for (int i = fs - 1; i >= 0; i--) {
        uint16_t op = m->ins[i].op;
        if ((op == SpvOpName || op == SpvOpDecorate || op == SpvOpDecorateId || op == SpvOpDecorateString) && m->ins[i].n > 1) {
            uint32_t t = m->ins[i].w[0];
            for (uint32_t k = 0; k < n; k++)
                if (ids[k] == t) { spv_remove(m, (uint32_t)i); break; }
        }
    }
    free(ids);
}

static int inline_mode(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *calls, unsigned *funcs, const char **why,
                       int all)
{
    ictx c;
    memset(&c, 0, sizeof(c));
    c.all = all;
    *calls = *funcs = 0;
    if (spv_parse(&c.m, code, size) != 0) { *why = "the module does not parse"; spv_free(&c.m); return -1; }
    c.bound0 = c.m.header[3];
    c.qual = calloc(c.bound0 + 1, 1);
    if (!c.qual || c.bound0 > (1u << 22)) { free(c.qual); spv_free(&c.m); *why = "out of memory"; return -1; }
    mark_qualifying(&c);
    int rc = 0;
    for (unsigned iter = 0; iter < MAX_CALLS + 1; iter++) {
        int found = -1;
        uint32_t in_q = 0; /* the function the scan is in is itself one that takes a descriptor: its calls are inlined with it */
        for (uint32_t i = 0; i < c.m.count && found < 0; i++) {
            const spv_inst *in = &c.m.ins[i];
            if (in->op == SpvOpFunction) in_q = in->w[1] < c.bound0 && c.qual[in->w[1]];
            else if (in->op == OP_FUNCTION_CALL && !in_q && in->n >= 4 && in->w[2] < c.bound0 && c.qual[in->w[2]]) found = (int)i;
        }
        if (found < 0) break;
        if (iter == MAX_CALLS) { c.why = "more than 512 calls"; rc = -1; break; }
        if (inline_at(&c, (uint32_t)found) < 0) { rc = -1; break; }
        (*calls)++;
    }
    if (rc == 0 && *calls) {
        for (uint32_t f = 1; f < c.bound0; f++)
            if (c.qual[f]) {
                drop_function(&c, f);
                (*funcs)++;
            }
        size_t sz = spv_write(&c.m, out);
        if (!sz) { c.why = "out of memory"; rc = -1; }
        else *out_size = sz, rc = 1;
    }
    if (rc < 0) *why = c.why ? c.why : "not possible";
    free(c.qual);
    spv_free(&c.m);
    return rc;
}

int vkb_spv_inline(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *calls, unsigned *funcs, const char **why)
{
    return inline_mode(code, size, out, out_size, calls, funcs, why, 0);
}

int vkb_spv_inline_all(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *calls, unsigned *funcs, const char **why)
{
    return inline_mode(code, size, out, out_size, calls, funcs, why, 1);
}
