/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * remat (spirv_remat.h): a descriptor loaded in a loop's cycle and used outside it gets its own access chain and load.
 */
#include "spirv_remat.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { OP_SELECTION_MERGE = 247, OP_LOOP_MERGE = 246, OP_SWITCH = 251, OP_PHI = 245, OP_SAMPLED_IMAGE = 86, OP_IMAGE_WRITE = 99,
       SC_UNIFORM_CONSTANT = 0 };

/* operand slots (w[] index) of an id that names an image / sampler value; 0 when the opcode takes none */
static int image_slots(uint16_t op, int *a, int *b)
{
    *a = *b = -1;
    if (op == OP_SAMPLED_IMAGE) return *a = 2, *b = 3, 2;
    if (op == OP_IMAGE_WRITE) return *a = 0, 1;
    /* OpImageSample* 87-94, OpImageFetch 95, OpImageGather 96, OpImageDrefGather 97, OpImageRead 98, OpImage 100,
     * OpImageQuerySizeLod 103 ... OpImageQuerySamples 107: the image (or sampled image) is the third word */
    if ((op >= 87 && op <= 98) || op == 100 || (op >= 103 && op <= 107)) return *a = 2, 1;
    return 0;
}

typedef struct {
    uint32_t label;   /* block's label id */
    uint32_t first;   /* index of its OpLabel */
    uint32_t succ[2]; /* branch targets (OpSwitch: all, in sw) */
    uint32_t nsucc;
    uint32_t *sw;     /* OpSwitch targets (malloc'd) */
    uint32_t nsw;
} blk;

typedef struct {
    uint32_t header, merge, cont; /* block indices */
} loop;

typedef struct {
    uint32_t use;  /* instruction index of the use */
    int slot;      /* operand slot */
    uint32_t load; /* index of the original OpLoad */
} fix;

static int find_block(const blk *bs, uint32_t n, uint32_t label)
{
    for (uint32_t i = 0; i < n; i++)
        if (bs[i].label == label) return (int)i;
    return -1;
}

int vkb_spv_remat(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *uses, const char **why)
{
    *uses = 0;
    spv_mod m;
    memset(&m, 0, sizeof(m));
    if (spv_parse(&m, code, size) < 0) {
        *why = "not SPIR-V the editor reads";
        spv_free(&m);
        return -1;
    }
    uint32_t bound = m.header[3];
    /* per id: 1 a UniformConstant variable, 2 an access chain into one; and the instruction defining it */
    uint8_t *kind = calloc(bound, 1);
    int32_t *def = malloc(bound * sizeof(int32_t));
    int32_t *blk_of = malloc(m.count * sizeof(int32_t)); /* instruction -> block index (in its function), -1 outside */
    blk *bs = NULL;
    loop *ls = NULL;
    fix *fx = NULL;
    uint32_t nb = 0, cb = 0, nl = 0, cl = 0, nf = 0, cf = 0;
    int ret = 0;
    if (!kind || !def || !blk_of) {
        *why = "out of memory";
        ret = -1;
        goto done;
    }
    for (uint32_t i = 0; i < bound; i++) def[i] = -1;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        uint32_t r = spv_result_id(in);
        if (r && r < bound) def[r] = (int32_t)i;
        if (in->op == SpvOpVariable && in->n >= 4 && in->w[2] == SC_UNIFORM_CONSTANT && in->w[1] < bound) kind[in->w[1]] = 1;
        if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 4 && in->w[2] < bound && kind[in->w[2]] == 1 &&
            in->w[1] < bound)
            kind[in->w[1]] = 2;
    }
    /* functions one at a time: blocks, edges, loops, then the uses */
    for (uint32_t fstart = 0; fstart < m.count; fstart++) {
        blk_of[fstart] = -1;
        if (m.ins[fstart].op != SpvOpFunction) continue;
        uint32_t fend = fstart;
        while (fend < m.count && m.ins[fend].op != SpvOpFunctionEnd) fend++;
        for (uint32_t i = 0; i < nb; i++) free(bs[i].sw);
        nb = 0, nl = 0;
        int cur = -1;
        for (uint32_t i = fstart; i < fend; i++) {
            spv_inst *in = &m.ins[i];
            if (in->op == SpvOpLabel) {
                if (nb == cb) {
                    cb = cb ? cb * 2 : 64;
                    blk *nbs = realloc(bs, cb * sizeof(blk));
                    if (!nbs) { *why = "out of memory"; ret = -1; goto done; }
                    bs = nbs;
                }
                bs[nb] = (blk){in->w[0], i, {0, 0}, 0, NULL, 0};
                cur = (int)nb++;
            }
            blk_of[i] = cur;
            if (cur < 0) continue;
            blk *b = &bs[cur];
            if (in->op == SpvOpBranch && in->n >= 2) b->succ[0] = in->w[0], b->nsucc = 1;
            else if (in->op == SpvOpBranchConditional && in->n >= 4) b->succ[0] = in->w[1], b->succ[1] = in->w[2], b->nsucc = 2;
            else if (in->op == OP_SWITCH && in->n >= 3) {
                b->nsw = 1 + (uint32_t)(in->n - 3) / 2;
                b->sw = malloc(b->nsw * sizeof(uint32_t));
                if (!b->sw) { *why = "out of memory"; ret = -1; goto done; }
                b->sw[0] = in->w[1];
                for (uint32_t k = 1; k < b->nsw; k++) b->sw[k] = in->w[1 + 2 * k];
            } else if (in->op == OP_LOOP_MERGE && in->n >= 3) {
                if (nl == cl) {
                    cl = cl ? cl * 2 : 16;
                    loop *nls = realloc(ls, cl * sizeof(loop));
                    if (!nls) { *why = "out of memory"; ret = -1; goto done; }
                    ls = nls;
                }
                ls[nl++] = (loop){(uint32_t)cur, in->w[0], in->w[1]}; /* merge/continue as labels, mapped below */
            }
        }
        if (fstart < fend) blk_of[fend] = -1;
        if (!nl) {
            fstart = fend;
            continue;
        }
        /* each loop's cycle: blocks reachable from the header without passing the merge (fwd) that reach the continue target */
        uint8_t *cyc = calloc((size_t)nl * nb, 1), *seen = malloc(nb);
        uint32_t *stack = malloc((nb + 1) * sizeof(uint32_t) * 4);
        if (!cyc || !seen || !stack) {
            free(cyc), free(seen), free(stack);
            *why = "out of memory";
            ret = -1;
            goto done;
        }
        for (uint32_t l = 0; l < nl; l++) {
            int mg = find_block(bs, nb, ls[l].merge), ct = find_block(bs, nb, ls[l].cont);
            if (ct < 0) continue;
            memset(seen, 0, nb);
            uint32_t sp = 0;
            stack[sp++] = ls[l].header;
            while (sp) {
                uint32_t x = stack[--sp];
                if (seen[x] || (int)x == mg) continue;
                seen[x] = 1;
                const blk *b = &bs[x];
                for (uint32_t k = 0; k < b->nsucc; k++) {
                    int t = find_block(bs, nb, b->succ[k]);
                    if (t >= 0 && !seen[t] && sp < nb * 4) stack[sp++] = (uint32_t)t;
                }
                for (uint32_t k = 0; k < b->nsw; k++) {
                    int t = find_block(bs, nb, b->sw[k]);
                    if (t >= 0 && !seen[t] && sp < nb * 4) stack[sp++] = (uint32_t)t;
                }
            }
            /* backwards from the continue target, inside fwd: a block is in the cycle when one of its successors is */
            uint8_t *c = cyc + (size_t)l * nb;
            if (seen[ct]) c[ct] = 1;
            for (int changed = 1; changed;) {
                changed = 0;
                for (uint32_t x = 0; x < nb; x++) {
                    if (!seen[x] || c[x]) continue;
                    const blk *b = &bs[x];
                    int in = 0;
                    for (uint32_t k = 0; k < b->nsucc && !in; k++) {
                        int t = find_block(bs, nb, b->succ[k]);
                        in = t >= 0 && c[t];
                    }
                    for (uint32_t k = 0; k < b->nsw && !in; k++) {
                        int t = find_block(bs, nb, b->sw[k]);
                        in = t >= 0 && c[t];
                    }
                    if (in) c[x] = 1, changed = 1;
                }
            }
        }
        /* the uses */
        for (uint32_t i = fstart; i < fend; i++) {
            const spv_inst *in = &m.ins[i];
            int sa, sb;
            if (!image_slots(in->op, &sa, &sb) || blk_of[i] < 0) continue;
            for (int s = 0; s < 2; s++) {
                int slot = s ? sb : sa;
                if (slot < 0 || slot >= in->n - 1) continue;
                uint32_t id = in->w[slot];
                if (id >= bound || def[id] < 0) continue;
                const spv_inst *ld = &m.ins[def[id]];
                if (ld->op != SpvOpLoad || ld->n < 4 || ld->w[2] >= bound || kind[ld->w[2]] != 2) continue;
                int lb = blk_of[def[id]], ub = blk_of[i];
                if (lb < 0 || lb == ub) continue;
                int crosses = 0;
                for (uint32_t l = 0; l < nl && !crosses; l++) {
                    const uint8_t *c = cyc + (size_t)l * nb;
                    crosses = c[lb] && !c[ub];
                }
                if (!crosses) continue;
                if (nf == cf) {
                    cf = cf ? cf * 2 : 32;
                    fix *nfx = realloc(fx, cf * sizeof(fix));
                    if (!nfx) { free(cyc), free(seen), free(stack); *why = "out of memory"; ret = -1; goto done; }
                    fx = nfx;
                }
                fx[nf++] = (fix){i, slot, (uint32_t)def[id]};
            }
        }
        free(cyc), free(seen), free(stack);
        fstart = fend;
    }
    if (!nf) goto done;
    /* from the last use backwards, so earlier indices stay valid: the operand first, then the chain and load before the use */
    for (uint32_t k = nf; k-- > 0;) {
        const fix *f = &fx[k];
        /* fixes of one use come in slot order: the later slot's chain and load went in first, so the use sits further down */
        uint32_t at = f->use;
        for (uint32_t j = k + 1; j < nf && fx[j].use == f->use; j++) at += 2;
        uint32_t ld_type = m.ins[f->load].w[0], chain_id = m.ins[f->load].w[2];
        int32_t ci = def[chain_id];
        uint32_t nops = m.ins[ci].n - 1u;
        uint16_t cop = m.ins[ci].op;
        uint32_t *ops = malloc(nops * sizeof(uint32_t));
        if (!ops) {
            *why = "out of memory";
            ret = -1;
            goto done;
        }
        memcpy(ops, m.ins[ci].w, nops * sizeof(uint32_t));
        uint32_t new_chain = spv_new_id(&m), new_load = spv_new_id(&m);
        ops[1] = new_chain;
        m.ins[at].w[f->slot] = new_load;
        uint32_t lops[3] = {ld_type, new_load, new_chain};
        spv_insert(&m, at, SpvOpLoad, lops, 3);
        spv_insert(&m, at, cop, ops, (uint16_t)nops);
        free(ops);
        if (m.err) {
            *why = "out of memory";
            ret = -1;
            goto done;
        }
    }
    *out_size = spv_write(&m, out);
    if (!*out_size) {
        *why = "out of memory";
        ret = -1;
        goto done;
    }
    *uses = nf;
    ret = 1;
done:
    for (uint32_t i = 0; i < nb; i++) free(bs[i].sw);
    free(bs), free(ls), free(fx), free(kind), free(def), free(blk_of);
    spv_free(&m);
    return ret;
}
