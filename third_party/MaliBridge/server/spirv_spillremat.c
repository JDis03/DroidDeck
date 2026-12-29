/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * spillremat (spirv_spillremat.h): long-lived values built from read-only memory are made again next to their far uses.
 * Works on the words directly: ids kept, copies take new ids from the bound up in the order they are made, so the same input
 * always gives the same bytes (the bridge checks them against a device-proven module's hash).
 */
#include "spirv_spillremat.h"

#include <stdlib.h>
#include <string.h>

#include "spirv_opclass.inc"

enum {
    OP_EXTINST = 12, OP_FUNCTION = 54, OP_FUNCPARAM = 55, OP_VARIABLE = 59, OP_LOAD = 61, OP_STORE = 62, OP_AC = 65, OP_IBAC = 66,
    OP_DECORATE = 71, OP_PHI = 245, OP_LOOPMERGE = 246, OP_SELMERGE = 247, OP_LABEL = 248, OP_BRANCHCOND = 250, OP_SWITCH = 251,
};
#define MAXDEPTH 6

/* Operand layout of an instruction inside a function: where its id operands are (word offsets from the instruction's first word),
 * not counting its result type and result id. -1: an opcode the pass does not know. */
static int id_operands(const uint32_t *in, unsigned wc, unsigned *pos, unsigned cap)
{
    unsigned op = in[0] & 0xffff, n = 0;
    int cls = spv_op_class(op);
    if (cls < 0) return -1;
    unsigned o = 1 + (unsigned)cls; /* first operand after result type / id */
#define ADD(k) do { if ((k) < wc) { if (n >= cap) return -1; pos[n++] = (k); } } while (0)
#define ALL_FROM(k) do { for (unsigned k_ = (k); k_ < wc; k_++) ADD(k_); } while (0)
    switch (op) {
    /* no operands that matter */
    case OP_LABEL: case 253 /* Return */: case 252 /* Kill */: case 255 /* Unreachable */: case 56 /* FunctionEnd */:
    case OP_FUNCPARAM: case 5380 /* DemoteToHelperInvocation */: case 4416 /* TerminateInvocation */: case 5381 /* IsHelperInvocationEXT */:
        return 0;
    case OP_FUNCTION: ADD(o + 1); return (int)n;              /* control (literal), function type */
    case OP_VARIABLE: ADD(o + 1); return (int)n;              /* storage class (literal), initializer */
    case 8 /* Line */: ADD(o); return (int)n;
    case 81 /* CompositeExtract */: ADD(o); return (int)n;
    case 82 /* CompositeInsert */: case 79 /* VectorShuffle */: ADD(o); ADD(o + 1); return (int)n;
    case OP_EXTINST: ALL_FROM(o + 2); return (int)n;          /* set (an import, never a value), instruction (literal), operands */
    case 68 /* ArrayLength */: ADD(o); return (int)n;
    case OP_LOAD: case OP_STORE: {
        unsigned fixed = op == OP_LOAD ? 1 : 2;
        for (unsigned k = 0; k < fixed; k++) ADD(o + k);
        if (o + fixed < wc) { /* memory access: Aligned (literal), then MakePointerAvailable / MakePointerVisible (a scope id each) */
            uint32_t m = in[o + fixed];
            unsigned k = o + fixed + 1;
            if (m & 0x2u) k++;
            if (m & 0x8u) ADD(k++);
            if (m & 0x10u) ADD(k++);
            if (m & ~0x3fu) return -1;
        }
        return (int)n;
    }
    case 87: case 88: case 91: case 92: case 95: case 98:     /* sample / fetch / read: image, coordinate */
    case 89: case 90: case 93: case 94: case 96: case 97: case 99: { /* + dref / component / texel */
        unsigned fixed = (op == 89 || op == 90 || op == 93 || op == 94 || op == 96 || op == 97 || op == 99) ? 3 : 2;
        for (unsigned k = 0; k < fixed; k++) ADD(o + k);
        ALL_FROM(o + fixed + 1);                              /* after the image-operands mask (literal) */
        return (int)n;
    }
    case OP_SELMERGE: ADD(o); return (int)n;
    case OP_LOOPMERGE: ADD(o); ADD(o + 1); return (int)n;
    case OP_BRANCHCOND: ADD(o); ADD(o + 1); ADD(o + 2); return (int)n;
    case OP_SWITCH:
        if ((wc - o - 2) % 2) return -1;                      /* only 32-bit selectors */
        ADD(o); ADD(o + 1);
        for (unsigned k = o + 3; k < wc; k += 2) ADD(k);
        return (int)n;
    case 342: case 349: case 350: case 351: case 352: case 353: case 354: case 355: case 356: case 357: case 358: case 359:
    case 360: case 361: case 362: case 363: case 364: case 365: case 366: /* group arithmetic: scope, operation (literal), value, ... */
        ADD(o); ALL_FROM(o + 2); return (int)n;
    case OP_PHI: ALL_FROM(o); return (int)n;
    default: break;
    }
    if (op == 57 || op == OP_AC || op == OP_IBAC || op == 67 || op == 83 || op == 84 || op == 86 || op == 100 ||
        (op >= 103 && op <= 107) || (op >= 109 && op <= 124) || (op >= 126 && op <= 152) || (op >= 154 && op <= 191) ||
        (op >= 194 && op <= 205) || op == 224 || op == 225 || (op >= 227 && op <= 242) || op == 249 || op == 254 ||
        (op >= 333 && op <= 341) || (op >= 343 && op <= 348) || op == 80) {
        ALL_FROM(o);
        return (int)n;
    }
#undef ADD
#undef ALL_FROM
    return -1;
}

static int pure_op(unsigned op)
{
    switch (op) {
    case 133: case 129: case 131: case 128: case 130: case 132: case 199: case 197: case 198: case 194: case 196: case 81: case 80:
    case 124: case 112: case 111: case 169: case 79: case 127: case 170: case 171: case 176: case 184: case OP_EXTINST: case OP_AC:
    case OP_IBAC:
        return 1;
    }
    return 0;
}
static int const_op(unsigned op) { return op >= 41 && op <= 46; } /* OpConstantTrue .. OpConstantNull */

typedef struct {
    const uint32_t *code;
    size_t nw;
    uint32_t bound;
    uint32_t *at;      /* instruction start word, per instruction */
    unsigned ni, f0;
    int32_t *def;      /* id -> defining instruction index, -1 */
    uint8_t *ro, *memo;
    uint32_t *blk;     /* instruction -> block label */
    /* copies */
    uint64_t *dkey;
    uint32_t *dval;
    unsigned dcap;
    uint32_t *iw;      /* inserted words */
    size_t iwn, iwcap;
    struct ins { unsigned at; size_t off; unsigned wc; } *ins;
    unsigned nins, inscap;
    uint32_t next;
    int fail;
} ctx;

static unsigned defop(const ctx *c, uint32_t id) { return c->code[c->at[c->def[id]]] & 0xffff; }
static int defined(const ctx *c, uint32_t id) { return id < c->bound && c->def[id] >= 0; }

static int ok(ctx *c, uint32_t v, int d)
{
    if (!defined(c, v)) return 1;
    unsigned op = defop(c, v);
    if (const_op(op) || op == 21 || op == 22) return 1;
    if (c->ro[v]) return 1;
    if (c->memo[v]) return c->memo[v] == 1;
    if (d > MAXDEPTH) return 0;
    const uint32_t *in = c->code + c->at[c->def[v]];
    unsigned wc = in[0] >> 16;
    int r;
    if (op == OP_LOAD) {
        uint32_t p = in[3];
        r = ok(c, p, d + 1) && defined(c, p) && (defop(c, p) == OP_AC || defop(c, p) == OP_IBAC || defop(c, p) == OP_VARIABLE);
    } else if (pure_op(op)) {
        unsigned pos[64];
        int n = id_operands(in, wc, pos, 64);
        r = n >= 0;
        for (int k = 0; r && k < n; k++) r = ok(c, in[pos[k]], d + 1);
    } else r = 0;
    c->memo[v] = r ? 1 : 2;
    return r;
}

static uint32_t *done_slot(ctx *c, uint32_t b, uint32_t v)
{
    uint64_t key = ((uint64_t)b << 32) | v;
    unsigned h = (unsigned)((key * 0x9e3779b97f4a7c15ull) >> 40) & (c->dcap - 1);
    for (unsigned k = 0; k < c->dcap; k++, h = (h + 1) & (c->dcap - 1)) {
        if (c->dkey[h] == key) return &c->dval[h];
        if (!c->dkey[h]) { c->dkey[h] = key; c->dval[h] = 0; return &c->dval[h]; }
    }
    c->fail = 1;
    return NULL;
}

static uint32_t clone(ctx *c, uint32_t v, unsigned at, uint32_t b)
{
    while (at > 0) {
        unsigned pop = c->code[c->at[at - 1]] & 0xffff;
        if (pop != OP_SELMERGE && pop != OP_LOOPMERGE) break;
        at--;
    }
    if (!defined(c, v)) return v;
    unsigned op = defop(c, v);
    if (const_op(op) || c->ro[v] || op == OP_VARIABLE || (unsigned)c->def[v] < c->f0) return v;
    uint32_t *slot = done_slot(c, b, v);
    if (!slot) return v;
    if (*slot) return *slot;
    const uint32_t *in = c->code + c->at[c->def[v]];
    unsigned wc = in[0] >> 16;
    uint32_t w[256];
    if (wc > 256) { c->fail = 1; return v; }
    memcpy(w, in, wc * 4);
    unsigned pos[64];
    int n = id_operands(in, wc, pos, 64);
    if (n < 0) { c->fail = 1; return v; }
    for (int k = 0; k < n; k++) w[pos[k]] = clone(c, in[pos[k]], at, b);
    uint32_t nid = c->next++;
    w[2] = nid; /* pure ops all have a result type and id */
    slot = done_slot(c, b, v); /* the table may have changed slots? no: open addressing never moves; re-find for clarity */
    if (!slot) return v;
    *slot = nid;
    if (c->iwn + wc > c->iwcap) {
        size_t nc = c->iwcap ? c->iwcap * 2 : 4096;
        while (nc < c->iwn + wc) nc *= 2;
        uint32_t *p = realloc(c->iw, nc * 4);
        if (!p) { c->fail = 1; return v; }
        c->iw = p; c->iwcap = nc;
    }
    if (c->nins == c->inscap) {
        unsigned nc = c->inscap ? c->inscap * 2 : 256;
        struct ins *p = realloc(c->ins, nc * sizeof(*p));
        if (!p) { c->fail = 1; return v; }
        c->ins = p; c->inscap = nc;
    }
    memcpy(c->iw + c->iwn, w, wc * 4);
    c->ins[c->nins++] = (struct ins){at, c->iwn, wc};
    c->iwn += wc;
    return nid;
}

int vkb_spv_spillremat(const uint32_t *code, size_t size, unsigned span, uint32_t **out, size_t *out_size, vkb_spillremat_stats *st,
                       const char **why)
{
    static const char *dummy;
    if (!why) why = &dummy;
    *why = NULL;
    vkb_spillremat_stats s0 = {0};
    if (st) *st = s0;
    if (size % 4 || size < 20 || code[0] != 0x07230203) { *why = "not SPIR-V"; return -1; }
    ctx c;
    memset(&c, 0, sizeof(c));
    c.code = code; c.nw = size / 4; c.bound = code[3];
    if (c.bound > (1u << 22)) { *why = "id bound too large"; return -1; }
    int rc = -1;
    uint32_t *wbuf = NULL;
    unsigned *seen = NULL;
    c.at = malloc(sizeof(uint32_t) * (c.nw / 1 + 1));
    c.def = malloc(sizeof(int32_t) * c.bound);
    c.ro = calloc(c.bound, 1);
    c.memo = calloc(c.bound, 1);
    c.dcap = 1u << 15;
    c.dkey = calloc(c.dcap, sizeof(uint64_t));
    c.dval = calloc(c.dcap, sizeof(uint32_t));
    seen = calloc(c.bound, sizeof(unsigned));
    wbuf = malloc(size);
    if (!c.at || !c.def || !c.ro || !c.memo || !c.dkey || !c.dval || !seen || !wbuf) { *why = "out of memory"; goto done; }
    memcpy(wbuf, code, size);
    for (uint32_t i = 0; i < c.bound; i++) c.def[i] = -1;
    /* instructions, definitions, first function */
    c.f0 = ~0u;
    for (size_t p = 5; p < c.nw;) {
        unsigned wc = code[p] >> 16, op = code[p] & 0xffff;
        if (!wc || p + wc > c.nw) { *why = "bad instruction length"; goto done; }
        int cls = spv_op_class(op);
        if (cls < 0) { *why = "an opcode not in the SPIR-V grammar"; goto done; }
        if (cls > 0) {
            uint32_t id = code[p + (cls == 2 ? 2 : 1)];
            if (id >= c.bound) { *why = "an id past the bound"; goto done; }
            c.def[id] = (int32_t)c.ni;
        }
        if (op == OP_FUNCTION && c.f0 == ~0u) c.f0 = c.ni;
        c.at[c.ni++] = (uint32_t)p;
        p += wc;
    }
    if (c.f0 == ~0u) { rc = 0; goto done; }
    c.blk = calloc(c.ni, sizeof(uint32_t));
    if (!c.blk) { *why = "out of memory"; goto done; }
    /* read-only variables (Input, PushConstant, Uniform, UniformConstant; StorageBuffer decorated NonWritable on the variable) */
    for (unsigned i = 0; i < c.f0; i++) {
        const uint32_t *in = code + c.at[i];
        unsigned op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == OP_DECORATE && wc >= 3 && in[2] == 24 /* NonWritable */ && in[1] < c.bound) c.ro[in[1]] |= 2;
    }
    for (unsigned i = 0; i < c.f0; i++) {
        const uint32_t *in = code + c.at[i];
        if ((in[0] & 0xffff) != OP_VARIABLE) continue;
        uint32_t id = in[2], sc = in[3];
        int r = sc == 0 || sc == 1 || sc == 2 || sc == 9 || (sc == 12 && (c.ro[id] & 2));
        c.ro[id] = r ? 1 : 0;
    }
    for (uint32_t i = 0; i < c.bound; i++) if (c.ro[i] & 2) c.ro[i] = 0;
    /* blocks; every opcode in the functions known */
    uint32_t cur = 0;
    for (unsigned i = c.f0; i < c.ni; i++) {
        const uint32_t *in = code + c.at[i];
        if ((in[0] & 0xffff) == OP_LABEL) cur = in[1];
        c.blk[i] = cur;
        unsigned pos[256];
        if (id_operands(in, in[0] >> 16, pos, 256) < 0) { *why = "an instruction whose operands the pass does not know"; goto done; }
    }
    c.next = c.bound;
    unsigned uses = 0, values = 0;
    for (unsigned i = c.f0; i < c.ni; i++) {
        uint32_t *in = wbuf + c.at[i];
        unsigned op = in[0] & 0xffff, wc = in[0] >> 16;
        if (op == OP_PHI || op == OP_LABEL || op == OP_LOOPMERGE || op == OP_SELMERGE) continue;
        unsigned pos[256];
        int n = id_operands(in, wc, pos, 256);
        for (int k = 0; k < n; k++) {
            uint32_t t = in[pos[k]];
            if (!defined(&c, t)) continue;
            unsigned di = (unsigned)c.def[t];
            if (di <= c.f0 || i - di <= span) continue;
            unsigned top = defop(&c, t);
            if (top == OP_LABEL || top == OP_VARIABLE || top == OP_AC || top == OP_IBAC || top == OP_FUNCPARAM) continue;
            if (!ok(&c, t, 0)) continue;
            if (c.blk[i] == c.blk[di]) continue;
            in[pos[k]] = clone(&c, t, i, c.blk[i]);
            if (c.fail) { *why = "out of room for copies"; goto done; }
            uses++;
            if (!seen[t]++) values++;
        }
    }
    if (!uses) { rc = 0; goto done; }
    /* write: copies before the instruction they were made for, in the order they were made */
    size_t total = c.nw + c.iwn;
    uint32_t *o = malloc(total * 4);
    if (!o) { *why = "out of memory"; goto done; }
    memcpy(o, code, 20);
    o[3] = c.next;
    size_t q = 5;
    unsigned k = 0, points = 0, lastat = ~0u;
    /* c.ins is in creation order; stable-group by 'at' while walking instructions */
    unsigned *order = malloc(sizeof(unsigned) * (c.nins + 1));
    if (!order) { free(o); *why = "out of memory"; goto done; }
    { /* counting sort by at, stable */
        unsigned *cnt = calloc(c.ni + 1, sizeof(unsigned));
        if (!cnt) { free(order); free(o); *why = "out of memory"; goto done; }
        for (unsigned j = 0; j < c.nins; j++) cnt[c.ins[j].at + 1]++;
        for (unsigned j = 0; j < c.ni; j++) cnt[j + 1] += cnt[j];
        for (unsigned j = 0; j < c.nins; j++) order[cnt[c.ins[j].at]++] = j;
        free(cnt);
    }
    for (unsigned i = 0; i < c.ni; i++) {
        while (k < c.nins && c.ins[order[k]].at == i) {
            const struct ins *e = &c.ins[order[k++]];
            memcpy(o + q, c.iw + e->off, e->wc * 4);
            q += e->wc;
            if (e->at != lastat) { points++; lastat = e->at; }
        }
        unsigned wc = wbuf[c.at[i]] >> 16;
        memcpy(o + q, wbuf + c.at[i], wc * 4);
        q += wc;
    }
    free(order);
    *out = o;
    *out_size = q * 4;
    if (st) { st->values = values; st->uses = uses; st->points = points; st->added = c.nins; }
    rc = 1;
done:
    free(c.at); free(c.def); free(c.ro); free(c.memo); free(c.blk); free(c.dkey); free(c.dval); free(c.iw); free(c.ins);
    free(seen); free(wbuf);
    return rc;
}
