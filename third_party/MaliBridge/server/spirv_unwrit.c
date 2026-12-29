/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * unwritten_rt (MK-53): the colour Locations a fragment shader writes, and the imitation's rewrite (spirv_unwrit.h).
 */
#include "spirv_unwrit.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

#define MAX_OUT 64

typedef struct {
    uint32_t var, ptr, pointee, loc, len;
    int has_loc, builtin;
} outvar;

/* Calls fn(op, operands, n operands, ctx) for every instruction after the header; 0 when a word count runs past the end */
static int walk(const uint32_t *w, size_t nw, void (*fn)(uint32_t, const uint32_t *, uint32_t, void *), void *ctx)
{
    for (size_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffffu;
        if (!n || i + n > nw) return 0;
        fn(op, w + i + 1, n - 1, ctx);
        i += n;
    }
    return 1;
}

typedef struct {
    outvar o[MAX_OUT];
    uint32_t n;
    int frag, overflow;
} scan;

static outvar *find_var(scan *s, uint32_t id)
{
    for (uint32_t i = 0; i < s->n; i++)
        if (s->o[i].var == id) return &s->o[i];
    return NULL;
}

static void pass_vars(uint32_t op, const uint32_t *a, uint32_t n, void *ctx)
{
    scan *s = ctx;
    if (op == SpvOpEntryPoint && n >= 1 && a[0] == SpvExecutionModelFragment) s->frag = 1;
    if (op != SpvOpVariable || n < 3 || a[2] != SpvStorageClassOutput) return;
    if (s->n == MAX_OUT) {
        s->overflow = 1;
        return;
    }
    memset(&s->o[s->n], 0, sizeof(s->o[0]));
    s->o[s->n].ptr = a[0], s->o[s->n].var = a[1], s->o[s->n].len = 1;
    s->n++;
}

static void pass_decor(uint32_t op, const uint32_t *a, uint32_t n, void *ctx)
{
    scan *s = ctx;
    if (op == SpvOpDecorate && n >= 2) {
        outvar *v = find_var(s, a[0]);
        if (!v) return;
        if (a[1] == SpvDecorationLocation && n >= 3) v->loc = a[2], v->has_loc = 1;
        if (a[1] == SpvDecorationBuiltIn) v->builtin = 1;
    } else if (op == SpvOpTypePointer && n >= 3) {
        for (uint32_t i = 0; i < s->n; i++)
            if (s->o[i].ptr == a[0]) s->o[i].pointee = a[2];
    }
}

typedef struct {
    scan *s;
    uint32_t want; /* the id looked for */
    uint32_t op, a1, a2;
    int found;
} def;

static void pass_def(uint32_t op, const uint32_t *a, uint32_t n, void *ctx)
{
    def *d = ctx;
    if (d->found) return;
    /* types: result id first; constants: type then result id */
    if ((op == SpvOpTypeArray || op == SpvOpTypeStruct || op == SpvOpTypeRuntimeArray || op == SpvOpTypeVector || op == SpvOpTypeFloat ||
         op == SpvOpTypeInt || op == SpvOpTypeBool) && n >= 1 && a[0] == d->want)
        d->found = 1, d->op = op, d->a1 = n > 1 ? a[1] : 0, d->a2 = n > 2 ? a[2] : 0;
    else if (op == SpvOpConstant && n >= 3 && a[1] == d->want)
        d->found = 1, d->op = op, d->a1 = a[2], d->a2 = 0;
}

uint32_t vkb_spv_out_locations(const uint32_t *code, size_t bytes, int *frag)
{
    scan s;
    s.n = 0, s.frag = 0, s.overflow = 0;
    if (frag) *frag = 0;
    if (!code || bytes < 20 || bytes % 4 || code[0] != 0x07230203u) return VKB_SPV_OUT_ALL;
    size_t nw = bytes / 4;
    if (!walk(code, nw, pass_vars, &s)) return VKB_SPV_OUT_ALL;
    if (frag) *frag = s.frag;
    if (s.overflow) return VKB_SPV_OUT_ALL;
    if (!s.n) return 0;
    walk(code, nw, pass_decor, &s);
    uint32_t mask = 0;
    for (uint32_t i = 0; i < s.n; i++) {
        outvar *v = &s.o[i];
        if (v->builtin) continue;
        if (!v->has_loc || !v->pointee) return VKB_SPV_OUT_ALL;
        def d = {&s, v->pointee, 0, 0, 0, 0};
        walk(code, nw, pass_def, &d);
        if (!d.found || d.op == SpvOpTypeStruct || d.op == SpvOpTypeRuntimeArray) return VKB_SPV_OUT_ALL;
        if (d.op == SpvOpTypeArray) {
            def c = {&s, d.a2, 0, 0, 0, 0};
            walk(code, nw, pass_def, &c);
            if (!c.found || c.op != SpvOpConstant || !c.a1) return VKB_SPV_OUT_ALL;
            def e = {&s, d.a1, 0, 0, 0, 0}; /* an array of arrays or structs: not a fragment output we can place */
            walk(code, nw, pass_def, &e);
            if (!e.found || e.op == SpvOpTypeArray || e.op == SpvOpTypeStruct) return VKB_SPV_OUT_ALL;
            v->len = c.a1;
        }
        for (uint64_t l = v->loc; l < (uint64_t)v->loc + v->len && l < 32; l++) mask |= 1u << l;
        if ((uint64_t)v->loc + v->len > 32) return VKB_SPV_OUT_ALL;
    }
    return mask;
}

int vkb_spv_add_zero_outputs(const uint32_t *code, size_t bytes, uint32_t locs, uint32_t **out, size_t *out_bytes)
{
    *out = NULL, *out_bytes = 0;
    if (!locs) return 0;
    spv_mod m;
    if (spv_parse(&m, code, bytes) != 0) return -1;
    int ep = -1, eps = 0;
    for (uint32_t i = 0; i < m.count; i++)
        if (m.ins[i].op == SpvOpEntryPoint) {
            eps++;
            if (m.ins[i].w[0] == SpvExecutionModelFragment) ep = (int)i;
        }
    if (ep < 0 || eps != 1) {
        spv_free(&m);
        return -1;
    }
    uint32_t fn = m.ins[ep].w[1];
    uint32_t f32 = spv_type_float(&m, 32), v4 = spv_type_vector(&m, f32, 4), ptr = spv_type_pointer(&m, SpvStorageClassOutput, v4);
    uint32_t zero = spv_const_f32(&m, 0.0f), z4 = spv_new_id(&m);
    uint32_t cc[6] = {v4, z4, zero, zero, zero, zero};
    spv_insert(&m, spv_types_end(&m), SpvOpConstantComposite, cc, 6);
    uint32_t vars[32], nv = 0;
    for (uint32_t l = 0; l < 32; l++) {
        if (!(locs >> l & 1)) continue;
        uint32_t id = spv_new_id(&m), vop[3] = {ptr, id, SpvStorageClassOutput}, dop[3] = {id, SpvDecorationLocation, l};
        spv_insert(&m, spv_types_end(&m), SpvOpVariable, vop, 3);
        spv_insert(&m, spv_annotations_end(&m), SpvOpDecorate, dop, 3);
        spv_add_interface(&m, id);
        vars[nv++] = id;
    }
    /* the stores: the entry function's first block, after its OpVariables */
    int at = -1;
    for (uint32_t i = 0; i < m.count; i++)
        if (m.ins[i].op == SpvOpFunction && m.ins[i].w[1] == fn) {
            uint32_t k = i + 1;
            while (k < m.count && m.ins[k].op == SpvOpFunctionParameter) k++;
            if (k < m.count && m.ins[k].op == SpvOpLabel) k++;
            while (k < m.count && (m.ins[k].op == SpvOpVariable || m.ins[k].op == SpvOpLine || m.ins[k].op == SpvOpNoLine)) k++;
            at = (int)k;
            break;
        }
    if (at < 0 || m.err) {
        spv_free(&m);
        return -1;
    }
    for (uint32_t k = 0; k < nv; k++) {
        uint32_t sop[2] = {vars[k], z4};
        spv_insert(&m, (uint32_t)at + k, SpvOpStore, sop, 2);
    }
    size_t ob = m.err ? 0 : spv_write(&m, out);
    spv_free(&m);
    if (!ob) return -1;
    *out_bytes = ob;
    return 1;
}
