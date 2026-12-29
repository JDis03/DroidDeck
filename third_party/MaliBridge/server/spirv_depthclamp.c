/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * gl_Position.z clamped into [0, w] in the last pre-rasterization stage (see spirv_depthclamp.h).
 * At each site, for a block member (a loose output is the variable itself):
 *   %p  = OpAccessChain %_ptr_Output_v4float %out %uint_k
 *   %v  = OpLoad %v4float %p
 *   %z  = OpCompositeExtract %float %v 2
 *   %w  = OpCompositeExtract %float %v 3
 *   %m  = OpExtInst %float %glsl FMin %z %w
 *   %c  = OpExtInst %float %glsl FMax %m %float_0      (negativeOneToOne: %n = OpFNegate %float %w,
 *                                                       %c = OpExtInst %float %glsl FMax %m %n)
 *   %nv = OpCompositeInsert %v4float %c %v 2
 *         OpStore %p %nv
 * and in a geometry shader, after the emit, OpStore %p %v.
 */
#include "spirv_depthclamp.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum {
    OP_TYPE_POINTER = 32, OP_TYPE_STRUCT = 30, OP_EMIT_VERTEX = 218, OP_EMIT_STREAM_VERTEX = 220, OP_FNEGATE = 127,
    GLSL_FMIN = 37, GLSL_FMAX = 40,
};

typedef struct {
    uint32_t fn;                                   /* the entry point's function */
    uint32_t var, member, member_type, vec_type, float_type;
    int in_block;
} dc_target;

/* The entry point's name: *iface the index of its first interface word, 1 when it is `name` (any when NULL) */
static int ep_named(const spv_inst *in, const char *name, uint32_t *iface)
{
    if (in->n < 4) return 0;
    size_t cap = (size_t)(in->n - 3) * 4, len = strnlen((const char *)&in->w[2], cap);
    if (len == cap) return 0;
    *iface = 2 + (uint32_t)(len / 4 + 1);
    return !name || !strcmp((const char *)&in->w[2], name);
}

static const spv_inst *def_of(const spv_mod *m, uint32_t id)
{
    int d = spv_find_def(m, id);
    return d < 0 ? NULL : &m->ins[d];
}

static int is_position(const spv_mod *m, uint32_t var)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[0] == var && in->w[1] == SpvDecorationBuiltIn && in->w[2] == SpvBuiltInPosition)
            return 1;
    }
    return 0;
}

static int64_t position_member(const spv_mod *m, uint32_t st)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpMemberDecorate && in->n >= 5 && in->w[0] == st && in->w[2] == SpvDecorationBuiltIn &&
            in->w[3] == SpvBuiltInPosition)
            return in->w[1];
    }
    return -1;
}

/* The entry point and its gl_Position output; 0 with t->var 0 when it writes none, -1 (*why) */
static int find_position(const spv_mod *m, uint32_t model, const char *entry, dc_target *t, const char **why)
{
    memset(t, 0, sizeof(*t));
    int ep = -1;
    uint32_t iface = 0;
    for (uint32_t i = 0; i < m->count && ep < 0; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpEntryPoint && in->w[0] == model && ep_named(in, entry, &iface)) ep = (int)i;
    }
    if (ep < 0) {
        *why = "no such entry point";
        return -1;
    }
    const spv_inst *e = &m->ins[ep];
    t->fn = e->w[1];
    for (uint32_t k = iface; k + 1 < e->n && !t->var; k++) {
        const spv_inst *v = def_of(m, e->w[k]);
        if (!v || v->op != SpvOpVariable || v->n < 4 || v->w[2] != SpvStorageClassOutput) continue;
        const spv_inst *pt = def_of(m, v->w[0]);
        if (!pt || pt->op != OP_TYPE_POINTER) continue;
        uint32_t pointee = pt->w[2];
        if (is_position(m, v->w[1])) {
            t->var = v->w[1], t->vec_type = pointee;
            continue;
        }
        const spv_inst *st = def_of(m, pointee);
        if (!st || st->op != OP_TYPE_STRUCT) continue;
        int64_t mb = position_member(m, pointee);
        if (mb >= 0 && mb + 1 < st->n) {
            t->var = v->w[1], t->in_block = 1, t->member = (uint32_t)mb;
            t->member_type = t->vec_type = st->w[1 + mb];
        }
    }
    if (!t->var) return 0;
    const spv_inst *vt = def_of(m, t->vec_type);
    const spv_inst *ft = vt && vt->op == SpvOpTypeVector ? def_of(m, vt->w[1]) : NULL;
    if (!vt || vt->w[2] != 4 || !ft || ft->op != SpvOpTypeFloat || ft->w[1] != 32) {
        *why = "gl_Position is not a vec4 of 32-bit floats";
        return -1;
    }
    t->float_type = vt->w[1];
    return 0;
}

static void put(spv_mod *m, uint32_t *at, uint16_t op, const uint32_t *w, uint16_t n) { spv_insert(m, (*at)++, op, w, n); }

/* The clamp at `at` (zero 0: the lower bound is -w); returns the instructions inserted, *p_out / *v_out the
 * pointer and the app's value */
static uint32_t clamp_at(spv_mod *m, const dc_target *t, uint32_t ptr_type, uint32_t idx, uint32_t glsl, uint32_t zero, uint32_t at,
                         uint32_t *p_out, uint32_t *v_out)
{
    uint32_t start = at, p = t->var;
    if (t->in_block) {
        p = spv_new_id(m);
        put(m, &at, SpvOpAccessChain, (uint32_t[]){ptr_type, p, t->var, idx}, 4);
    }
    uint32_t v = spv_new_id(m), z = spv_new_id(m), w = spv_new_id(m), mn = spv_new_id(m), c = spv_new_id(m), nv = spv_new_id(m);
    put(m, &at, SpvOpLoad, (uint32_t[]){t->vec_type, v, p}, 3);
    put(m, &at, SpvOpCompositeExtract, (uint32_t[]){t->float_type, z, v, 2}, 4);
    put(m, &at, SpvOpCompositeExtract, (uint32_t[]){t->float_type, w, v, 3}, 4);
    put(m, &at, SpvOpExtInst, (uint32_t[]){t->float_type, mn, glsl, GLSL_FMIN, z, w}, 6);
    uint32_t lo = zero;
    if (!lo) {
        lo = spv_new_id(m);
        put(m, &at, OP_FNEGATE, (uint32_t[]){t->float_type, lo, w}, 3);
    }
    put(m, &at, SpvOpExtInst, (uint32_t[]){t->float_type, c, glsl, GLSL_FMAX, mn, lo}, 6);
    put(m, &at, SpvOpCompositeInsert, (uint32_t[]){t->vec_type, nv, c, v, 2}, 5);
    put(m, &at, SpvOpStore, (uint32_t[]){p, nv}, 2);
    *p_out = p, *v_out = v;
    return at - start;
}

int vkb_spv_depth_clamp(const uint32_t *code, size_t size, uint32_t model, const char *entry, int neg_one, uint32_t **out,
                        size_t *out_size, unsigned *sites, const char **why)
{
    const char *w = NULL;
    if (!why) why = &w;
    if (sites) *sites = 0;
    if (model != SpvExecutionModelVertex && model != SpvExecutionModelTessellationEvaluation && model != SpvExecutionModelGeometry) {
        *why = "not a vertex, tessellation evaluation or geometry stage";
        return -1;
    }
    spv_mod m;
    if (spv_parse(&m, code, size)) {
        spv_free(&m);
        *why = "not SPIR-V";
        return -1;
    }
    dc_target t;
    if (find_position(&m, model, entry, &t, why)) {
        spv_free(&m);
        return -1;
    }
    if (!t.var) {
        spv_free(&m);
        return 0;
    }
    /* types and constants first: they go in before the first function and move the sites */
    uint32_t ptr_type = 0, idx = 0;
    if (t.in_block) {
        ptr_type = spv_type_pointer(&m, SpvStorageClassOutput, t.member_type);
        idx = spv_const_u32(&m, t.member);
    }
    uint32_t glsl = spv_glsl_std450(&m), zero = neg_one ? 0 : spv_const_f32(&m, 0.0f);
    if (m.err) {
        spv_free(&m);
        *why = "out of memory";
        return -1;
    }
    uint32_t *at = malloc((m.count + 1) * sizeof(*at)), ns = 0;
    if (!at) {
        spv_free(&m);
        *why = "out of memory";
        return -1;
    }
    int in_fn = 0, gs = model == SpvExecutionModelGeometry;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpFunction) in_fn = in->n >= 3 && in->w[1] == t.fn ? 2 : 1;
        else if (in->op == SpvOpFunctionEnd) in_fn = 0;
        else if (gs ? (in_fn && (in->op == OP_EMIT_VERTEX || in->op == OP_EMIT_STREAM_VERTEX)) : (in_fn == 2 && in->op == SpvOpReturn))
            at[ns++] = i;
    }
    if (!ns) {
        free(at);
        spv_free(&m);
        *why = gs ? "no OpEmitVertex" : "no OpReturn in the entry point";
        return -1;
    }
    /* from the last back: an insertion leaves the earlier sites where they are */
    for (uint32_t k = ns; k-- > 0;) {
        uint32_t p, v, n = clamp_at(&m, &t, ptr_type, idx, glsl, zero, at[k], &p, &v);
        if (gs) spv_insert(&m, at[k] + n + 1, SpvOpStore, (uint32_t[]){p, v}, 2); /* after the emit: the app's value back */
    }
    free(at);
    if (m.err) {
        spv_free(&m);
        *why = "out of memory";
        return -1;
    }
    *out_size = spv_write(&m, out);
    spv_free(&m);
    if (!*out_size) {
        *why = "out of memory";
        return -1;
    }
    if (sites) *sites = ns;
    return 1;
}
