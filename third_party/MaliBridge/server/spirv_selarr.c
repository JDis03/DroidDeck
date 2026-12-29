/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * See spirv_selarr.h.
 */
#include "spirv_selarr.h"

#include <stdlib.h>
#include <string.h>

enum {
    OP_NAME = 5, OP_MEMBERNAME = 6, OP_ENTRYPOINT = 15, OP_TBOOL = 20, OP_TINT = 21, OP_TFLOAT = 22, OP_TARRAY = 28, OP_TPTR = 32,
    OP_CONST = 43, OP_CCOMP = 44, OP_FUNCTION = 54, OP_FUNCEND = 56, OP_VAR = 59, OP_LOAD = 61, OP_STORE = 62, OP_AC = 65, OP_IBAC = 66,
    OP_DECORATE = 71, OP_MEMBERDECORATE = 72, OP_COMPCONSTRUCT = 80, OP_COPYOBJ = 83, OP_FNEG = 127, OP_FSUB = 131, OP_FMUL = 133,
    OP_SELECT = 169, OP_IEQUAL = 170, OP_LOOPMERGE = 246, OP_LABEL = 248, OP_BRANCH = 249, OP_DECORATEID = 332, OP_DECORATESTRING = 5632,
    SC_PRIVATE = 6, SC_FUNCTION = 7, MAXN = 32
};

static int is_deriv(uint32_t op) { return (op >= 207 && op <= 208) || (op >= 210 && op <= 211) || (op >= 213 && op <= 214); }
static int is_annot(uint32_t op)
{
    return op == OP_NAME || op == OP_MEMBERNAME || op == OP_ENTRYPOINT || op == OP_DECORATE || op == OP_MEMBERDECORATE || op == OP_DECORATEID ||
           op == OP_DECORATESTRING;
}
/* where the result id is (0: none). Instructions without a result: every one a fragment/compute module of a game can hold; any other
 * opcode is taken to have a result type and a result (word 2), and a definition is kept only the first time an id is seen as a result,
 * so a wrong guess can never move one (SPIR-V defines an id before it uses it, labels and phi operands aside, which come after). */
static unsigned res_pos(uint32_t op)
{
    static const uint16_t none[] = {0, 2, 3, 4, 5, 6, 8, 10, 14, 15, 16, 17, 62, 63, 64, 71, 72, 74, 75, 99, 218, 219, 220, 221, 224, 225, 228,
                                    246, 247, 249, 250, 251, 252, 253, 254, 255, 256, 257, 317, 330, 331, 332, 4416, 5380, 5632, 5633};
    if (op == OP_LABEL || (op >= 19 && op <= 38 && op != 39) || op == 11 || op == 7 || op == 73) return 1;
    for (unsigned i = 0; i < sizeof(none) / sizeof(none[0]); i++)
        if (none[i] == op) return 0;
    return 2;
}

/* word k of an instruction that is a literal, not an id (the ones a game's module has; an id-looking literal anywhere else only makes
 * this pass leave an array alone) */
static int lit_pos(uint32_t op, uint32_t k)
{
    switch (op) {
    case OP_NAME: case OP_MEMBERNAME: case OP_DECORATE: case OP_MEMBERDECORATE: case 5632: case 7: case 11: case 3: case 4: case 10: case 17: case 14: return 1;
    case 8: return k >= 2;                         /* OpLine */
    case OP_ENTRYPOINT: return k <= 2;             /* model, name words: a name word equal to an id stays a (conservative) use */
    case 16: case 331: return k >= 2;              /* OpExecutionMode */
    case OP_CONST: case 50: return k >= 3;
    case 12: return k == 4;                        /* OpExtInst: instruction number */
    case 81: return k >= 4;                        /* OpCompositeExtract indices */
    case 82: return k >= 5;                        /* OpCompositeInsert */
    case 79: return k >= 5;                        /* OpVectorShuffle */
    case OP_LOOPMERGE: return k >= 3;
    case 247: return k >= 2;                       /* OpSelectionMerge */
    case 250: return k >= 4;                       /* OpBranchConditional weights */
    case 251: return k >= 3 && (k & 1);            /* OpSwitch literals */
    case OP_LOAD: return k >= 4;
    case OP_STORE: return k >= 3;
    case OP_TINT: case OP_TFLOAT: return k >= 2;
    case 23: return k == 3;                        /* OpTypeVector count */
    case 24: return k == 3;                        /* OpTypeMatrix */
    case 25: return k >= 3;                        /* OpTypeImage */
    case OP_TPTR: return k == 2;
    case OP_VAR: return k == 3;
    case OP_FUNCTION: return k == 3;
    default: return 0;
    }
}

typedef struct {
    const uint32_t *w;
    size_t n;
    uint32_t bound;
    uint32_t *def;   /* id -> word offset of its definition (0: none seen) */
    uint32_t *uses;  /* id -> words naming it, the definition's own result word left out */
    uint32_t *user;  /* id -> the last instruction naming it */
    uint32_t *blk;   /* label id -> word offset of its block's terminator */
} mod;

static int parse(mod *m)
{
    const uint32_t *w = m->w;
    size_t i;
    m->def = calloc(m->bound, 4), m->uses = calloc(m->bound, 4), m->user = calloc(m->bound, 4), m->blk = calloc(m->bound, 4);
    if (!m->def || !m->uses || !m->user || !m->blk) return -1;
    uint32_t curlab = 0;
    for (i = 5; i < m->n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16, rp = res_pos(op);
        if (!wc || i + wc > m->n) return -1;
        if (rp && rp < wc && w[i + rp] < m->bound && !m->def[w[i + rp]]) m->def[w[i + rp]] = (uint32_t)i;
        if (op == OP_LABEL) curlab = w[i + 1];
        if ((op == OP_BRANCH || op == 250 || op == 251 || op == 252 || op == 253 || op == 254 || op == 255 || op == 4416) && curlab < m->bound)
            m->blk[curlab] = (uint32_t)i, curlab = 0;
    }
    for (i = 5; i < m->n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16, rp = res_pos(op);
        for (uint32_t k = 1; k < wc; k++) {
            uint32_t v = w[i + k];
            if (v >= m->bound || (k == rp && m->def[v] == i) || lit_pos(op, k)) continue;
            m->uses[v]++, m->user[v] = (uint32_t)i;
        }
    }
    return 0;
}
static void unparse(mod *m) { free(m->def), free(m->uses), free(m->user), free(m->blk); }

typedef struct {
    uint32_t var, n, sc, elem, init;
    uint32_t e[MAXN];        /* element value ids */
    uint32_t stoff[MAXN];    /* Function: the stores' offsets */
    int bad;
} arr;

/* the block (label id) each instruction offset of a function is in: walked on demand */
static uint32_t block_of(const mod *m, size_t at)
{
    uint32_t lab = 0;
    for (size_t i = 5; i < m->n && i <= at; i += m->w[i] >> 16)
        if ((m->w[i] & 0xffff) == OP_LABEL) lab = m->w[i + 1];
    return lab;
}

static int const_u32(const mod *m, uint32_t id, uint32_t *val)
{
    if (id >= m->bound || !m->def[id]) return 0;
    const uint32_t *d = m->w + m->def[id];
    if ((d[0] & 0xffff) != OP_CONST || (d[0] >> 16) != 4) return 0;
    const uint32_t *t = m->w + m->def[d[1]];
    if (!m->def[d[1]] || (t[0] & 0xffff) != OP_TINT || t[2] != 32) return 0;
    *val = d[3];
    return 1;
}

/* derivneg on a module (in place) */
static int grad_only(const mod *m, uint32_t v, int depth)
{
    if (depth > 3 || !m->uses[v]) return 0;
    const uint32_t *w = m->w;
    unsigned seen = 0;
    for (size_t i = 5; i < m->n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16, k, hit = 0;
        for (k = 1; k < wc; k++) hit += w[i + k] == v && !(k == 2 && m->def[v] == i) && !lit_pos(op, k);
        if (!hit) continue;
        seen += hit;
        if (op == OP_FMUL || op == OP_COMPCONSTRUCT) {
            if (w[i + 1] == v || w[i + 2] == v || !grad_only(m, w[i + 2], depth + 1)) return 0;
        } else if (op >= 87 && op <= 94) { /* image samples: v only as a Grad operand */
            unsigned mpos = (op == 89 || op == 90 || op == 93 || op == 94) ? 6 : 5;
            if (mpos >= wc || w[i + 1] == v || w[i + 2] == v || w[i + 3] == v || w[i + 4] == v || (mpos == 6 && w[i + 5] == v)) return 0;
            uint32_t mask = w[i + mpos], g = mpos + 1 + !!(mask & 1) + !!(mask & 2);
            if (!(mask & 4) || g + 1 >= wc || w[i + mpos] == v) return 0;
            for (k = mpos + 1; k < wc; k++)
                if (w[i + k] == v && k != g && k != g + 1) return 0;
        } else
            return 0;
    }
    return seen == m->uses[v];
}

static void derivneg(uint32_t *w, size_t n, uint32_t bound, vkb_selarr_stats *st)
{
    mod m = {w, n, bound};
    if (parse(&m) < 0) goto out;
    enum { SLOTS = 64 };
    struct { uint32_t op, x, r; } seen[SLOTS];
    unsigned ns = 0;
    uint32_t fl = 0, negz = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (op == OP_TFLOAT && wc == 3 && w[i + 2] == 32) fl = w[i + 1];
        if (op == OP_CONST && wc == 4 && fl && w[i + 1] == fl && w[i + 3] == 0x80000000u) negz = w[i + 2];
        if (op == OP_LABEL) ns = 0;
        if (!is_deriv(op) || wc != 4 || w[i + 1] != fl || !fl) continue;
        uint32_t x = w[i + 3], r = w[i + 2], base = 0, j;
        for (j = 0; j < ns; j++)
            if (seen[j].op == op && seen[j].x == x) break;
        if (j < ns) {
            if (grad_only(&m, r, 0)) w[i] = 4u << 16 | OP_COPYOBJ, w[i + 3] = seen[j].r, st->dup++;
            continue;
        }
        if (ns < SLOTS) seen[ns].op = op, seen[ns].x = x, seen[ns++].r = r;
        if (x < bound && m.def[x]) {
            const uint32_t *d = w + m.def[x];
            if ((d[0] & 0xffff) == OP_FSUB && (d[0] >> 16) == 5 && negz && d[3] == negz) base = d[4];
            if ((d[0] & 0xffff) == OP_FNEG && (d[0] >> 16) == 4) base = d[3];
        }
        if (!base) continue;
        for (j = 0; j < ns; j++)
            if (seen[j].op == op && seen[j].x == base) break;
        if (j < ns && grad_only(&m, r, 0)) w[i] = 4u << 16 | OP_FNEG, w[i + 3] = seen[j].r, st->neg++;
    }
out:
    unparse(&m);
}

/* 1: block a dominates block x in the function holding word offset 'in' (0: no, -1: not worked out). Iterative sets, <= 1024 blocks. */
static int dominates(const mod *m, size_t in, uint32_t a, uint32_t x)
{
    const uint32_t *w = m->w;
    size_t fs = 0, fe = m->n, i;
    for (i = 5; i < m->n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        if (op == OP_FUNCTION && i <= in) fs = i;
        if (op == OP_FUNCEND && i > in) { fe = i; break; }
    }
    if (!fs) return -1;
    enum { MAXB = 1024 };
    uint32_t nb = 0, *lab = malloc(MAXB * 4), *idx = calloc(m->bound, 4);
    uint32_t (*succ)[2] = NULL;
    uint64_t *dom = NULL;
    int r = -1;
    if (!lab || !idx) goto out;
    for (i = fs; i < fe; i += w[i] >> 16)
        if ((w[i] & 0xffff) == OP_LABEL) {
            if (nb == MAXB) goto out;
            idx[w[i + 1]] = nb + 1, lab[nb++] = w[i + 1];
        }
    if (!nb || !idx[a] || !idx[x]) goto out;
    size_t words = (nb + 63) / 64;
    if (!(dom = malloc((size_t)nb * words * 8))) goto out;
    for (uint32_t b = 0; b < nb; b++) memset(dom + b * words, b ? 0xff : 0, words * 8);
    dom[0] = 1;
    for (int changed = 1, iter = 0; changed && iter < 1000; iter++) {
        changed = 0;
        for (uint32_t b = 1; b < nb; b++) { /* new = {b} + intersection of the predecessors' sets */
            uint64_t tmp[MAXB / 64];
            int any = 0;
            for (uint32_t p = 0; p < nb; p++) {
                uint32_t t = m->blk[lab[p]], op = t ? w[t] & 0xffff : 0, wc = t ? w[t] >> 16 : 0, is = 0;
                if (op == OP_BRANCH) is = w[t + 1] == lab[b];
                else if (op == 250) is = w[t + 2] == lab[b] || w[t + 3] == lab[b];
                else if (op == 251) { is = w[t + 2] == lab[b]; for (uint32_t k = 4; k < wc; k += 2) is |= w[t + k] == lab[b]; }
                if (!is) continue;
                if (!any) memcpy(tmp, dom + p * words, words * 8), any = 1;
                else for (size_t q = 0; q < words; q++) tmp[q] &= dom[p * words + q];
            }
            if (!any) memset(tmp, 0, words * 8);
            tmp[b / 64] |= 1ull << (b % 64);
            if (memcmp(tmp, dom + b * words, words * 8)) memcpy(dom + b * words, tmp, words * 8), changed = 1;
        }
    }
    uint32_t ia = idx[a] - 1, ix = idx[x] - 1;
    r = (int)(dom[ix * words + ia / 64] >> (ia % 64) & 1);
out:
    free(lab), free(idx), free(succ), free(dom);
    return r;
}

int vkb_spv_selarr(const uint32_t *w, size_t size, unsigned parts, uint32_t **out, size_t *out_size, vkb_selarr_stats *st)
{
    vkb_selarr_stats dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof(*st));
    *out = NULL, *out_size = 0;
    size_t n = size / 4, i;
    if (!w || n < 5 || (size & 3) || w[0] != 0x07230203u || !w[3] || w[3] >= 1u << 22) return -1;
    mod m = {w, n, w[3]};
    arr *a = NULL;
    unsigned na = 0, cap = 0;
    int ret = 0;
    uint32_t boolt = 0, *drop = NULL, *ldarr = NULL, *o = NULL;
    if (parse(&m) < 0) { ret = -1; goto out; }
    if (!(parts & VKB_SELARR_ARRAYS)) goto out;
    /* candidate arrays */
    for (i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (op == OP_TBOOL) boolt = w[i + 1];
        if (op != OP_VAR || wc < 4 || (w[i + 3] != SC_PRIVATE && w[i + 3] != SC_FUNCTION)) continue;
        const uint32_t *pt = m.def[w[i + 1]] ? w + m.def[w[i + 1]] : NULL;
        if (!pt || (pt[0] & 0xffff) != OP_TPTR) continue;
        const uint32_t *at = m.def[pt[3]] ? w + m.def[pt[3]] : NULL;
        uint32_t len;
        if (!at || (at[0] & 0xffff) != OP_TARRAY || !const_u32(&m, at[3], &len) || len < 2 || len > MAXN) continue;
        if (na == cap && !(a = realloc(a, (cap = cap ? cap * 2 : 8) * sizeof(*a)))) { ret = -1; goto out; }
        memset(&a[na], 0, sizeof(*a));
        a[na].var = w[i + 2], a[na].n = len, a[na].sc = w[i + 3], a[na].elem = at[2], a[na].init = wc >= 5 ? w[i + 4] : 0;
        memset(a[na].e, 0, sizeof(a[na].e));
        na++;
    }
    if (!na || !boolt) goto out;
    drop = calloc(m.bound, 4);  /* chain id -> 1: dropped */
    ldarr = calloc(m.bound, 4); /* load id -> 1 + array index */
    uint32_t *ldidx = calloc(m.bound, 4);
    if (!drop || !ldarr || !ldidx) { free(ldidx); ret = -1; goto out; }
    for (unsigned v = 0; v < na; v++) {
        arr *A = &a[v];
        unsigned refs = 0, nd = 0;
        /* every word naming the variable: chains on it (one index), annotations; anything else -> left alone */
        for (i = 5; i < n && !A->bad; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
            for (uint32_t k = 1; k < wc; k++) {
                if (w[i + k] != A->var || (op == OP_VAR && k == 2) || lit_pos(op, k)) continue;
                refs++;
                if (is_annot(op)) continue;
                if ((op != OP_AC && op != OP_IBAC) || k != 3 || wc != 5) { A->bad = 1; break; }
                uint32_t c = w[i + 2], idx = w[i + 4], kv;
                if (m.uses[c] != 1) { A->bad = 1; break; }
                const uint32_t *u = w + m.user[c];
                if (const_u32(&m, idx, &kv)) {
                    if (A->sc != SC_FUNCTION || u[0] != (3u << 16 | OP_STORE) || u[1] != c || kv >= A->n || A->e[kv]) { A->bad = 1; break; }
                    A->e[kv] = u[2], A->stoff[kv] = m.user[c];
                } else {
                    if (u[0] != (4u << 16 | OP_LOAD) || u[3] != c || u[1] != A->elem) { A->bad = 1; break; }
                    nd++;
                }
            }
        }
        if (A->bad || !nd || refs != m.uses[A->var]) { A->bad = 1; continue; }
        if (A->sc == SC_PRIVATE) {
            const uint32_t *ci = A->init && m.def[A->init] ? w + m.def[A->init] : NULL;
            if (!ci || (ci[0] & 0xffff) != OP_CCOMP || (ci[0] >> 16) != 3 + A->n) { A->bad = 1; continue; }
            for (uint32_t k = 0; k < A->n; k++) A->e[k] = ci[3 + k];
        } else {
            /* every element stored, all stores in one block b; every read in a block b dominates, after the stores when in b */
            uint32_t b = 0, last = 0;
            for (uint32_t k = 0; k < A->n; k++) {
                if (!A->e[k]) { A->bad = 1; break; }
                uint32_t bk = block_of(&m, A->stoff[k]);
                if (k && bk != b) { A->bad = 1; break; }
                b = bk;
                if (A->stoff[k] > last) last = A->stoff[k];
            }
            if (A->bad || !b) { A->bad = 1; continue; }
            for (i = 5; i < n && !A->bad; i += w[i] >> 16) {
                uint32_t op = w[i] & 0xffff, kv;
                if ((op != OP_AC && op != OP_IBAC) || (w[i] >> 16) != 5 || w[i + 3] != A->var || const_u32(&m, w[i + 4], &kv)) continue;
                size_t ld = m.user[w[i + 2]];
                uint32_t lb = block_of(&m, ld);
                if (lb == b ? ld < last : dominates(&m, m.def[A->var], b, lb) != 1) A->bad = 1;
            }
            if (A->bad) continue;
        }
        for (i = 5; i < n; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, kv;
            if ((op != OP_AC && op != OP_IBAC) || (w[i] >> 16) != 5 || w[i + 3] != A->var || const_u32(&m, w[i + 4], &kv)) continue;
            drop[w[i + 2]] = 1;
            uint32_t ld = w[m.user[w[i + 2]] + 2];
            ldarr[ld] = v + 1, ldidx[ld] = w[i + 4];
        }
        st->arrays++;
    }
    if (!st->arrays) { free(ldidx); goto out; }
    /* index constants: the index's own type, 0 .. n-2 */
    uint32_t bound = m.bound;
    struct { uint32_t type, val, id; } kc[256];
    unsigned nk = 0, nnew = 0;
    size_t extra = 0;
    for (uint32_t id = 0; id < m.bound; id++) {
        if (!ldarr[id]) continue;
        arr *A = &a[ldarr[id] - 1];
        uint32_t idx = ldidx[id], it = m.def[idx] ? w[m.def[idx] + 1] : 0;
        if (!it) { free(ldidx); ret = 0; st->arrays = 0; goto out; }
        for (uint32_t k = 0; k + 1 < A->n; k++) {
            unsigned j;
            for (j = 0; j < nk; j++)
                if (kc[j].type == it && kc[j].val == k) break;
            if (j < nk) continue;
            if (nk == 256) { free(ldidx); st->arrays = 0; goto out; }
            uint32_t found = 0;
            for (i = 5; i < n && !found; i += w[i] >> 16)
                if (w[i] == (4u << 16 | OP_CONST) && w[i + 1] == it && w[i + 3] == k) found = w[i + 2];
            if (!found) found = bound++, nnew++;
            kc[nk].type = it, kc[nk].val = k, kc[nk++].id = found;
        }
        extra += (size_t)(A->n - 1) * 11;
        st->loads++, st->selects += A->n - 1;
    }
    st->consts = nnew;
    size_t on = n + extra + (size_t)nnew * 4;
    if (!(o = malloc(on * 4))) { free(ldidx); ret = -1; goto out; }
    memcpy(o, w, 20);
    size_t p = 5;
    int placed = 0;
    for (i = 5; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (op == OP_FUNCTION && !placed) {
            placed = 1;
            for (unsigned j = 0; j < nk; j++)
                if (kc[j].id >= m.bound) o[p++] = 4u << 16 | OP_CONST, o[p++] = kc[j].type, o[p++] = kc[j].id, o[p++] = kc[j].val;
        }
        if ((op == OP_AC || op == OP_IBAC) && wc == 5 && drop[w[i + 2]]) continue;
        if (op == OP_LOAD && wc == 4 && ldarr[w[i + 2]]) {
            arr *A = &a[ldarr[w[i + 2]] - 1];
            uint32_t idx = ldidx[w[i + 2]], it = w[m.def[idx] + 1], cur = A->e[A->n - 1];
            for (int k = (int)A->n - 2; k >= 0; k--) {
                uint32_t kid = 0;
                for (unsigned j = 0; j < nk; j++)
                    if (kc[j].type == it && kc[j].val == (uint32_t)k) kid = kc[j].id;
                uint32_t c = bound++, s = k ? bound++ : w[i + 2];
                o[p++] = 5u << 16 | OP_IEQUAL, o[p++] = boolt, o[p++] = c, o[p++] = idx, o[p++] = kid;
                o[p++] = 6u << 16 | OP_SELECT, o[p++] = w[i + 1], o[p++] = s, o[p++] = c, o[p++] = A->e[k], o[p++] = cur;
                cur = s;
            }
            continue;
        }
        memcpy(o + p, w + i, (size_t)wc * 4), p += wc;
    }
    free(ldidx);
    if (!placed || p > on) { free(o), o = NULL, ret = -1; goto out; }
    o[3] = bound;
    if (parts & VKB_SELARR_DERIV) derivneg(o, p, bound, st);
    *out = o, *out_size = p * 4, ret = 1;
    o = NULL;
out:
    free(o), free(a), free(drop), free(ldarr);
    unparse(&m);
    if (ret == 0 && !st->arrays && (parts & VKB_SELARR_DERIV)) { /* derivneg alone */
        if (!w || n < 5) return ret;
        uint32_t *c = malloc(size);
        if (!c) return -1;
        memcpy(c, w, size);
        derivneg(c, n, w[3], st);
        if (st->neg || st->dup) { *out = c, *out_size = size; return 1; }
        free(c);
    }
    return ret;
}
