/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * live_samples: data-driven textures are read by live pixels only (see spirv_livesamples.h).
 */
#include "spirv_livesamples.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

static const char MARK[] = "mb-live-samples";
enum { LL_CAP_DEMOTE = 5379, LL_IS_HELPER = 5381, LL_SAMPLED_IMAGE = 86, LL_LOGICAL_NOT = 168, OP_LOOP_MERGE = 246, OP_SELECTION_MERGE = 247, OP_PHI = 245,
       OP_CONSTANT_NULL = 46, NON_UNIFORM = 5300 };
#define MAX_BOUND (1u << 22)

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

static int is_terminator(uint16_t op)
{
    return op == SpvOpBranch || op == SpvOpBranchConditional || op == 251 || op == SpvOpReturn || op == 254 || op == SpvOpKill || op == 255 ||
           op == 4416 /* OpTerminateInvocation */ || op == 4448 || op == 4449;
}

static int store_split_possible(const spv_mod *m, uint32_t at)
{
    uint32_t b = at;
    while (b > 0 && m->ins[b - 1].op != SpvOpLabel) b--;
    if (!b) return 0;
    uint32_t e = at;
    while (e < m->count && !is_terminator(m->ins[e].op)) e++;
    return e < m->count && !(e > at && m->ins[e - 1].op == OP_LOOP_MERGE);
}

/* an image access by opcode: 1 takes its level or texel from the operands, 2 from the neighbours' coordinates, 0 not one */
static int ll_access(uint16_t op)
{
    switch (op) {
    case 88: case 90: case 95: case 98: return 1; /* SampleExplicitLod, SampleDrefExplicitLod, Fetch, Read */
    case 96: case 97: return 1;                   /* Gather, DrefGather: level 0 */
    case 87: case 89: return 2;                   /* SampleImplicitLod, SampleDrefImplicitLod */
    }
    return 0;
}

static void ll_extension(spv_mod *m, const char *name)
{
    uint32_t w[16] = {0}, at = 0;
    size_t l = strlen(name) + 1;
    memcpy(w, name, l);
    for (uint32_t i = 0; i < m->count && m->ins[i].op != SpvOpMemoryModel; i++) {
        if (m->ins[i].op == SpvOpCapability || m->ins[i].op == SpvOpExtension) at = i + 1;
        if (m->ins[i].op == SpvOpExtension && !strncmp((const char *)m->ins[i].w, name, (m->ins[i].n - 1u) * 4u)) return;
    }
    spv_insert(m, at, SpvOpExtension, w, (uint16_t)((l + 3) / 4));
}

int vkb_spv_live_samples(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *sites, unsigned *left,
                      const char **why)
{
    *why = NULL, *out = NULL, *out_size = 0, *sites = *left = 0;
    if (size < 20 || (size & 3) || code[0] != 0x07230203u || code[1] < 0x00010300u) return 0;
    uint32_t bound = code[3];
    if (!bound || bound > MAX_BOUND) {
        *why = "id bound out of range";
        return -1;
    }
    spv_mod m;
    if (spv_parse(&m, code, size) || m.err) {
        spv_free(&m);
        *why = "parse failed";
        return -1;
    }
    /* cls: 1 image type, 2 array of images, 3 pointer to one, 4 a variable of images; taint: an image value that comes from a data-driven index */
    uint8_t *cls = calloc(bound, 1), *nu = calloc(bound, 1), *taint = calloc(bound, 1);
    uint32_t *type = calloc(bound, 4), *list = calloc(m.count + 1, 4);
    int fail = !cls || !nu || !taint || !type || !list, frag = 0, marked = 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < m.count && !fail; i++) {
        const spv_inst *in = &m.ins[i];
        const uint32_t *w = in->w;
        if (in->op == SpvOpModuleProcessed && in->n >= 2 && !strncmp((const char *)w, MARK, (in->n - 1) * 4)) marked = 1;
        if (in->op == SpvOpEntryPoint && in->n >= 3) frag = w[0] == SpvExecutionModelFragment;
        if (in->op == SpvOpDecorate && in->n == 3 && w[1] == NON_UNIFORM && w[0] < bound) nu[w[0]] = 1;
        if (in->op == 25 && w[0] < bound) cls[w[0]] = 1;
        if ((in->op == SpvOpTypeRuntimeArray || in->op == SpvOpTypeArray) && w[0] < bound && w[1] < bound && cls[w[1]] == 1) cls[w[0]] = 2;
        if (in->op == SpvOpTypePointer && in->n == 4 && w[0] < bound && w[2] < bound && cls[w[2]] == 2) cls[w[0]] = 3;
        if (in->op == SpvOpVariable && in->n >= 4 && w[0] < bound && w[1] < bound && cls[w[0]] == 3) cls[w[1]] = 4;
        if (in->op > 39 || in->op < SpvOpTypeVoid) {
            uint32_t r = spv_result_id(in);
            if (r && r < bound && in->n >= 3) type[r] = w[0];
        }
    }
    for (uint32_t i = 0; i < m.count && !fail && frag && !marked; i++) {
        const spv_inst *in = &m.ins[i];
        const uint32_t *w = in->w;
        if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 5 && w[1] < bound && w[2] < bound && cls[w[2]] == 4 &&
            w[3] < bound && (nu[w[3]] || nu[w[1]])) {
            taint[w[1]] = 1;
        } else if ((in->op == SpvOpLoad || in->op == LL_SAMPLED_IMAGE || in->op == 100) && in->n >= 4 && w[1] < bound && w[2] < bound && taint[w[2]])
            taint[w[1]] = 1;
        else if (ll_access(in->op) && in->n >= 4 && w[1] < bound && w[2] < bound && taint[w[2]]) {
            /* an implicit sample: its gradients are taken just before it, when it has no operands of its own and its image no layers */
            int grad = (in->op == 87 && (in->n == 5 || (in->n == 6 && !w[4]))) || (in->op == 89 && (in->n == 6 || (in->n == 7 && !w[5])));
            int ok = ll_access(in->op) == 1;
            if (ll_access(in->op) == 2 && grad) {
                uint32_t st = type[w[2]], it = 0;
                int dt = spv_find_def(&m, st);
                if (dt >= 0 && m.ins[dt].op == 27 /* OpTypeSampledImage */) it = m.ins[dt].w[1];
                dt = it ? spv_find_def(&m, it) : -1;
                ok = dt >= 0 && m.ins[dt].op == 25 && m.ins[dt].n >= 6 && !m.ins[dt].w[4] /* not arrayed */ && w[3] < bound && type[w[3]];
            }
            if (ok && store_split_possible(&m, i)) list[n++] = w[1];
            else ++*left;
        }
    }
    if (!fail && n) {
        uint32_t tb = spv_type_bool(&m);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t at = 0, nul = const_null(&m, type[list[k]]);
            while (at < m.count && (m.ins[at].op < SpvOpFunction || m.ins[at].n < 4 || spv_result_id(&m.ins[at]) != list[k])) at++;
            if (at == m.count) continue;
            uint32_t h = spv_new_id(&m), live = spv_new_id(&m), hw[2] = {tb, h}, nw[3] = {tb, live, h};
            uint32_t lb = at; /* the block's label */
            while (m.ins[lb].op != SpvOpLabel) lb--;
            uint32_t label = m.ins[lb].w[0], run = spv_new_id(&m), merge = spv_new_id(&m), raw = spv_new_id(&m), t = m.ins[at].w[0];
            uint32_t sm[2] = {merge, 0}, bc[3] = {live, run, merge}, ph[6] = {t, list[k], raw, run, nul, label};
            if (ll_access(m.ins[at].op) == 2) {
                uint32_t dref = m.ins[at].op == 89, co = m.ins[at].w[3], ct = type[co], x = spv_new_id(&m), y = spv_new_id(&m);
                uint32_t xw[3] = {ct, x, co}, yw[3] = {ct, y, co}, e[8] = {t, list[k], m.ins[at].w[2], co}, en = 4;
                if (dref) e[en++] = m.ins[at].w[4];
                e[en++] = 4 /* Grad */, e[en++] = x, e[en++] = y;
                spv_remove(&m, at);
                spv_insert(&m, at, dref ? 90 : 88, e, (uint16_t)en);
                spv_insert(&m, at++, 207 /* OpDPdx */, xw, 3);
                spv_insert(&m, at++, 208 /* OpDPdy */, yw, 3);
            }
            spv_insert(&m, at++, LL_IS_HELPER, hw, 2);
            spv_insert(&m, at++, LL_LOGICAL_NOT, nw, 3);
            spv_insert(&m, at++, OP_SELECTION_MERGE, sm, 2);
            spv_insert(&m, at++, SpvOpBranchConditional, bc, 3);
            spv_insert(&m, at++, SpvOpLabel, &run, 1);
            m.ins[at++].w[1] = raw;
            spv_insert(&m, at++, SpvOpBranch, &merge, 1);
            spv_insert(&m, at++, SpvOpLabel, &merge, 1);
            spv_insert(&m, at, OP_PHI, ph, 6);
            uint32_t end = at;
            for (uint32_t i = 0; i < m.count; i++) {
                spv_inst *in = &m.ins[i];
                if (in->op != OP_PHI || (i >= lb && i <= end)) continue;
                for (uint32_t q = 3; q + 1 < in->n; q += 2)
                    if (in->w[q] == label) in->w[q] = merge;
            }
            ++*sites;
        }
        { /* a sampled image is used only in the block that makes it: made again where a split moved its use away */
            uint32_t nb = m.header[3], *blk = calloc(nb, 4), *def = calloc((size_t)nb * 2, 4), b = 0;
            if (!blk || !def) m.err = 1;
            for (uint32_t i = 0; i < m.count && !m.err; i++) {
                spv_inst *in = &m.ins[i];
                if (in->op == SpvOpLabel) b++;
                if (in->op == LL_SAMPLED_IMAGE && in->w[1] < nb) blk[in->w[1]] = b, def[in->w[1] * 2] = in->w[2], def[in->w[1] * 2 + 1] = in->w[3];
                uint32_t u = (ll_access(in->op) || in->op == 100 /* OpImage */ || in->op == 105 /* QueryLod */) && in->n >= 4 ? in->w[2] : 0;
                if (!u || u >= nb || !blk[u] || blk[u] == b) continue;
                int di = spv_find_def(&m, u);
                if (di < 0) continue;
                uint32_t c[4] = {m.ins[di].w[0], spv_new_id(&m), def[u * 2], def[u * 2 + 1]}, d[2] = {c[1], NON_UNIFORM};
                int far_nu = u < bound && nu[u];
                m.ins[i].w[2] = c[1];
                spv_insert(&m, i++, LL_SAMPLED_IMAGE, c, 4);
                if (far_nu) spv_insert(&m, spv_annotations_end(&m), SpvOpDecorate, d, 2), i++;
            }
            free(blk), free(def);
        }
        if (!spv_has_capability(&m, LL_CAP_DEMOTE)) spv_add_capability(&m, LL_CAP_DEMOTE);
        ll_extension(&m, "SPV_EXT_demote_to_helper_invocation");
        uint32_t mk[(sizeof(MARK) + 3) / 4] = {0};
        memcpy(mk, MARK, sizeof(MARK));
        spv_insert(&m, debug_end(&m), SpvOpModuleProcessed, mk, (uint16_t)((sizeof(MARK) + 3) / 4));
    }
    free(cls), free(nu), free(taint), free(type), free(list);
    int r = 0;
    if (fail || m.err) *why = "out of memory", r = -1;
    else if (*sites) {
        *out_size = spv_write(&m, out);
        r = *out_size ? 1 : -1;
        if (r < 0) *why = "write failed";
    }
    spv_free(&m);
    return r;
}
