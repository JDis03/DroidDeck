/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * icbdyn (spirv_icbdyn.h): a float-derived dynamic index into a small uniform-block array becomes constant-index loads at the
 * function's start and an OpSelect chain.
 */
#include "spirv_icbdyn.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { OP_TYPE_MATRIX = 24, OP_SPEC_CONSTANT = 50, OP_FUNCTION_CALL = 57, OP_COPY_OBJECT = 83, OP_CONVERT_F_TO_U = 109,
       OP_CONVERT_F_TO_S = 110, OP_U_CONVERT = 113, OP_S_CONVERT = 114, OP_BITCAST = 124, OP_S_NEGATE = 126, OP_I_MUL = 132,
       OP_U_DIV = 134, OP_S_DIV = 135, OP_U_MOD = 137, OP_S_REM = 138, OP_S_MOD = 139, OP_SELECT = 169, OP_I_EQUAL = 170,
       OP_SHIFT_RIGHT_LOGICAL = 194, OP_BITWISE_AND = 199, OP_NOT = 200, OP_PHI = 245, SC_UNIFORM = 2, DEC_BUFFER_BLOCK = 3,
       FP_DEPTH = 16 };

typedef struct {
    uint32_t chain, base, func; /* the access chain's id, its base variable, the function holding it */
    uint32_t ptr_type, idx;     /* the chain's result type, its dynamic index id */
    uint32_t idx_type;          /* the index's integer type (32-bit) */
    int dynpos;                 /* which index operand is the dynamic one */
    uint32_t n;                 /* the array's length */
    int loaded, other;          /* uses: loads / anything else */
    int match;                  /* float-derived, N in range, only loaded */
} chain_info;

typedef struct {
    spv_mod m;
    uint32_t bound;
    int32_t *def;    /* id -> defining instruction */
    int32_t *cidx;   /* id -> chain_info index, -1 */
    uint8_t *memo;   /* float-derived memo: 0 unknown, 1 yes, 2 no, 3 in progress */
    chain_info *ch;
    uint32_t nch, cch;
    const char *left; /* why the first candidate was left as it is */
} icb_ctx;

static const spv_inst *def_of(const icb_ctx *c, uint32_t id)
{
    return id < c->bound && c->def[id] >= 0 ? &c->m.ins[c->def[id]] : NULL;
}

static int is_const(const icb_ctx *c, uint32_t id, uint32_t *v)
{
    const spv_inst *d = def_of(c, id);
    if (!d || d->op != SpvOpConstant || d->n < 4) return 0;
    if (v) *v = d->w[2];
    return 1;
}

/* a function body holds an OpConvertFToS/U */
static int func_converts(const icb_ctx *c, uint32_t fid)
{
    const spv_inst *f = def_of(c, fid);
    if (!f || f->op != SpvOpFunction) return 0;
    for (uint32_t i = (uint32_t)c->def[fid]; i < c->m.count && c->m.ins[i].op != SpvOpFunctionEnd; i++)
        if (c->m.ins[i].op == OP_CONVERT_F_TO_S || c->m.ins[i].op == OP_CONVERT_F_TO_U) return 1;
    return 0;
}

/* the Function / Private variable a pointer points into (through access chains), 0 for anything else */
static uint32_t base_var(const icb_ctx *c, uint32_t ptr)
{
    for (int depth = 0; depth < 8; depth++) {
        const spv_inst *d = def_of(c, ptr);
        if (!d) return 0;
        if (d->op == SpvOpVariable) return d->n >= 4 && (d->w[2] == SpvStorageClassFunction || d->w[2] == SpvStorageClassPrivate) ? ptr : 0;
        if ((d->op != SpvOpAccessChain && d->op != SpvOpInBoundsAccessChain) || d->n < 4) return 0;
        ptr = d->w[2];
    }
    return 0;
}

/* the value comes (backwards, through integer plumbing) from a float-to-int conversion */
static int float_derived(icb_ctx *c, uint32_t id, int depth)
{
    if (id >= c->bound || depth > FP_DEPTH) return 0;
    if (c->memo[id] == 1 || c->memo[id] == 2) return c->memo[id] == 1;
    if (c->memo[id] == 3) return 0; /* a phi cycle */
    const spv_inst *d = def_of(c, id);
    if (!d) return 0;
    int r = 0, from = -1;
    switch (d->op) {
    case OP_CONVERT_F_TO_S:
    case OP_CONVERT_F_TO_U:
        r = 1;
        break;
    case OP_FUNCTION_CALL:
        if (d->n >= 4 && func_converts(c, d->w[2])) r = 1;
        else from = 3;
        break;
    case SpvOpExtInst:
        from = 4;
        break;
    case SpvOpLoad: { /* from a Function / Private variable (DXVK's and unoptimised temps): what is stored into it */
        uint32_t var = d->n >= 4 ? base_var(c, d->w[2]) : 0;
        if (!var) break;
        c->memo[id] = 3;
        for (uint32_t i = 0; i < c->m.count && !r; i++) {
            const spv_inst *st = &c->m.ins[i];
            if (st->op == SpvOpStore && st->n >= 3 && base_var(c, st->w[0]) == var) r = float_derived(c, st->w[1], depth + 1);
        }
        break;
    }
    case OP_BITCAST: case SpvOpIAdd: case SpvOpISub: case OP_I_MUL: case OP_S_NEGATE: case OP_NOT: case OP_COPY_OBJECT:
    case OP_SELECT: case OP_U_CONVERT: case OP_S_CONVERT: case OP_PHI: case SpvOpCompositeExtract: case SpvOpUDiv: case OP_S_DIV:
    case OP_U_MOD: case OP_S_REM: case OP_S_MOD:
        from = 2;
        break;
    default:
        if (d->op >= OP_SHIFT_RIGHT_LOGICAL && d->op <= OP_BITWISE_AND) from = 2; /* shifts, or, xor, and */
        break;
    }
    if (from >= 0) {
        c->memo[id] = 3;
        for (int k = from; k < d->n - 1 && !r; k++) r = float_derived(c, d->w[k], depth + 1);
    }
    c->memo[id] = r ? 1 : 2;
    return r;
}

static void left(icb_ctx *c, const char *why)
{
    if (!c->left) c->left = why;
}

/* analysis: every access chain into a Uniform block, its dynamic index, its uses */
static int analyse(icb_ctx *c)
{
    c->bound = c->m.header[3];
    c->def = malloc(c->bound * sizeof(int32_t));
    c->cidx = malloc(c->bound * sizeof(int32_t));
    c->memo = calloc(c->bound, 1);
    if (!c->def || !c->cidx || !c->memo) return -1;
    for (uint32_t i = 0; i < c->bound; i++) c->def[i] = c->cidx[i] = -1;
    for (uint32_t i = 0; i < c->m.count; i++) {
        uint32_t r = spv_result_id(&c->m.ins[i]);
        if (r && r < c->bound) c->def[r] = (int32_t)i;
    }
    uint32_t func = 0;
    for (uint32_t i = 0; i < c->m.count; i++) {
        const spv_inst *in = &c->m.ins[i];
        if (in->op == SpvOpFunction) func = in->w[1];
        if ((in->op != SpvOpAccessChain && in->op != SpvOpInBoundsAccessChain) || in->n < 5 || !func) continue;
        const spv_inst *var = def_of(c, in->w[2]);
        if (!var || var->op != SpvOpVariable || var->n < 4 || var->w[2] != SC_UNIFORM) continue;
        const spv_inst *pt = def_of(c, var->w[0]);
        if (!pt || pt->op != SpvOpTypePointer || pt->n < 4) continue;
        uint32_t cur = pt->w[2];
        const spv_inst *st = def_of(c, cur);
        if (!st || st->op != SpvOpTypeStruct) continue;
        int block = spv_get_decoration(&c->m, cur, SpvDecorationBlock) >= 0 && spv_get_decoration(&c->m, cur, DEC_BUFFER_BLOCK) < 0;
        int dynpos = -1, ok = 1;
        uint32_t n = 0, idx = 0;
        for (int k = 3; k < in->n - 1 && ok; k++) {
            const spv_inst *t = def_of(c, cur);
            uint32_t v = 0;
            int cst = is_const(c, in->w[k], &v);
            if (!t) ok = 0;
            else if (t->op == SpvOpTypeStruct) {
                if (!cst || v + 2 >= t->n) ok = 0;
                else cur = t->w[1 + v];
            } else if (t->op == SpvOpTypeArray) {
                if (!cst) {
                    if (dynpos >= 0) ok = 0, left(c, "two dynamic indices");
                    dynpos = k, idx = in->w[k], n = spv_array_length(&c->m, cur);
                }
                cur = t->w[1];
            } else if (t->op == SpvOpTypeVector || t->op == OP_TYPE_MATRIX) {
                if (!cst) ok = 0;
                cur = t->w[1];
            } else {
                ok = 0; /* runtime array or a scalar */
                if (t->op == SpvOpTypeRuntimeArray) left(c, "runtime array");
            }
        }
        if (dynpos < 0) continue; /* constant indices: nothing for us */
        if (c->nch == c->cch) {
            c->cch = c->cch ? c->cch * 2 : 32;
            chain_info *nc = realloc(c->ch, c->cch * sizeof(chain_info));
            if (!nc) return -1;
            c->ch = nc;
        }
        chain_info *ci = &c->ch[c->nch];
        memset(ci, 0, sizeof(*ci));
        ci->chain = in->w[1], ci->base = in->w[2], ci->func = func, ci->ptr_type = in->w[0], ci->idx = idx, ci->dynpos = dynpos, ci->n = n;
        const spv_inst *idef = def_of(c, idx), *ity = idef ? def_of(c, idef->w[0]) : NULL;
        if (ity && ity->op == SpvOpTypeInt && ity->n >= 4 && ity->w[1] == 32) ci->idx_type = idef->w[0];
        ci->match = ok && block ? 1 : 0;
        if (ok && !block) left(c, "not a uniform block (BufferBlock)");
        if (in->w[1] < c->bound) c->cidx[in->w[1]] = (int32_t)c->nch;
        c->nch++;
    }
    /* uses of the chains: only OpLoad's pointer operand counts as a load */
    for (uint32_t i = 0, in_func = 0; i < c->m.count; i++) {
        const spv_inst *in = &c->m.ins[i];
        if (in->op == SpvOpFunction) in_func = 1;
        if (!in_func) continue;
        uint32_t self = spv_result_id(in);
        for (int k = 0; k < in->n - 1; k++) {
            uint32_t id = in->w[k];
            if (id >= c->bound || c->cidx[id] < 0 || id == self) continue;
            chain_info *ci = &c->ch[c->cidx[id]];
            if (in->op == SpvOpLoad && k == 2) ci->loaded++;
            else ci->other++;
        }
    }
    for (uint32_t i = 0; i < c->nch; i++) {
        chain_info *ci = &c->ch[i];
        if (!ci->match) continue;
        const spv_inst *pt = def_of(c, ci->ptr_type), *et = pt && pt->n >= 4 ? def_of(c, pt->w[2]) : NULL;
        int scalar_or_vec = et && (et->op == SpvOpTypeFloat || et->op == SpvOpTypeInt || et->op == SpvOpTypeBool || et->op == SpvOpTypeVector);
        if (!float_derived(c, ci->idx, 0)) ci->match = 0, left(c, "index not from a float conversion");
        else if (ci->n < 2 || ci->n > VKB_ICBDYN_NMAX) ci->match = 0, left(c, "array longer than 8");
        else if (ci->other || !ci->loaded) ci->match = 0, left(c, "the pointer is used otherwise than loaded");
        else if (!ci->idx_type) ci->match = 0, left(c, "index not a 32-bit integer");
        else if (!scalar_or_vec) ci->match = 0, left(c, "element not a scalar or vector");
    }
    return 0;
}

static void ctx_free(icb_ctx *c)
{
    free(c->def), free(c->cidx), free(c->memo), free(c->ch);
    spv_free(&c->m);
}

int vkb_spv_icbdyn_count(const uint32_t *code, size_t size, unsigned *any, unsigned *matched)
{
    icb_ctx c;
    memset(&c, 0, sizeof(c));
    *any = *matched = 0;
    if (spv_parse(&c.m, code, size) < 0 || analyse(&c) < 0) {
        ctx_free(&c);
        return -1;
    }
    for (uint32_t i = 0; i < c.nch; i++) {
        *any += (unsigned)c.ch[i].loaded;
        if (c.ch[i].match) *matched += (unsigned)c.ch[i].loaded;
    }
    ctx_free(&c);
    return 0;
}

/* OpConstant of an integer type, found or added */
static uint32_t const_of(spv_mod *m, uint32_t type, uint32_t v)
{
    for (uint32_t i = 0; i < m->count; i++)
        if (m->ins[i].op == SpvOpConstant && m->ins[i].n == 4 && m->ins[i].w[0] == type && m->ins[i].w[2] == v) return m->ins[i].w[1];
    uint32_t id = spv_new_id(m), ops[3] = {type, id, v};
    spv_insert(m, spv_types_end(m), SpvOpConstant, ops, 3);
    return id;
}

typedef struct {
    uint32_t func, base, ptr_type, chain; /* chain: the first member (its index list is the template) */
    uint32_t n, e[VKB_ICBDYN_NMAX];       /* the elements loaded at the function's start */
} group;

int vkb_spv_icbdyn(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *loads, const char **why)
{
    icb_ctx c;
    memset(&c, 0, sizeof(c));
    *loads = 0;
    *why = NULL;
    group *gs = NULL;
    uint32_t *chains = NULL;
    int ret = 0;
    if (spv_parse(&c.m, code, size) < 0) {
        *why = "not SPIR-V the editor reads";
        ctx_free(&c);
        return -1;
    }
    if (analyse(&c) < 0) {
        *why = "out of memory";
        ret = -1;
        goto done;
    }
    uint32_t nmatch = 0;
    for (uint32_t i = 0; i < c.nch; i++) nmatch += c.ch[i].match ? 1u : 0u;
    if (!nmatch) {
        *why = c.left;
        goto done;
    }
    spv_mod *m = &c.m;
    /* groups: one set of element loads per (function, block variable, constant indices, element pointer type) */
    gs = calloc(nmatch, sizeof(group));
    chains = malloc(nmatch * sizeof(uint32_t));
    if (!gs || !chains) {
        *why = "out of memory";
        ret = -1;
        goto done;
    }
    uint32_t ng = 0, nchains = 0;
    int32_t *grp_of = malloc(c.nch * sizeof(int32_t));
    if (!grp_of) {
        *why = "out of memory";
        ret = -1;
        goto done;
    }
    for (uint32_t i = 0; i < c.nch; i++) {
        grp_of[i] = -1;
        const chain_info *ci = &c.ch[i];
        if (!ci->match) continue;
        const spv_inst *a = &m->ins[c.def[ci->chain]];
        uint32_t g = 0;
        for (; g < ng; g++) {
            const spv_inst *b = &m->ins[c.def[gs[g].chain]];
            if (gs[g].func != ci->func || gs[g].base != ci->base || gs[g].ptr_type != ci->ptr_type || a->n != b->n) continue;
            int same = c.ch[c.cidx[gs[g].chain]].dynpos == ci->dynpos;
            for (int k = 3; k < a->n - 1 && same; k++) same = k == ci->dynpos || a->w[k] == b->w[k];
            if (same) break;
        }
        if (g == ng) gs[ng++] = (group){ci->func, ci->base, ci->ptr_type, ci->chain, ci->n, {0}};
        grp_of[i] = (int32_t)g;
        chains[nchains++] = ci->chain;
    }
    /* globals first (they move the function code): bool, the uint element indices, the index-type compare constants */
    uint32_t tbool = spv_type_bool(m), old = spv_version(m) < 0x10400;
    uint32_t ku[VKB_ICBDYN_NMAX];
    for (uint32_t k = 0; k < VKB_ICBDYN_NMAX; k++) ku[k] = const_of(m, spv_type_int(m, 32, 0), k);
    for (uint32_t i = 0; i < c.nch; i++)
        if (c.ch[i].match)
            for (uint32_t k = 0; k + 1 < c.ch[i].n; k++) const_of(m, c.ch[i].idx_type, k);
    if (m->err) {
        *why = "out of memory";
        ret = -1;
        free(grp_of);
        goto done;
    }
    /* the element loads at the start of each group's function (after its OpVariables) */
    for (uint32_t g = 0; g < ng; g++) {
        int f = spv_find_def(m, gs[g].func), t = spv_find_def(m, gs[g].chain);
        if (f < 0 || t < 0) continue;
        uint32_t at = (uint32_t)f;
        while (at < m->count && m->ins[at].op != SpvOpLabel) at++;
        at++;
        while (at < m->count && (m->ins[at].op == SpvOpVariable || m->ins[at].op == SpvOpLine || m->ins[at].op == SpvOpNoLine)) at++;
        const spv_inst *tp = &m->ins[t];
        uint32_t nops = tp->n - 1u, *ops = malloc(nops * sizeof(uint32_t));
        int dp = c.ch[c.cidx[gs[g].chain]].dynpos;
        const spv_inst *pt = &m->ins[spv_find_def(m, gs[g].ptr_type)];
        uint32_t elem = pt->w[2];
        if (!ops) {
            *why = "out of memory";
            ret = -1;
            free(grp_of);
            goto done;
        }
        uint16_t cop = tp->op;
        memcpy(ops, tp->w, nops * sizeof(uint32_t));
        for (uint32_t k = 0; k < gs[g].n; k++) {
            uint32_t cid = spv_new_id(m), eid = spv_new_id(m), lops[3] = {elem, eid, cid};
            ops[1] = cid;
            ops[dp] = ku[k];
            spv_insert(m, at++, cop, ops, (uint16_t)nops);
            spv_insert(m, at++, SpvOpLoad, lops, 3);
            gs[g].e[k] = eid;
        }
        free(ops);
    }
    /* each matched load: compares + selects before it, the load itself becomes the copy of the chain's end */
    for (uint32_t i = 0; i < c.nch; i++) {
        if (!c.ch[i].match) continue;
        const chain_info *ci = &c.ch[i];
        const group *g = &gs[grp_of[i]];
        uint32_t ktype[VKB_ICBDYN_NMAX];
        for (uint32_t k = 0; k + 1 < ci->n; k++) ktype[k] = const_of(m, ci->idx_type, k);
        for (uint32_t at = 0; at < m->count; at++) {
            spv_inst *ld = &m->ins[at];
            if (ld->op != SpvOpLoad || ld->n < 4 || ld->w[2] != ci->chain) continue;
            uint32_t T = ld->w[0], res = ld->w[1], cur = g->e[ci->n - 1];
            const spv_inst *tt = &m->ins[spv_find_def(m, T)];
            uint32_t vecn = tt->op == SpvOpTypeVector && old ? tt->w[2] : 0, bvec = vecn ? spv_type_vector(m, tbool, vecn) : 0;
            if (bvec) { /* a type may have been added: the load moved */
                at = (uint32_t)spv_find_def(m, res);
                ld = &m->ins[at];
            }
            for (uint32_t k = ci->n - 1; k-- > 0;) {
                uint32_t q = spv_new_id(m), s = spv_new_id(m), qops[4] = {tbool, q, ci->idx, ktype[k]};
                spv_insert(m, at++, OP_I_EQUAL, qops, 4);
                if (bvec) {
                    uint32_t qv = spv_new_id(m), cops[2 + 4] = {bvec, qv, q, q, q, q};
                    spv_insert(m, at++, SpvOpCompositeConstruct, cops, (uint16_t)(2 + vecn));
                    q = qv;
                }
                uint32_t sops[5] = {T, s, q, g->e[k], cur};
                spv_insert(m, at++, OP_SELECT, sops, 5);
                cur = s;
            }
            ld = &m->ins[at];
            ld->op = OP_COPY_OBJECT;
            ld->n = 4;
            ld->w[0] = T, ld->w[1] = res, ld->w[2] = cur;
            (*loads)++;
        }
    }
    free(grp_of);
    /* the chains have no use left */
    for (uint32_t k = 0; k < nchains; k++) {
        int at = spv_find_def(m, chains[k]);
        if (at >= 0) spv_remove(m, (uint32_t)at);
    }
    if (m->err) {
        *why = "out of memory";
        ret = -1;
        goto done;
    }
    *out_size = spv_write(m, out);
    if (!*out_size) {
        *why = "out of memory";
        ret = -1;
        goto done;
    }
    *why = c.left;
    ret = 1;
done:
    free(gs), free(chains);
    ctx_free(&c);
    return ret;
}
