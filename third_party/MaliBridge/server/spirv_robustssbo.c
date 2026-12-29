/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * robust_ssbo: an out-of-range storage-buffer read gives 0, done in the shader (see spirv_robustssbo.h).
 * One pass to learn the types and find the loads (most modules have none and end there, untouched), then the
 * globals the guards need (uint, bool, a null constant per loaded type), then each load guarded in place.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* memmem */
#endif
#include "spirv_robustssbo.h"
#include "spirv_edit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OP_CONSTANT_NULL = 46, OP_ARRAY_LENGTH = 68, OP_SELECT = 169, OP_ULESS_THAN = 176, OP_ATOMIC_FIRST = 227, OP_ATOMIC_LAST = 242,
    OP_DECORATION_GROUP = 73, OP_GROUP_DECORATE = 74, OP_GROUP_MEMBER_DECORATE = 75,
    SC_UNIFORM = 2, SC_STORAGE_BUFFER = 12, DEC_BUFFER_BLOCK = 3, DEC_NON_UNIFORM = 5300,
};

#define MAX_BOUND (1u << 22)
static const char MARK[] = "mb-robust-ssbo";

typedef struct {
    uint16_t op;       /* defining opcode (types, constants, the instructions we follow) */
    uint8_t ssbo;      /* OpTypeStruct: a storage buffer block (BufferBlock decoration seen) */
    uint8_t guard;     /* a pointer into a run-time array element of a storage buffer block */
    uint32_t a, b, c;  /* OpTypePointer: storage, pointee; OpTypeStruct: member count; OpTypeInt: width, sign;
                          OpTypeVector: component, count; access chain guard: block pointer, member, index */
    uint32_t d, st, sc; /* access chain guard through a descriptor array: the array index (0: none), the block type, storage class */
    uint32_t type;     /* result type of a value / pointer */
    uint32_t cval;     /* OpConstant: its (first) word */
    uint8_t cconst;    /* an OpConstant */
} info;

/* member types of the structs, kept apart (a struct can have many) */
typedef struct {
    uint32_t id, n, *m;
} smembers;

/* the mark of a module this pass rewrote, "mb-robust-ssbo <id bound before it>"; -1: none. *at: its instruction */
static int64_t mark_bound(const spv_mod *m, uint32_t *at)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op != SpvOpModuleProcessed || in->n < 1 + (sizeof(MARK) + 3) / 4) continue;
        const char *t = (const char *)in->w;
        size_t cap = (in->n - 1u) * 4u;
        if (strncmp(t, MARK, sizeof(MARK) - 1) || !memchr(t, 0, cap)) continue;
        if (at) *at = i;
        return t[sizeof(MARK) - 1] == ' ' ? (int64_t)strtoul(t + sizeof(MARK), NULL, 10) : 0;
    }
    return -1;
}

static int processed(const spv_mod *m) { return mark_bound(m, NULL) >= 0; }

/* where debug instructions end (OpModuleProcessed goes last among them) */
static uint32_t debug_end(const spv_mod *m)
{
    for (uint32_t i = 0; i < m->count; i++) {
        uint16_t op = m->ins[i].op;
        if (op == SpvOpCapability || op == SpvOpExtension || op == SpvOpExtInstImport || op == SpvOpMemoryModel ||
            op == SpvOpEntryPoint || op == SpvOpExecutionMode || op == SpvOpExecutionModeId || op == SpvOpString ||
            op == SpvOpSourceExtension || op == SpvOpSource || op == SpvOpSourceContinued || op == SpvOpName ||
            op == SpvOpMemberName || op == SpvOpModuleProcessed)
            continue;
        return i;
    }
    return m->count;
}

static uint32_t const_null(spv_mod *m, uint32_t type)
{
    for (uint32_t i = 0; i < m->count; i++)
        if (m->ins[i].op == OP_CONSTANT_NULL && m->ins[i].w[0] == type) return m->ins[i].w[1];
    uint32_t id = spv_new_id(m), ops[2] = {type, id};
    spv_insert(m, spv_types_end(m), OP_CONSTANT_NULL, ops, 2);
    return id;
}

/* The guard loop's lookups, each a scan of the whole module before (12-16: 0.86 ms of a 36 KB Resident Evil 4 module, half of it
 * decoration scans): answered once and kept for the call. The output is byte for byte the same: a null constant or a type, once
 * found or made, is the first of its kind for the rest of the call (new ones go after it), and the NonUniform question is only
 * asked of ids the module had before the pass (the pass decorates only ids of its own). */
typedef struct {
    uint32_t bound, *null_of;  /* per type id: its null constant (0: not looked up yet) */
    uint8_t *nonuni;           /* per id of the module as given: decorated NonUniform */
    uint32_t ptr_sc[16], ptr_st[16], ptr_id[16], nptr; /* pointer types asked for */
    uint32_t vec_id[17];       /* bool vectors by lane count */
} guard_cache;

static uint32_t cached_null(spv_mod *m, guard_cache *c, uint32_t type)
{
    if (type >= c->bound) return const_null(m, type);
    if (!c->null_of[type]) c->null_of[type] = const_null(m, type);
    return c->null_of[type];
}

static uint32_t cached_pointer(spv_mod *m, guard_cache *c, uint32_t sc, uint32_t st)
{
    for (uint32_t i = 0; i < c->nptr; i++)
        if (c->ptr_sc[i] == sc && c->ptr_st[i] == st) return c->ptr_id[i];
    uint32_t id = spv_type_pointer(m, sc, st);
    if (c->nptr < 16) c->ptr_sc[c->nptr] = sc, c->ptr_st[c->nptr] = st, c->ptr_id[c->nptr++] = id;
    return id;
}

static uint32_t cached_vector(spv_mod *m, guard_cache *c, uint32_t comp, uint32_t lanes)
{
    if (lanes > 16) return spv_type_vector(m, comp, lanes);
    if (!c->vec_id[lanes]) c->vec_id[lanes] = spv_type_vector(m, comp, lanes);
    return c->vec_id[lanes];
}

/* the load whose result is `id`, at or after `from` (loads keep their order; inserts only move later ones), else anywhere */
static uint32_t find_load(const spv_mod *m, uint32_t from, uint32_t id)
{
    for (uint32_t at = from; at < m->count; at++)
        if (m->ins[at].op == SpvOpLoad && m->ins[at].n >= 4 && m->ins[at].w[1] == id) return at;
    for (uint32_t at = 0; at < from && at < m->count; at++)
        if (m->ins[at].op == SpvOpLoad && m->ins[at].n >= 4 && m->ins[at].w[1] == id) return at;
    return m->count;
}

int vkb_spv_robust_ssbo(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, vkb_robustssbo_stats *st,
                        const char **why)
{
    vkb_robustssbo_stats local;
    if (!st) st = &local;
    memset(st, 0, sizeof(*st));
    *why = NULL;
    *out = NULL;
    *out_size = 0;
    if (size < 20 || (size & 3) || code[0] != 0x07230203u) return 0;
    uint32_t bound = code[3];
    if (!bound || bound > MAX_BOUND) {
        *why = "id bound out of range";
        return -1;
    }
    /* quick look: no StorageBuffer / BufferBlock pointer type and no OpLoad = nothing to do */
    {
        int sb = 0;
        size_t n = size / 4;
        for (size_t i = 5; i < n;) {
            uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
            if (!len || i + len > n) {
                *why = "malformed instruction stream";
                return -1;
            }
            if (op == SpvOpTypePointer && len == 4 && (code[i + 2] == SC_STORAGE_BUFFER || code[i + 2] == SC_UNIFORM)) sb = 1;
            if (op == SpvOpFunction) break;
            i += len;
        }
        if (!sb) return 0;
    }
    spv_mod m;
    if (spv_parse(&m, code, size) || m.err) {
        spv_free(&m);
        *why = "parse failed";
        return -1;
    }
    if (processed(&m)) {
        spv_free(&m);
        return 0;
    }
    info *ii = calloc(bound, sizeof(*ii));
    smembers *sm = NULL;
    uint32_t nsm = 0;
    if (!ii) {
        spv_free(&m);
        *why = "out of memory";
        return -1;
    }
    /* types, decorations, constants, and the access chains / loads to follow */
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        const uint32_t *w = in->w;
        uint32_t nw = in->n - 1u;
        switch (in->op) {
        case SpvOpDecorate:
            if (nw >= 2 && w[0] < bound && w[1] == DEC_BUFFER_BLOCK) ii[w[0]].ssbo = 2; /* resolved below with the pointer's class */
            break;
        case SpvOpTypeInt:
            if (nw >= 3 && w[0] < bound) ii[w[0]].op = SpvOpTypeInt, ii[w[0]].a = w[1], ii[w[0]].b = w[2];
            break;
        case SpvOpTypeFloat:
        case SpvOpTypeBool:
            if (nw >= 1 && w[0] < bound) ii[w[0]].op = in->op, ii[w[0]].a = nw >= 2 ? w[1] : 0;
            break;
        case SpvOpTypeVector:
            if (nw >= 3 && w[0] < bound) ii[w[0]].op = SpvOpTypeVector, ii[w[0]].a = w[1], ii[w[0]].b = w[2];
            break;
        case SpvOpTypeRuntimeArray:
        case SpvOpTypeArray:
            if (nw >= 2 && w[0] < bound) ii[w[0]].op = in->op, ii[w[0]].a = w[1];
            break;
        case SpvOpTypeStruct:
            if (nw >= 1 && w[0] < bound) {
                ii[w[0]].op = SpvOpTypeStruct, ii[w[0]].a = nw - 1;
                smembers *s = realloc(sm, (nsm + 1) * sizeof(*sm));
                if (!s) break;
                sm = s;
                sm[nsm].id = w[0], sm[nsm].n = nw - 1, sm[nsm].m = malloc((nw ? nw : 1) * 4);
                if (sm[nsm].m) memcpy(sm[nsm].m, w + 1, (nw - 1) * 4), nsm++;
            }
            break;
        case SpvOpTypePointer:
            if (nw >= 3 && w[0] < bound) ii[w[0]].op = SpvOpTypePointer, ii[w[0]].a = w[1], ii[w[0]].b = w[2];
            break;
        case SpvOpConstant:
            if (nw >= 3 && w[1] < bound) ii[w[1]].op = SpvOpConstant, ii[w[1]].type = w[0], ii[w[1]].cval = w[2], ii[w[1]].cconst = 1;
            break;
        default:
            break;
        }
    }
    /* a value's type (for the element index) */
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op >= SpvOpTypeVoid && in->op <= 39) continue; /* types */
        uint32_t r = spv_result_id(in);
        if (r && r < bound && in->n >= 3 && !ii[r].type && in->op != SpvOpTypePointer) ii[r].type = in->w[0];
    }
#define SMEM(sid, k) ({ uint32_t _t = 0; for (uint32_t _s = 0; _s < nsm; _s++) if (sm[_s].id == (sid) && (k) < sm[_s].n) { _t = sm[_s].m[k]; break; } _t; })
    /* is pointer type p a pointer to a storage buffer block? */
#define BLOCK_PTR(p) ((p) && (p) < bound && ii[p].op == SpvOpTypePointer && ii[p].b < bound && ii[ii[p].b].op == SpvOpTypeStruct && \
                      (ii[p].a == SC_STORAGE_BUFFER || (ii[p].a == SC_UNIFORM && ii[ii[p].b].ssbo)))
    /* access chains: block pointer + constant member (a run-time array) + element index -> guarded; chains off those inherit */
    unsigned cand = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if ((in->op != SpvOpAccessChain && in->op != SpvOpInBoundsAccessChain) || in->n < 5) continue;
        const uint32_t *w = in->w;
        uint32_t res = w[1], base = w[2], nidx = in->n - 4u;
        if (res >= bound || base >= bound) continue;
        if (ii[base].guard) { /* deeper into an element already guarded */
            ii[res].guard = 1, ii[res].a = ii[base].a, ii[res].b = ii[base].b, ii[res].c = ii[base].c;
            ii[res].d = ii[base].d, ii[res].st = ii[base].st, ii[res].sc = ii[base].sc;
            continue;
        }
        uint32_t bt = ii[base].type, k = 0, desc = 0, blockt = 0;
        if (BLOCK_PTR(bt)) {
            blockt = ii[bt].b;
        } else if (bt && bt < bound && ii[bt].op == SpvOpTypePointer && ii[bt].b < bound &&
                   (ii[ii[bt].b].op == SpvOpTypeRuntimeArray || ii[ii[bt].b].op == SpvOpTypeArray) && nidx >= 3) {
            /* var[desc].member[elem]: a descriptor array of blocks in one chain */
            uint32_t et = ii[ii[bt].b].a;
            if (!et || et >= bound || ii[et].op != SpvOpTypeStruct ||
                !(ii[bt].a == SC_STORAGE_BUFFER || (ii[bt].a == SC_UNIFORM && ii[et].ssbo)))
                continue;
            blockt = et, desc = w[3], k = 1;
        } else
            continue;
        if (nidx < 2 + k) continue;
        uint32_t mem = w[3 + k];
        if (mem >= bound || !ii[mem].cconst) continue;
        uint32_t mt = SMEM(blockt, ii[mem].cval);
        if (!mt || mt >= bound || ii[mt].op != SpvOpTypeRuntimeArray) continue;
        ii[res].guard = 1, ii[res].a = base, ii[res].b = ii[mem].cval, ii[res].c = w[4 + k];
        ii[res].d = desc, ii[res].st = blockt, ii[res].sc = ii[bt].a;
        cand++;
    }
    if (!cand) goto none;
    /* the loads to guard, by result id (indices move as code is inserted) */
    uint32_t *loads = calloc(m.count, sizeof(uint32_t));
    uint32_t nl = 0;
    if (!loads) {
        *why = "out of memory";
        goto fail;
    }
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpStore && in->n >= 3 && in->w[0] < bound && ii[in->w[0]].guard) st->stores++;
        if (in->op != SpvOpLoad || in->n < 4) continue;
        uint32_t t = in->w[0], r = in->w[1], p = in->w[2];
        if (p >= bound || !ii[p].guard || r >= bound || t >= bound) continue;
        int scal = ii[t].op == SpvOpTypeInt || ii[t].op == SpvOpTypeFloat;
        int vec = ii[t].op == SpvOpTypeVector && ii[t].a < bound && (ii[ii[t].a].op == SpvOpTypeInt || ii[ii[t].a].op == SpvOpTypeFloat);
        if (!scal && !vec) {
            st->left_type++;
            continue;
        }
        uint32_t idx = ii[p].c, it = idx < bound ? ii[idx].type : 0;
        if (!it || it >= bound || ii[it].op != SpvOpTypeInt || ii[it].a != 32) {
            st->left_index++;
            continue;
        }
        loads[nl++] = r;
    }
    if (!nl) {
        free(loads);
        goto none;
    }
    /* globals: uint, bool, per type a null (and a bool vector for vector selects before SPIR-V 1.4) */
    uint32_t u32 = spv_type_int(&m, 32, 0), tbool = spv_type_bool(&m);
    int old_select = spv_version(&m) < 0x00010400u;
    uint32_t nonuni = 0, cur = 0;
    guard_cache gc = {bound, calloc(bound, sizeof(uint32_t)), calloc(bound, 1), {0}, {0}, {0}, 0, {0}};
    if (!gc.null_of || !gc.nonuni) {
        free(gc.null_of), free(gc.nonuni), free(loads);
        *why = "out of memory";
        goto fail;
    }
    for (uint32_t i = 0; i < m.count; i++)
        if (m.ins[i].op == SpvOpDecorate && m.ins[i].n >= 2 && m.ins[i].w[1] == DEC_NON_UNIFORM && m.ins[i].w[0] < bound) gc.nonuni[m.ins[i].w[0]] = 1;
    for (uint32_t k = 0; k < nl; k++) {
        /* walk: find the load now (its index moved), guard it */
        uint32_t at = find_load(&m, cur, loads[k]);
        if (at == m.count) continue;
        uint32_t t = m.ins[at].w[0], p = m.ins[at].w[2];
        uint32_t blk = ii[p].a, mem = ii[p].b, idx = ii[p].c, desc = ii[p].d;
        uint32_t lanes = ii[t].op == SpvOpTypeVector ? ii[t].b : 1;
        uint32_t nul = cached_null(&m, &gc, t);
        uint32_t bptr = desc ? cached_pointer(&m, &gc, ii[p].sc, ii[p].st) : 0;
        uint32_t cvec = lanes > 1 && old_select ? cached_vector(&m, &gc, tbool, lanes) : 0;
        /* globals may have shifted the load: find it again (only later: a global goes in before the functions) */
        at = find_load(&m, at, loads[k]);
        if (at == m.count) continue;
        cur = at;
        uint32_t raw = spv_new_id(&m), len = spv_new_id(&m), ok = spv_new_id(&m);
        m.ins[at].w[1] = raw;
        uint32_t pos = at + 1;
        if (desc) { /* the block of this element: var[desc] */
            uint32_t bp = spv_new_id(&m), ac[4] = {bptr, bp, blk, desc};
            spv_insert(&m, pos++, SpvOpAccessChain, ac, 4);
            blk = bp;
            if ((p < bound && gc.nonuni[p]) || (desc < bound && gc.nonuni[desc])) {
                uint32_t d[2] = {bp, DEC_NON_UNIFORM};
                spv_insert(&m, spv_annotations_end(&m), SpvOpDecorate, d, 2);
                pos++; /* the decoration went in before the function */
            }
        }
        uint32_t al[4] = {u32, len, blk, mem};
        spv_insert(&m, pos++, OP_ARRAY_LENGTH, al, 4);
        uint32_t lt[4] = {tbool, ok, idx, len};
        spv_insert(&m, pos++, OP_ULESS_THAN, lt, 4);
        uint32_t cond = ok;
        if (cvec) {
            uint32_t cv = spv_new_id(&m), cc[2 + 16] = {cvec, cv};
            for (uint32_t l = 0; l < lanes && l < 16; l++) cc[2 + l] = ok;
            spv_insert(&m, pos++, SpvOpCompositeConstruct, cc, (uint16_t)(2 + lanes));
            cond = cv;
        }
        uint32_t se[5] = {t, loads[k], cond, raw, nul};
        spv_insert(&m, pos++, OP_SELECT, se, 5);
        if (loads[k] < bound && gc.nonuni[loads[k]]) {
            uint32_t d[2] = {raw, DEC_NON_UNIFORM};
            spv_insert(&m, spv_annotations_end(&m), SpvOpDecorate, d, 2);
            nonuni++;
        }
        st->loads++;
    }
    (void)nonuni;
    free(gc.null_of), free(gc.nonuni);
    free(loads);
    if (!st->loads) goto none;
    {
        uint32_t mk[8] = {0};
        int l = snprintf((char *)mk, sizeof(mk), "%s %u", MARK, bound); /* the bound: which ids are the guard's (the undo) */
        spv_insert(&m, debug_end(&m), SpvOpModuleProcessed, mk, (uint16_t)(l / 4 + 1));
    }
    if (m.err) {
        *why = "out of memory";
        goto fail;
    }
    *out_size = spv_write(&m, out);
    for (uint32_t s = 0; s < nsm; s++) free(sm[s].m);
    free(sm);
    free(ii);
    spv_free(&m);
    if (!*out_size) {
        *why = "write failed";
        return -1;
    }
    return 1;
none:
    for (uint32_t s = 0; s < nsm; s++) free(sm[s].m);
    free(sm);
    free(ii);
    spv_free(&m);
    return 0;
fail:
    for (uint32_t s = 0; s < nsm; s++) free(sm[s].m);
    free(sm);
    free(ii);
    spv_free(&m);
    return -1;
}

/* ------------------------------------------------------------------ the undo */
/* Every guard's select is %r = OpSelect %T %ok %raw %null with %ok and %raw (an OpLoad) made by the pass: ids from the bound on. It
 * becomes %r = OpCopyObject %T %raw, and what only the guards used goes. A select of the game's own has at least one older id. */
int vkb_spv_robust_ssbo_undo(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *guards, const char **why)
{
    *why = NULL, *out = NULL, *out_size = 0, *guards = 0;
    if (size < 20 || (size & 3) || code[0] != 0x07230203u || !code[3] || code[3] > MAX_BOUND) return 0;
    if (!memmem(code, size, MARK, sizeof(MARK) - 1)) return 0;
    spv_mod m;
    if (spv_parse(&m, code, size) || m.err) {
        spv_free(&m);
        *why = "parse failed";
        return -1;
    }
    uint32_t at = 0, bound = code[3];
    int64_t first = mark_bound(&m, &at);
    uint8_t *load = first > 0 ? calloc(bound, 1) : NULL;
    uint32_t *uses = first > 0 ? calloc(bound, 4) : NULL;
    if (first <= 0 || !load || !uses) {
        free(load), free(uses);
        spv_free(&m);
        if (first > 0) *why = "out of memory";
        return first > 0 ? -1 : 0;
    }
    for (uint32_t i = 0; i < m.count; i++)
        if (m.ins[i].op == SpvOpLoad && m.ins[i].n >= 4 && m.ins[i].w[1] < bound) load[m.ins[i].w[1]] = 1;
    for (uint32_t i = 0; i < m.count; i++) {
        spv_inst *in = &m.ins[i];
        if (in->op != OP_SELECT || in->n != 6) continue;
        uint32_t ok = in->w[2], raw = in->w[3];
        if (ok < first || raw < first || raw >= bound || !load[raw]) continue;
        uint32_t w[3] = {in->w[0], in->w[1], raw};
        spv_remove(&m, i);
        spv_insert(&m, i, 83 /* OpCopyObject */, w, 3);
        ++*guards;
    }
    if (*guards) {
        spv_remove(&m, at);
        /* the guards' own lengths, compares, splats and block chains, now unused: any word equal to an id counts as a use (a literal may
         * keep one alive: harmless), so nothing used is ever dropped */
        for (int again = 1; again;) {
            again = 0;
            memset(uses, 0, bound * sizeof(*uses));
            for (uint32_t i = 0; i < m.count; i++)
                for (uint32_t k = 0; k + 1 < m.ins[i].n; k++)
                    if (m.ins[i].w[k] < bound) uses[m.ins[i].w[k]]++;
            for (uint32_t i = 0; i < m.count; i++) {
                uint16_t op = m.ins[i].op;
                if (op != OP_ARRAY_LENGTH && op != OP_ULESS_THAN && op != SpvOpCompositeConstruct && op != SpvOpAccessChain) continue;
                uint32_t r = m.ins[i].w[1];
                if (r < first || r >= bound || uses[r] > 2) continue;
                if (uses[r] == 2) { /* a block chain whose other use is its own NonUniform decoration */
                    if (op != SpvOpAccessChain || spv_get_decoration(&m, r, DEC_NON_UNIFORM) < 0) continue;
                    uint32_t before = m.count;
                    spv_remove_decoration(&m, r, DEC_NON_UNIFORM);
                    i -= before - m.count; /* the decorations come before the code */
                    uses[r] = 1;
                }
                spv_remove(&m, i--);
                again = 1;
            }
        }
    }
    free(load), free(uses);
    int r = *guards ? 1 : 0;
    if (m.err) *why = "out of memory", r = -1;
    else if (r) {
        *out_size = spv_write(&m, out);
        if (!*out_size) *why = "write failed", r = -1;
    }
    spv_free(&m);
    return r;
}

/* ------------------------------------------------------------------ heap_clamp (H1) */
static const char MARK_HC[] = "mb-heap-clamp";
enum { OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_SAMPLED_IMAGE = 27, SC_UNIFORM_CONSTANT = 0, DEC_BLOCK = 2, GLSL_UMIN = 38, OP_EXT_INST = 12 };

int vkb_spv_heap_clamp(const uint32_t *code, size_t size, const uint32_t max[11], uint32_t **out, size_t *out_size, vkb_heapclamp_stats *st,
                       const char **why)
{
    vkb_heapclamp_stats local;
    if (!st) st = &local;
    memset(st, 0, sizeof(*st));
    *why = NULL;
    *out = NULL;
    *out_size = 0;
    if (size < 20 || (size & 3) || code[0] != 0x07230203u) return 0;
    uint32_t bound = code[3];
    if (!bound || bound > MAX_BOUND) {
        *why = "id bound out of range";
        return -1;
    }
    { /* quick look: no OpTypeRuntimeArray = no bindless array */
        size_t n = size / 4;
        int any = 0;
        for (size_t i = 5; i < n && !any;) {
            uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
            if (!len || i + len > n) {
                *why = "malformed instruction stream";
                return -1;
            }
            if (op == SpvOpFunction) break;
            any = op == SpvOpTypeRuntimeArray;
            i += len;
        }
        if (!any) return 0;
    }
    spv_mod m;
    if (spv_parse(&m, code, size) || m.err) {
        spv_free(&m);
        *why = "parse failed";
        return -1;
    }
    for (uint32_t i = 0; i < m.count; i++)
        if (m.ins[i].op == SpvOpModuleProcessed && m.ins[i].n >= 2 && !strncmp((const char *)m.ins[i].w, MARK_HC, (m.ins[i].n - 1) * 4)) {
            spv_free(&m);
            return 0;
        }
    uint32_t *dop = calloc(bound, 4), *da = calloc(bound, 4), *db = calloc(bound, 4), *dc = calloc(bound, 4), *dtype = calloc(bound, 4);
    uint8_t *bufblock = calloc(bound, 1), *block = calloc(bound, 1);
    uint32_t *vartype = calloc(bound, 4); /* a bindless variable: its VkDescriptorType + 1 */
    uint32_t *chains = calloc(m.count, 4);
    int fail = !dop || !da || !db || !dc || !dtype || !bufblock || !block || !vartype || !chains;
    uint32_t nch = 0;
    if (!fail) {
        for (uint32_t i = 0; i < m.count; i++) {
            const spv_inst *in = &m.ins[i];
            const uint32_t *w = in->w;
            uint32_t nw = in->n - 1u;
            if (in->op == SpvOpDecorate && nw >= 2 && w[0] < bound) {
                if (w[1] == DEC_BUFFER_BLOCK) bufblock[w[0]] = 1;
                if (w[1] == DEC_BLOCK) block[w[0]] = 1;
            } else if ((in->op == SpvOpTypeInt || in->op == OP_TYPE_IMAGE || in->op == OP_TYPE_SAMPLER || in->op == OP_TYPE_SAMPLED_IMAGE ||
                        in->op == SpvOpTypeRuntimeArray || in->op == SpvOpTypeStruct || in->op == SpvOpTypePointer) && nw >= 1 && w[0] < bound) {
                dop[w[0]] = in->op;
                da[w[0]] = nw >= 2 ? w[1] : 0, db[w[0]] = nw >= 3 ? w[2] : 0;
                dc[w[0]] = in->op == OP_TYPE_IMAGE && nw >= 7 ? (w[2] | (w[6] << 8)) : 0; /* Dim | Sampled << 8 */
            } else {
                if (in->op >= SpvOpTypeVoid && in->op <= 39) continue;
                uint32_t r = spv_result_id(in);
                if (r && r < bound && nw >= 2) dtype[r] = w[0];
            }
        }
        /* bindless variables: pointer (UniformConstant / StorageBuffer / Uniform) to a run-time array */
        for (uint32_t i = 0; i < m.count; i++) {
            const spv_inst *in = &m.ins[i];
            if (in->op != SpvOpVariable || in->n < 4) continue;
            uint32_t pt = in->w[0], var = in->w[1], sc = in->w[2];
            if (pt >= bound || dop[pt] != SpvOpTypePointer || var >= bound) continue;
            uint32_t at = db[pt];
            if (at >= bound || dop[at] != SpvOpTypeRuntimeArray) continue;
            uint32_t et = da[at];
            if (et >= bound) continue;
            int t = -1;
            if (dop[et] == OP_TYPE_SAMPLER) t = 0;                                   /* VK_DESCRIPTOR_TYPE_SAMPLER */
            else if (dop[et] == OP_TYPE_SAMPLED_IMAGE) t = 1;                       /* COMBINED_IMAGE_SAMPLER */
            else if (dop[et] == OP_TYPE_IMAGE) {
                uint32_t dim = dc[et] & 0xff, smp = dc[et] >> 8;
                t = dim == 5 ? (smp == 2 ? 5 : 4) : (smp == 2 ? 3 : 2);             /* texel buffers 4/5, sampled 2, storage 3 */
            } else if (dop[et] == SpvOpTypeStruct)
                t = sc == SC_STORAGE_BUFFER || (sc == SC_UNIFORM && bufblock[et]) ? 7 : sc == SC_UNIFORM ? 6 : -1;
            (void)SC_UNIFORM_CONSTANT;
            if (t >= 0) vartype[var] = (uint32_t)t + 1;
        }
        for (uint32_t i = 0; i < m.count; i++) {
            const spv_inst *in = &m.ins[i];
            if ((in->op != SpvOpAccessChain && in->op != SpvOpInBoundsAccessChain) || in->n < 5) continue;
            uint32_t base = in->w[2], idx = in->w[3];
            if (base >= bound || !vartype[base]) continue;
            uint32_t t = vartype[base] - 1, it = idx < bound ? dtype[idx] : 0;
            if (!max[t] || !it || it >= bound || dop[it] != SpvOpTypeInt || da[it] != 32) {
                st->left++;
                continue;
            }
            chains[nch++] = in->w[1];
        }
    }
    if (fail || !nch) {
        free(dop), free(da), free(db), free(dc), free(dtype), free(bufblock), free(block), free(vartype), free(chains);
        spv_free(&m);
        if (fail) *why = "out of memory";
        return fail ? -1 : 0;
    }
    uint32_t glsl = spv_glsl_std450(&m);
    for (uint32_t k = 0; k < nch; k++) {
        uint32_t at = 0;
        for (; at < m.count; at++)
            if ((m.ins[at].op == SpvOpAccessChain || m.ins[at].op == SpvOpInBoundsAccessChain) && m.ins[at].n >= 5 && m.ins[at].w[1] == chains[k]) break;
        if (at == m.count) continue;
        uint32_t base = m.ins[at].w[2], idx = m.ins[at].w[3], it = dtype[idx];
        uint32_t cmax = max[vartype[base] - 1] - 1;
        /* a constant of the index's own type */
        uint32_t cid = 0;
        for (uint32_t i = 0; i < m.count && !cid; i++)
            if (m.ins[i].op == SpvOpConstant && m.ins[i].n == 4 && m.ins[i].w[0] == it && m.ins[i].w[2] == cmax) cid = m.ins[i].w[1];
        if (!cid) {
            cid = spv_new_id(&m);
            uint32_t cw[3] = {it, cid, cmax};
            spv_insert(&m, spv_types_end(&m), SpvOpConstant, cw, 3);
        }
        for (at = 0; at < m.count; at++)
            if ((m.ins[at].op == SpvOpAccessChain || m.ins[at].op == SpvOpInBoundsAccessChain) && m.ins[at].n >= 5 && m.ins[at].w[1] == chains[k]) break;
        if (at == m.count) continue;
        uint32_t cl = spv_new_id(&m), e[6] = {it, cl, glsl, GLSL_UMIN, idx, cid};
        spv_insert(&m, at, OP_EXT_INST, e, 6); /* before the chain */
        m.ins[at + 1].w[3] = cl;
        /* a NonUniform index stays NonUniform */
        if (spv_get_decoration(&m, idx, DEC_NON_UNIFORM) >= 0) {
            uint32_t d[2] = {cl, DEC_NON_UNIFORM};
            spv_insert(&m, spv_annotations_end(&m), SpvOpDecorate, d, 2);
        }
        st->clamped++;
    }
    free(dop), free(da), free(db), free(dc), free(dtype), free(bufblock), free(block), free(vartype), free(chains);
    {
        uint32_t mk[(sizeof(MARK_HC) + 3) / 4] = {0};
        memcpy(mk, MARK_HC, sizeof(MARK_HC));
        spv_insert(&m, debug_end(&m), SpvOpModuleProcessed, mk, (uint16_t)((sizeof(MARK_HC) + 3) / 4));
    }
    if (m.err || !st->clamped) {
        int e = m.err;
        spv_free(&m);
        if (e) *why = "out of memory";
        return e ? -1 : 0;
    }
    *out_size = spv_write(&m, out);
    spv_free(&m);
    if (!*out_size) {
        *why = "write failed";
        return -1;
    }
    return 1;
}

/* ------------------------------------------------------------------ robust_image */
enum { OP_IMAGE_FETCH = 95, OP_IMAGE_READ = 98, OP_IMAGE_WRITE = 99, OP_QUERY_SIZE_LOD = 103, OP_QUERY_SIZE = 104,
       OP_ALL = 155, CAP_IMAGE_QUERY = 50 };
static const char MARK_IMG[] = "mb-robust-image";

static int processed_img(const spv_mod *m)
{
    for (uint32_t i = 0; i < m->count; i++)
        if (m->ins[i].op == SpvOpModuleProcessed && m->ins[i].n >= 2 &&
            !strncmp((const char *)m->ins[i].w, MARK_IMG, (m->ins[i].n - 1) * 4))
            return 1;
    return 0;
}

int vkb_spv_robust_image(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, vkb_robustimage_stats *st, const char **why)
{
    vkb_robustimage_stats local;
    if (!st) st = &local;
    memset(st, 0, sizeof(*st));
    *why = NULL;
    *out = NULL;
    *out_size = 0;
    if (size < 20 || (size & 3) || code[0] != 0x07230203u) return 0;
    uint32_t bound = code[3];
    if (!bound || bound > MAX_BOUND) {
        *why = "id bound out of range";
        return -1;
    }
    { /* quick look: no OpImageFetch / OpImageRead = nothing to do */
        size_t n = size / 4;
        int any = 0;
        for (size_t i = 5; i < n && !any;) {
            uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
            if (!len || i + len > n) {
                *why = "malformed instruction stream";
                return -1;
            }
            any = op == OP_IMAGE_FETCH || op == OP_IMAGE_READ;
            i += len;
        }
        if (!any) return 0;
    }
    spv_mod m;
    if (spv_parse(&m, code, size) || m.err) {
        spv_free(&m);
        *why = "parse failed";
        return -1;
    }
    if (processed_img(&m)) {
        spv_free(&m);
        return 0;
    }
    /* per id: opcode, and for types their operands; for values their type */
    uint32_t *dop = calloc(bound, sizeof(uint32_t)), *dtype = calloc(bound, sizeof(uint32_t)), *dw = calloc(bound * 6u, sizeof(uint32_t));
    uint32_t *reads = calloc(m.count, sizeof(uint32_t));
    if (!dop || !dtype || !dw || !reads) {
        free(dop), free(dtype), free(dw), free(reads), spv_free(&m);
        *why = "out of memory";
        return -1;
    }
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        uint32_t nw = in->n - 1u;
        if (in->op == SpvOpTypeInt || in->op == SpvOpTypeFloat || in->op == SpvOpTypeVector || in->op == OP_TYPE_IMAGE || in->op == SpvOpTypeBool) {
            uint32_t id = in->w[0];
            if (id >= bound) continue;
            dop[id] = in->op;
            for (uint32_t k = 1; k < nw && k <= 6; k++) dw[id * 6 + k - 1] = in->w[k];
            continue;
        }
        if (in->op >= SpvOpTypeVoid && in->op <= 39) continue;
        uint32_t r = spv_result_id(in);
        if (r && r < bound && nw >= 2) dtype[r] = in->w[0];
    }
    uint32_t nr = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == OP_IMAGE_WRITE) st->writes++;
        if ((in->op != OP_IMAGE_FETCH && in->op != OP_IMAGE_READ) || in->n < 5) continue;
        uint32_t t = in->w[0], img = in->w[2], co = in->w[3];
        if (in->n >= 6 && (in->w[4] & ~(0x2u | 0x40u | 0x200u | 0x400u | 0x800u | 0x1000u | 0x2000u))) { /* an offset is not in the coordinate: left */
            st->left++;
            continue;
        }
        uint32_t it = img < bound ? dtype[img] : 0, ct = co < bound ? dtype[co] : 0;
        int ok = t < bound && (dop[t] == SpvOpTypeInt || dop[t] == SpvOpTypeFloat ||
                               (dop[t] == SpvOpTypeVector && dw[t * 6] < bound && (dop[dw[t * 6]] == SpvOpTypeInt || dop[dw[t * 6]] == SpvOpTypeFloat)));
        ok = ok && it && it < bound && dop[it] == OP_TYPE_IMAGE;
        uint32_t dim = ok ? dw[it * 6 + 1] : 6, arr = ok ? dw[it * 6 + 3] : 0;
        uint32_t comps = dim == 0 || dim == 5 ? 1 : dim == 2 ? 3 : (dim == 1 || dim == 3 || dim == 4) ? 2 : 0;
        comps += arr ? 1 : 0;
        uint32_t ccount = ct < bound && dop[ct] == SpvOpTypeInt ? 1 : ct < bound && dop[ct] == SpvOpTypeVector ? dw[ct * 6 + 1] : 0;
        uint32_t cint = ct < bound && dop[ct] == SpvOpTypeInt ? ct : ct < bound && dop[ct] == SpvOpTypeVector ? dw[ct * 6] : 0;
        ok = ok && dim != 6 && comps && ccount == comps && cint < bound && dop[cint] == SpvOpTypeInt && dw[cint * 6] == 32;
        if (!ok) {
            st->left++;
            continue;
        }
        reads[nr++] = in->w[1];
    }
    if (!nr) {
        free(dop), free(dtype), free(dw), free(reads), spv_free(&m);
        return 0;
    }
    if (!spv_has_capability(&m, CAP_IMAGE_QUERY)) spv_add_capability(&m, CAP_IMAGE_QUERY);
    uint32_t tbool = spv_type_bool(&m), zero = spv_const_u32(&m, 0);
    int old_select = spv_version(&m) < 0x00010400u;
    for (uint32_t k = 0; k < nr; k++) {
        uint32_t at = 0;
        for (; at < m.count; at++)
            if ((m.ins[at].op == OP_IMAGE_FETCH || m.ins[at].op == OP_IMAGE_READ) && m.ins[at].n >= 5 && m.ins[at].w[1] == reads[k]) break;
        if (at == m.count) continue;
        uint32_t op = m.ins[at].op, t = m.ins[at].w[0], img = m.ins[at].w[2], co = m.ins[at].w[3];
        uint32_t mask = m.ins[at].n >= 6 ? m.ins[at].w[4] : 0, lod = (mask & 2u) && !(mask & 1u) && m.ins[at].n >= 7 ? m.ins[at].w[5] : 0;
        uint32_t it = dtype[img], dim = dw[it * 6 + 1], ms = dw[it * 6 + 4], sampled = dw[it * 6 + 5];
        uint32_t ct = dtype[co], cn = dop[ct] == SpvOpTypeVector ? dw[ct * 6 + 1] : 1;
        uint32_t lanes = dop[t] == SpvOpTypeVector ? dw[t * 6 + 1] : 1;
        uint32_t nul = const_null(&m, t);
        uint32_t bvec = cn > 1 ? spv_type_vector(&m, tbool, cn) : tbool;
        uint32_t svec = lanes > 1 && old_select ? spv_type_vector(&m, tbool, lanes) : 0;
        /* the globals moved it: find it again */
        for (at = 0; at < m.count; at++)
            if ((m.ins[at].op == OP_IMAGE_FETCH || m.ins[at].op == OP_IMAGE_READ) && m.ins[at].n >= 5 && m.ins[at].w[1] == reads[k]) break;
        if (at == m.count) continue;
        uint32_t raw = spv_new_id(&m), sz = spv_new_id(&m), lt = spv_new_id(&m);
        m.ins[at].w[1] = raw;
        uint32_t pos = at + 1;
        int use_lod = op == OP_IMAGE_FETCH && !ms && dim != 5 && dim != 4 && sampled == 1;
        if (use_lod) {
            uint32_t q[4] = {ct, sz, img, lod ? lod : zero};
            spv_insert(&m, pos++, OP_QUERY_SIZE_LOD, q, 4);
        } else {
            uint32_t q[3] = {ct, sz, img};
            spv_insert(&m, pos++, OP_QUERY_SIZE, q, 3);
        }
        uint32_t c3[4] = {bvec, lt, co, sz};
        spv_insert(&m, pos++, OP_ULESS_THAN, c3, 4);
        uint32_t ok = lt;
        if (cn > 1) {
            ok = spv_new_id(&m);
            uint32_t a[3] = {tbool, ok, lt};
            spv_insert(&m, pos++, OP_ALL, a, 3);
        }
        uint32_t cond = ok;
        if (svec) {
            uint32_t cv = spv_new_id(&m), cc[2 + 16] = {svec, cv};
            for (uint32_t l = 0; l < lanes && l < 16; l++) cc[2 + l] = ok;
            spv_insert(&m, pos++, SpvOpCompositeConstruct, cc, (uint16_t)(2 + lanes));
            cond = cv;
        }
        uint32_t se[5] = {t, reads[k], cond, raw, nul};
        spv_insert(&m, pos++, OP_SELECT, se, 5);
        st->reads++;
    }
    free(dop), free(dtype), free(dw), free(reads);
    {
        uint32_t mk[(sizeof(MARK_IMG) + 3) / 4] = {0};
        memcpy(mk, MARK_IMG, sizeof(MARK_IMG));
        spv_insert(&m, debug_end(&m), SpvOpModuleProcessed, mk, (uint16_t)((sizeof(MARK_IMG) + 3) / 4));
    }
    if (m.err || !st->reads) {
        spv_free(&m);
        if (m.err) *why = "out of memory";
        return m.err ? -1 : 0;
    }
    *out_size = spv_write(&m, out);
    spv_free(&m);
    if (!*out_size) {
        *why = "write failed";
        return -1;
    }
    return 1;
}
