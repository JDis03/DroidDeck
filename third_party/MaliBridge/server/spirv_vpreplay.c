/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * vpreplay's module pass (see spirv_vpreplay.h). At each OpReturn of a vertex / tessellation evaluation entry point:
 *   %vi = OpLoad %int %viewport_index          (now a Private variable)
 *   %c  = OpINotEqual %bool %vi %int_K
 *   %p  = OpAccessChain %_ptr_Output_v4float %out %uint_k   (a block member; a loose gl_Position is the variable itself)
 *   %v  = OpLoad %v4float %p
 *   %w  = OpCompositeExtract %float %v 3
 *   %nw = OpSelect %float %c %float_n1 %w
 *   %nv = OpCompositeInsert %v4float %nw %v 3
 *         OpStore %p %nv
 * (a scalar select: a vector OpSelect on a scalar condition needs SPIR-V 1.4).
 */
#include "spirv_vpreplay.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum {
    OP_TYPE_POINTER = 32, OP_TYPE_STRUCT = 30, OP_CONSTANT_NULL = 46, OP_FUNCTION_CALL = 57, OP_COPY_MEMORY = 63, OP_COPY_MEMORY_SIZED = 64,
    OP_PTR_ACCESS_CHAIN = 67, OP_INBOUNDS_PTR_ACCESS_CHAIN = 70, OP_SELECT = 169, OP_INOTEQUAL = 171,
    EXEC_MODE_XFB = 11, BUILTIN_LAYER = 9, BUILTIN_VIEWPORT_INDEX = 10, DECO_INVARIANT = 18,
    CAP_MULTI_VIEWPORT = 57, CAP_SHADER_VIEWPORT_INDEX = 70, CAP_SHADER_VIEWPORT_INDEX_LAYER = 5254,
};

typedef struct {
    int ep;                /* the OpEntryPoint's index */
    uint32_t fn, iface;    /* its function; its first interface word */
    uint32_t vp_var, vp_type;
    int vp_in_block, layer;
    uint32_t pos_var, pos_member, member_type, vec_type, float_type;
    int pos_in_block, xfb;
} target;

static int ep_name(const spv_inst *in, const char *name, uint32_t *iface)
{
    if (in->n < 4) return 0;
    size_t cap = (size_t)(in->n - 3) * 4, len = strnlen((const char *)&in->w[2], cap);
    if (len == cap) return 0;
    *iface = 2 + (uint32_t)(len / 4 + 1);
    return !name || !strcmp((const char *)&in->w[2], name);
}

static int decorated_builtin(const spv_mod *m, uint32_t id, uint32_t builtin)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[0] == id && in->w[1] == SpvDecorationBuiltIn && in->w[2] == builtin) return 1;
    }
    return 0;
}

static int64_t member_builtin(const spv_mod *m, uint32_t st, uint32_t builtin)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpMemberDecorate && in->n >= 5 && in->w[0] == st && in->w[2] == SpvDecorationBuiltIn && in->w[3] == builtin)
            return in->w[1];
    }
    return -1;
}

static const spv_inst *def(const spv_mod *m, uint32_t id)
{
    int d = spv_find_def(m, id);
    return d < 0 ? NULL : &m->ins[d];
}

/* any BuiltIn `b` decoration left in the module (a variable or a block member) */
static int any_builtin(const spv_mod *m, uint32_t b)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn && in->w[2] == b) return 1;
        if (in->op == SpvOpMemberDecorate && in->n >= 5 && in->w[2] == SpvDecorationBuiltIn && in->w[3] == b) return 1;
    }
    return 0;
}

static int find_target(const spv_mod *m, uint32_t model, const char *entry, target *t, const char **why)
{
    memset(t, 0, sizeof(*t));
    t->ep = -1;
    for (uint32_t i = 0; i < m->count && t->ep < 0; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpEntryPoint && in->w[0] == model && ep_name(in, entry, &t->iface)) t->ep = (int)i, t->fn = in->w[1];
    }
    if (t->ep < 0) {
        *why = "no such entry point";
        return -1;
    }
    uint32_t sc = model == SpvExecutionModelFragment ? SpvStorageClassInput : SpvStorageClassOutput;
    const spv_inst *ep = &m->ins[t->ep];
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpExecutionMode && in->n >= 3 && in->w[0] == t->fn && in->w[1] == EXEC_MODE_XFB) t->xfb = 1;
        if (in->op != SpvOpVariable || in->n < 4) continue;
        uint32_t var = in->w[1];
        int listed = 0;
        for (uint32_t k = t->iface; k + 1 < ep->n; k++)
            if (ep->w[k] == var) listed = 1;
        if (!listed) continue;
        const spv_inst *pt = def(m, in->w[0]);
        if (!pt || pt->op != OP_TYPE_POINTER) continue;
        uint32_t pointee = pt->w[2];
        const spv_inst *st = def(m, pointee);
        if (in->w[2] == SpvStorageClassOutput) {
            if (decorated_builtin(m, var, BUILTIN_LAYER)) t->layer = 1;
            if (st && st->op == OP_TYPE_STRUCT && member_builtin(m, pointee, BUILTIN_LAYER) >= 0) t->layer = 1;
        }
        if (in->w[2] != sc) continue;
        if (decorated_builtin(m, var, BUILTIN_VIEWPORT_INDEX)) {
            t->vp_var = var, t->vp_type = pointee;
        } else if (sc == SpvStorageClassOutput && decorated_builtin(m, var, SpvBuiltInPosition)) {
            t->pos_var = var, t->vec_type = pointee;
        } else if (st && st->op == OP_TYPE_STRUCT) {
            if (member_builtin(m, pointee, BUILTIN_VIEWPORT_INDEX) >= 0) t->vp_in_block = 1;
            int64_t k = sc == SpvStorageClassOutput ? member_builtin(m, pointee, SpvBuiltInPosition) : -1;
            if (k >= 0 && k + 1 < st->n) {
                t->pos_var = var, t->pos_in_block = 1, t->pos_member = (uint32_t)k;
                t->member_type = t->vec_type = st->w[1 + k];
            }
        }
    }
    return 0;
}

static void fill_info(const target *t, vkb_vpr_info *info)
{
    if (!info) return;
    memset(info, 0, sizeof(*info));
    info->viewport_index = t->vp_var != 0 || t->vp_in_block;
    info->in_block = t->vp_in_block;
    info->position = t->pos_var != 0;
    info->xfb = t->xfb;
    info->layer = t->layer;
}

int vkb_spv_vpr_maybe(const uint32_t *code, size_t size)
{
    if (!code || size < 20 || (size & 3) || code[0] != 0x07230203u) return 0;
    for (size_t pos = 5, words = size / 4; pos < words;) {
        uint32_t n = code[pos] >> 16, op = code[pos] & 0xffff;
        if (!n || pos + n > words) return 0;
        if (op == SpvOpDecorate && n >= 4 && code[pos + 2] == SpvDecorationBuiltIn && code[pos + 3] == BUILTIN_VIEWPORT_INDEX) return 1;
        if (op == SpvOpMemberDecorate && n >= 5 && code[pos + 3] == SpvDecorationBuiltIn && code[pos + 4] == BUILTIN_VIEWPORT_INDEX) return 1;
        if (op == SpvOpFunction) return 0; /* the annotations are behind */
        pos += n;
    }
    return 0;
}

int vkb_spv_vpr_info(const uint32_t *code, size_t size, uint32_t model, const char *entry, vkb_vpr_info *info, const char **why)
{
    const char *w = NULL;
    if (!why) why = &w;
    spv_mod m;
    if (spv_parse(&m, code, size)) {
        spv_free(&m);
        *why = "not SPIR-V";
        return -1;
    }
    target t;
    int r = find_target(&m, model, entry, &t, why);
    if (!r) fill_info(&t, info);
    spv_free(&m);
    return r;
}

/* the variable is only loaded from and stored to (no pointer to it taken, copied or passed) */
static int plain_uses(const spv_mod *m, uint32_t var)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        switch (in->op) {
        case SpvOpAccessChain: case SpvOpInBoundsAccessChain: case OP_PTR_ACCESS_CHAIN: case OP_INBOUNDS_PTR_ACCESS_CHAIN:
            if (in->n >= 4 && in->w[2] == var) return 0;
            break;
        case OP_FUNCTION_CALL:
            for (uint32_t k = 3; k + 1 < in->n; k++)
                if (in->w[k] == var) return 0;
            break;
        case OP_COPY_MEMORY: case OP_COPY_MEMORY_SIZED:
            if (in->n >= 3 && (in->w[0] == var || in->w[1] == var)) return 0;
            break;
        case SpvOpStore:
            if (in->n >= 3 && in->w[1] == var) return 0;
            break;
        default:
            break;
        }
    }
    return 1;
}

static int fail(spv_mod *m, const char **why, const char *w)
{
    spv_free(m);
    *why = w;
    return -1;
}

int vkb_spv_vpr_variant(const uint32_t *code, size_t size, uint32_t model, const char *entry, uint32_t k, uint32_t **out, size_t *out_size,
                        const char **why)
{
    const char *w = NULL;
    if (!why) why = &w;
    int frag = model == SpvExecutionModelFragment;
    if (model == SpvExecutionModelGeometry) {
        *why = "a geometry shader's ViewportIndex is not replayed";
        return -1;
    }
    if (!frag && model != SpvExecutionModelVertex && model != SpvExecutionModelTessellationEvaluation) {
        *why = "not a vertex, tessellation evaluation or fragment stage";
        return -1;
    }
    spv_mod m;
    if (spv_parse(&m, code, size)) return fail(&m, why, "not SPIR-V");
    target t;
    if (find_target(&m, model, entry, &t, why)) {
        spv_free(&m);
        return -1;
    }
    if (!t.vp_var) {
        if (t.vp_in_block) return fail(&m, why, "ViewportIndex is a block member");
        spv_free(&m);
        return 0;
    }
    const spv_inst *it = def(&m, t.vp_type);
    if (!it || it->op != SpvOpTypeInt || it->w[1] != 32) return fail(&m, why, "ViewportIndex is not a 32-bit integer");
    if (!plain_uses(&m, t.vp_var)) return fail(&m, why, "ViewportIndex is used other than by loads and stores");
    if (!frag) {
        if (!t.pos_var) return fail(&m, why, "no gl_Position output");
        const spv_inst *v = def(&m, t.vec_type);
        const spv_inst *f = v && v->op == SpvOpTypeVector ? def(&m, v->w[1]) : NULL;
        if (!v || v->op != SpvOpTypeVector || v->w[2] != 4 || !f || f->op != SpvOpTypeFloat || f->w[1] != 32)
            return fail(&m, why, "gl_Position is not a vec4 of 32-bit floats");
        t.float_type = v->w[1];
    }
    /* types and constants (appended to the globals: the sites are found after) */
    uint32_t ptype = spv_type_pointer(&m, SpvStorageClassPrivate, t.vp_type);
    uint32_t kc = spv_new_id(&m);
    spv_insert(&m, spv_types_end(&m), SpvOpConstant, (uint32_t[]){t.vp_type, kc, k}, 3);
    uint32_t init = kc, bool_t = 0, fm1 = 0, out_ptr = 0, idx = 0;
    if (!frag) {
        init = spv_new_id(&m);
        spv_insert(&m, spv_types_end(&m), OP_CONSTANT_NULL, (uint32_t[]){t.vp_type, init}, 2);
        bool_t = spv_type_bool(&m);
        fm1 = spv_const_f32(&m, -1.0f);
        if (t.pos_in_block) {
            out_ptr = spv_type_pointer(&m, SpvStorageClassOutput, t.member_type);
            idx = spv_const_u32(&m, t.pos_member);
        }
    }
    /* the variable: Private, initialised (0 for an output, K for a fragment input), after its new pointer type */
    int vi = spv_find_def(&m, t.vp_var);
    if (vi < 0) return fail(&m, why, "internal: the variable vanished");
    spv_remove(&m, (uint32_t)vi);
    spv_insert(&m, spv_types_end(&m), SpvOpVariable, (uint32_t[]){ptype, t.vp_var, SpvStorageClassPrivate, init}, 4);
    spv_remove_decoration(&m, t.vp_var, SpvDecorationBuiltIn);
    spv_remove_decoration(&m, t.vp_var, SpvDecorationFlat);
    spv_remove_decoration(&m, t.vp_var, DECO_INVARIANT);
    /* below SPIR-V 1.4 an interface lists Input and Output variables only */
    if (spv_version(&m) < 0x00010400u) {
        for (uint32_t i = 0; i < m.count; i++) {
            spv_inst *in = &m.ins[i];
            uint32_t iface;
            if (in->op != SpvOpEntryPoint || !ep_name(in, NULL, &iface)) continue;
            uint32_t n = in->n - 1u, nw = 0, *ops = malloc(n * sizeof(*ops));
            if (!ops) return fail(&m, why, "out of memory");
            int had = 0;
            for (uint32_t j = 0; j < n; j++)
                if (j >= iface && in->w[j] == t.vp_var) had = 1;
                else ops[nw++] = in->w[j];
            if (had) {
                spv_remove(&m, i);
                spv_insert(&m, i, SpvOpEntryPoint, ops, (uint16_t)nw);
            }
            free(ops);
        }
    }
    unsigned ns = 0;
    if (!frag) {
        uint32_t *sites = malloc((m.count + 1) * sizeof(*sites));
        if (!sites) return fail(&m, why, "out of memory");
        int in_fn = 0;
        for (uint32_t i = 0; i < m.count; i++) {
            const spv_inst *in = &m.ins[i];
            if (in->op == SpvOpFunction) in_fn = in->n >= 3 && in->w[1] == t.fn;
            else if (in->op == SpvOpFunctionEnd) in_fn = 0;
            else if (in_fn && in->op == SpvOpReturn) sites[ns++] = i;
        }
        if (!ns) {
            free(sites);
            return fail(&m, why, "no OpReturn in the entry point");
        }
        for (unsigned s = ns; s-- > 0;) {
            uint32_t at = sites[s], p = t.pos_var;
            uint32_t vl = spv_new_id(&m), c = spv_new_id(&m);
            spv_insert(&m, at++, SpvOpLoad, (uint32_t[]){t.vp_type, vl, t.vp_var}, 3);
            spv_insert(&m, at++, OP_INOTEQUAL, (uint32_t[]){bool_t, c, vl, kc}, 4);
            if (t.pos_in_block) {
                p = spv_new_id(&m);
                spv_insert(&m, at++, SpvOpAccessChain, (uint32_t[]){out_ptr, p, t.pos_var, idx}, 4);
            }
            uint32_t v = spv_new_id(&m), wv = spv_new_id(&m), nw = spv_new_id(&m), nv = spv_new_id(&m);
            spv_insert(&m, at++, SpvOpLoad, (uint32_t[]){t.vec_type, v, p}, 3);
            spv_insert(&m, at++, SpvOpCompositeExtract, (uint32_t[]){t.float_type, wv, v, 3}, 4);
            spv_insert(&m, at++, OP_SELECT, (uint32_t[]){t.float_type, nw, c, fm1, wv}, 5);
            spv_insert(&m, at++, SpvOpCompositeInsert, (uint32_t[]){t.vec_type, nv, nw, v, 3}, 5);
            spv_insert(&m, at++, SpvOpStore, (uint32_t[]){p, nv}, 2);
        }
        free(sites);
    }
    /* the capabilities only ViewportIndex needed */
    if (!any_builtin(&m, BUILTIN_VIEWPORT_INDEX)) {
        spv_remove_capability(&m, CAP_MULTI_VIEWPORT);
        spv_remove_capability(&m, CAP_SHADER_VIEWPORT_INDEX);
        if (!any_builtin(&m, BUILTIN_LAYER)) spv_remove_capability(&m, CAP_SHADER_VIEWPORT_INDEX_LAYER);
        /* nothing left needing a capability that implied Shader: keep Shader declared (every graphics module has it) */
        if (!spv_has_capability(&m, 1 /* Shader */)) spv_add_capability(&m, 1);
    }
    if (m.err) return fail(&m, why, "out of memory");
    *out_size = spv_write(&m, out);
    spv_free(&m);
    if (!*out_size) {
        *why = "out of memory";
        return -1;
    }
    return 1;
}
