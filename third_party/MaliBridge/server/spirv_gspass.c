/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * gspass: a geometry shader that only passes its input primitive through. Mali has no geometry hardware; the driver
 * emulates the stage, which costs a pass over every primitive even when the shader does nothing. Such a shader
 * (DXVK's D3D11 pipelines, Zink) can be left out of the pipeline: the vertex shader's outputs then reach the
 * fragment shader directly and the picture is the same.
 *
 * Recognized narrowly, anything unknown refuses. The geometry shader: one invocation, one input kind (points, lines,
 * triangles) and the matching output (points, a line strip of 2, a triangle strip of 3, max_vertices = that many);
 * its body is straight-line code (no calls, no branches) that for each vertex k in order loads parts of input
 * vertex k (OpSelect with a constant condition, as DXVK guards its vertex count, is looked through), stores them to
 * outputs and emits, then ends the primitive once. Every output store is a copy of the input at the same location
 * and component (or Position from Position, PointSize from PointSize), of the same type and the same interpolation
 * decorations, the same for every vertex. No Layer, ViewportIndex, PrimitiveId, ClipDistance, CullDistance, stream or
 * transform feedback decorations, nothing computed.
 * The vertex shader: each copied varying is one of its outputs, at the same location and component, same type and
 * decorations; for points, PointSize in the vertex shader must be exactly what the geometry shader copies; a vertex shader
 * that writes ClipDistance / CullDistance refuses (dropping the stage would start clipping the geometry shader never passed on).
 * The pipeline's topology is the caller's check (the output must equal what the input assembly makes of the vertices).
 * Our own code from the SPIR-V specification.
 */
#define _GNU_SOURCE
#include "spirv_gspass.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum {
    OP_TYPE_MATRIX = 24, OP_SELECT = 169, OP_UGT = 172, OP_EMIT = 218, OP_END_PRIM = 219,
    EM_INVOCATIONS = 0, EM_OUTPUT_VERTICES = 26, EM_INPUT_POINTS = 19, EM_INPUT_LINES = 20, EM_TRIANGLES = 22,
    EM_OUTPUT_POINTS = 27, EM_OUTPUT_LINE_STRIP = 28, EM_OUTPUT_TRIANGLE_STRIP = 29,
    DEC_NOPERSP = 13, DEC_FLAT = 14, DEC_CENTROID = 16, DEC_SAMPLE = 17, DEC_INVARIANT = 18, DEC_STREAM = 29,
    DEC_XFB_BUFFER = 36, DEC_XFB_STRIDE = 37, DEC_OFFSET = 35, DEC_BUILTIN = 11, DEC_LOCATION = 30, DEC_COMPONENT = 31,
    BI_POSITION = 0, BI_POINTSIZE = 1, BI_CLIP = 3, BI_CULL = 4,
};

volatile int vkb_gspass_stats_pool;

#define MAXREST 4
#define MAXCP 64

typedef struct cp {
    uint32_t out, in;
    uint32_t nrest, rest[MAXREST];
} cp;

static int const_value(const spv_mod *m, uint32_t id, uint32_t *v)
{
    int d = spv_find_def(m, id);
    if (d < 0 || m->ins[d].op != SpvOpConstant || m->ins[d].n < 4) return 0;
    *v = m->ins[d].w[2];
    return 1;
}

static int is_access_chain(const spv_inst *i) { return i->op == SpvOpAccessChain || i->op == SpvOpInBoundsAccessChain; }

/* The type an OpVariable points at, or 0. */
static uint32_t var_pointee(const spv_mod *m, uint32_t var)
{
    int d = spv_find_def(m, var);
    if (d < 0 || m->ins[d].op != SpvOpVariable) return 0;
    int p = spv_find_def(m, m->ins[d].w[0]);
    if (p < 0 || m->ins[p].op != SpvOpTypePointer) return 0;
    return m->ins[p].w[2];
}

/* One step into a type by a constant index: struct member, array / vector / matrix element. 0 when not possible. */
static uint32_t type_step(const spv_mod *m, uint32_t t, uint32_t idx)
{
    int d = spv_find_def(m, t);
    if (d < 0) return 0;
    const spv_inst *i = &m->ins[d];
    if (i->op == SpvOpTypeStruct) return idx + 1 < (uint32_t)i->n - 1 ? i->w[idx + 1] : 0;
    if (i->op == SpvOpTypeArray || i->op == SpvOpTypeVector || i->op == OP_TYPE_MATRIX) return i->w[1];
    return 0;
}

static int64_t member_decoration(const spv_mod *m, uint32_t st, uint32_t member, uint32_t dec)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpMemberDecorate && in->n >= 4 && in->w[0] == st && in->w[1] == member && in->w[2] == dec) return in->n >= 5 ? (int64_t)in->w[3] : 0;
    }
    return -1;
}

static int has_decoration(const spv_mod *m, uint32_t id, uint32_t dec)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 3 && in->w[0] == id && in->w[1] == dec) return 1;
    }
    return 0;
}

static int member_has(const spv_mod *m, uint32_t st, uint32_t member, uint32_t dec) { return member_decoration(m, st, member, dec) >= 0; }

#define IFLAGS 5
static const uint32_t iflag[IFLAGS] = {DEC_NOPERSP, DEC_FLAT, DEC_CENTROID, DEC_SAMPLE, DEC_INVARIANT};

static unsigned var_flags(const spv_mod *m, uint32_t var)
{
    unsigned f = 0;
    for (int k = 0; k < IFLAGS; k++) f |= (unsigned)has_decoration(m, var, iflag[k]) << k;
    return f;
}
static unsigned member_flags(const spv_mod *m, uint32_t st, uint32_t member)
{
    unsigned f = 0;
    for (int k = 0; k < IFLAGS; k++) f |= (unsigned)member_has(m, st, member, iflag[k]) << k;
    return f;
}

/* Structural equality of two types of two modules (interface types: scalars, vectors, matrices, arrays, structs). */
static int type_eq(const spv_mod *a, uint32_t ta, const spv_mod *b, uint32_t tb, int depth)
{
    if (depth > 8) return 0;
    int da = spv_find_def(a, ta), db = spv_find_def(b, tb);
    if (da < 0 || db < 0) return 0;
    const spv_inst *x = &a->ins[da], *y = &b->ins[db];
    if (x->op != y->op) return 0;
    switch (x->op) {
    case SpvOpTypeBool: return 1;
    case SpvOpTypeInt: return x->w[1] == y->w[1] && x->w[2] == y->w[2];
    case SpvOpTypeFloat: return x->w[1] == y->w[1];
    case SpvOpTypeVector: case OP_TYPE_MATRIX: return x->w[2] == y->w[2] && type_eq(a, x->w[1], b, y->w[1], depth + 1);
    case SpvOpTypeArray: {
        uint32_t la, lb;
        return const_value(a, x->w[2], &la) && const_value(b, y->w[2], &lb) && la == lb && type_eq(a, x->w[1], b, y->w[1], depth + 1);
    }
    case SpvOpTypeStruct:
        if (x->n != y->n) return 0;
        for (int i = 1; i < x->n - 1; i++)
            if (!type_eq(a, x->w[i], b, y->w[i], depth + 1)) return 0;
        return 1;
    default: return 0;
    }
}

typedef struct slot {
    int builtin;             /* -1: a varying */
    int64_t loc, comp;
    unsigned flags;
    uint32_t type;
} slot;

/* What one copy's end is: a varying slot or a built-in. `arrayed`: an input of the geometry stage (its outermost array is the vertices). */
static int slot_of(const spv_mod *m, uint32_t var, const uint32_t *rest, uint32_t nrest, int arrayed, slot *s)
{
    uint32_t t = var_pointee(m, var);
    if (!t) return 0;
    if (arrayed) {
        int d = spv_find_def(m, t);
        if (d < 0 || m->ins[d].op != SpvOpTypeArray) return 0;
        t = m->ins[d].w[1];
    }
    s->builtin = -1;
    s->loc = s->comp = -1;
    s->flags = 0;
    int64_t vb = spv_get_decoration(m, var, DEC_BUILTIN);
    if (vb >= 0) { /* a bare built-in variable */
        if (nrest) return 0;
        s->builtin = (int)vb;
        s->type = t;
        return 1;
    }
    int d = spv_find_def(m, t);
    if (d >= 0 && m->ins[d].op == SpvOpTypeStruct) {
        if (nrest != 1) return 0; /* a member copied whole */
        int64_t mb = member_decoration(m, t, rest[0], DEC_BUILTIN);
        s->type = type_step(m, t, rest[0]);
        if (!s->type) return 0;
        if (mb >= 0) {
            s->builtin = (int)mb;
            return 1;
        }
        s->loc = member_decoration(m, t, rest[0], DEC_LOCATION);
        s->comp = member_decoration(m, t, rest[0], DEC_COMPONENT);
        if (s->loc < 0) { /* the block's location, members consecutive: not this shape */
            return 0;
        }
        s->flags = member_flags(m, t, rest[0]) | var_flags(m, var);
        return 1;
    }
    /* a plain varying (a whole variable, or a constant part of an array / vector / matrix of it) */
    s->loc = spv_get_decoration(m, var, DEC_LOCATION);
    s->comp = spv_get_decoration(m, var, DEC_COMPONENT);
    if (s->loc < 0) return 0;
    s->flags = var_flags(m, var);
    if (nrest) return 0; /* a part of a varying: leave it */
    s->type = t;
    return 1;
}

/* The vertex shader's output slots; builtin outputs are flagged. 0 when it has anything that cannot be told. */
typedef struct vslots {
    slot s[MAXCP * 2];
    int n, pointsize, clipcull;
} vslots;

static int vs_slots(const spv_mod *m, vslots *v)
{
    memset(v, 0, sizeof(*v));
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op != SpvOpVariable || in->n < 4 || in->w[2] != SpvStorageClassOutput) continue;
        uint32_t var = in->w[1];
        uint32_t t = var_pointee(m, var);
        if (!t) return 0;
        int64_t vb = spv_get_decoration(m, var, DEC_BUILTIN);
        if (vb >= 0) continue; /* written or not: told by the stores below */
        int d = spv_find_def(m, t);
        if (d >= 0 && m->ins[d].op == SpvOpTypeStruct) {
            for (uint32_t k = 0; k < (uint32_t)m->ins[d].n - 2; k++) {
                int64_t mb = member_decoration(m, t, k, DEC_BUILTIN);
                if (mb >= 0) continue;
                int64_t loc = member_decoration(m, t, k, DEC_LOCATION);
                if (loc < 0 || v->n == MAXCP * 2) return 0;
                slot *s = &v->s[v->n++];
                s->builtin = -1;
                s->loc = loc;
                s->comp = member_decoration(m, t, k, DEC_COMPONENT);
                s->flags = member_flags(m, t, k) | var_flags(m, var);
                s->type = m->ins[d].w[k + 1];
            }
            continue;
        }
        if (spv_get_decoration(m, var, DEC_LOCATION) < 0 || v->n == MAXCP * 2) return 0;
        slot *s = &v->s[v->n++];
        s->builtin = -1;
        s->loc = spv_get_decoration(m, var, DEC_LOCATION);
        s->comp = spv_get_decoration(m, var, DEC_COMPONENT);
        s->flags = var_flags(m, var);
        s->type = t;
    }
    /* which built-ins the vertex shader stores to (declaring them in the block does not write them) */
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op != SpvOpStore) continue;
        uint32_t ptr = in->w[0], var = ptr;
        int64_t b = -1;
        int d = spv_find_def(m, ptr);
        if (d >= 0 && is_access_chain(&m->ins[d])) {
            const spv_inst *ac = &m->ins[d];
            uint32_t idx;
            var = ac->w[2];
            uint32_t t = var_pointee(m, var);
            if (ac->n >= 5 && t && const_value(m, ac->w[3], &idx)) {
                int td = spv_find_def(m, t);
                if (td >= 0 && m->ins[td].op == SpvOpTypeStruct) b = member_decoration(m, t, idx, DEC_BUILTIN);
            }
        } else {
            int vd = spv_find_def(m, var);
            if (vd < 0 || m->ins[vd].op != SpvOpVariable || m->ins[vd].w[2] != SpvStorageClassOutput) continue;
            b = spv_get_decoration(m, var, DEC_BUILTIN);
            int td = spv_find_def(m, var_pointee(m, var));
            if (b < 0 && td >= 0 && m->ins[td].op == SpvOpTypeStruct) { /* the whole block at once */
                for (uint32_t k = 0; k < (uint32_t)m->ins[td].n - 2; k++) {
                    int64_t mb = member_decoration(m, var_pointee(m, var), k, DEC_BUILTIN);
                    if (mb == BI_CLIP || mb == BI_CULL) v->clipcull = 1;
                    if (mb == BI_POINTSIZE) v->pointsize = 1;
                }
                continue;
            }
        }
        int vd2 = spv_find_def(m, var);
        if (vd2 < 0 || m->ins[vd2].op != SpvOpVariable || m->ins[vd2].w[2] != SpvStorageClassOutput) continue;
        if (b == BI_POINTSIZE) v->pointsize = 1;
        if (b == BI_CLIP || b == BI_CULL) v->clipcull = 1;
    }
    return 1;
}

#define FAIL(msg) do { if (why) *why = msg; spv_free(&m); spv_free(&vm); return 0; } while (0)

int vkb_gs_passthrough(const uint32_t *gs, size_t gs_size, const uint32_t *vs, size_t vs_size, int *kind, const char **why)
{
    spv_mod m, vm;
    memset(&vm, 0, sizeof(vm));
    if (why) *why = "?";
    if (spv_parse(&m, gs, gs_size) != 0) {
        if (why) *why = "not parsed";
        return 0;
    }
    int novs = vs == NULL; /* corpus counting: the geometry shader alone */
    if (!novs && spv_parse(&vm, vs, vs_size) != 0) FAIL("vertex shader not parsed");
    if (spv_execution_model(&m) != SpvExecutionModelGeometry) FAIL("not a geometry shader");
    if (!novs && spv_execution_model(&vm) != SpvExecutionModelVertex) FAIL("not a vertex shader");
    int in_kind = 0, out_kind = 0, nverts = 0, invocations = 1;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpEntryPoint && i != (uint32_t)spv_find_op(&m, SpvOpEntryPoint, 0)) FAIL("two entry points");
        if (in->op == SpvOpExecutionMode || in->op == SpvOpExecutionModeId) {
            if (in->op == SpvOpExecutionModeId && in->n >= 3 && in->w[1] == 6028) continue; /* FPFastMathDefault: nothing is computed */
            if (in->op == SpvOpExecutionModeId || in->n < 3) FAIL("execution mode id");
            switch (in->w[1]) {
            case EM_INPUT_POINTS: in_kind = VKB_GSPASS_POINTS; break;
            case EM_INPUT_LINES: in_kind = VKB_GSPASS_LINES; break;
            case EM_TRIANGLES: in_kind = VKB_GSPASS_TRIANGLES; break;
            case EM_OUTPUT_POINTS: out_kind = VKB_GSPASS_POINTS; break;
            case EM_OUTPUT_LINE_STRIP: out_kind = VKB_GSPASS_LINES; break;
            case EM_OUTPUT_TRIANGLE_STRIP: out_kind = VKB_GSPASS_TRIANGLES; break;
            case EM_OUTPUT_VERTICES: nverts = in->n >= 4 ? (int)in->w[2] : 0; break;
            case EM_INVOCATIONS: invocations = in->n >= 4 ? (int)in->w[2] : 0; break;
            case 4459: case 4460: case 4461: case 4462: case 4463: break; /* float controls: nothing is computed */
            default: FAIL("an execution mode that is not a plain pass-through's");
            }
        }
        if (in->op == SpvOpDecorate && in->n >= 3 && (in->w[1] == DEC_STREAM || in->w[1] == DEC_XFB_BUFFER || in->w[1] == DEC_XFB_STRIDE || in->w[1] == DEC_OFFSET))
            FAIL("stream / transform feedback");
        if (in->op == SpvOpMemberDecorate && in->n >= 4 && (in->w[2] == DEC_STREAM || in->w[2] == DEC_XFB_BUFFER || in->w[2] == DEC_XFB_STRIDE))
            FAIL("stream / transform feedback");
        if (in->op == SpvOpFunctionParameter || in->op == SpvOpTypeRuntimeArray) FAIL("not straight-line");
    }
    if (!in_kind || in_kind != out_kind || invocations != 1) FAIL("not one-in-one-out topology / invocations");
    int verts = in_kind;
    if (nverts != verts) FAIL("max_vertices is not one primitive");

    cp map[3][MAXCP];
    uint32_t nmap[3] = {0, 0, 0};
    int vertex = 0, ends = 0, in_func = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpFunction) {
            if (in_func) FAIL("two functions");
            in_func = 1;
            continue;
        }
        if (!in_func) continue;
        switch (in->op) {
        case SpvOpLabel: case SpvOpAccessChain: case SpvOpInBoundsAccessChain: case SpvOpLoad: case OP_SELECT: case OP_UGT:
        case SpvOpReturn: case SpvOpFunctionEnd: case SpvOpLine: case SpvOpNoLine:
            break;
        case OP_END_PRIM:
            if (vertex != verts) FAIL("EndPrimitive before the primitive is complete");
            ends++;
            break;
        case OP_EMIT:
            vertex++;
            break;
        case SpvOpStore: {
            if (vertex >= verts || ends) FAIL("a store after the last vertex");
            uint32_t out = in->w[0], orest[MAXREST], norest = 0;
            int d = spv_find_def(&m, out);
            if (d >= 0 && is_access_chain(&m.ins[d])) {
                const spv_inst *ac = &m.ins[d];
                out = ac->w[2];
                for (uint32_t k = 3; k < (uint32_t)ac->n - 1; k++)
                    if (norest == MAXREST || !const_value(&m, ac->w[k], &orest[norest++])) FAIL("non-constant output index");
            }
            uint32_t val = in->w[1];
            for (int guard = 0; guard < 4; guard++) {
                int vd = spv_find_def(&m, val);
                if (vd < 0 || m.ins[vd].op != OP_SELECT) break;
                int cd = spv_find_def(&m, m.ins[vd].w[2]);
                uint32_t a, b;
                if (cd < 0 || m.ins[cd].op != OP_UGT || !const_value(&m, m.ins[cd].w[2], &a) || !const_value(&m, m.ins[cd].w[3], &b))
                    FAIL("a select that is not constant");
                val = a > b ? m.ins[vd].w[3] : m.ins[vd].w[4];
            }
            int ld = spv_find_def(&m, val);
            if (ld < 0 || m.ins[ld].op != SpvOpLoad) FAIL("a stored value that is not a load (computed)");
            int ad = spv_find_def(&m, m.ins[ld].w[2]);
            if (ad < 0 || !is_access_chain(&m.ins[ad]) || m.ins[ad].n < 5) FAIL("a load that is not of an input vertex");
            const spv_inst *ac = &m.ins[ad];
            uint32_t vtx, irest[MAXREST], nirest = 0;
            if (!const_value(&m, ac->w[3], &vtx) || (int)vtx != vertex) FAIL("a copy from another vertex than the one emitted");
            for (uint32_t k = 4; k < (uint32_t)ac->n - 1; k++)
                if (nirest == MAXREST || !const_value(&m, ac->w[k], &irest[nirest++])) FAIL("non-constant input index");
            if (nirest != norest || memcmp(irest, orest, norest * 4)) FAIL("a copy to another member");
            if (nmap[vertex] == MAXCP) FAIL("too many copies");
            cp *c = &map[vertex][nmap[vertex]++];
            memset(c, 0, sizeof(*c));
            c->out = out;
            c->in = ac->w[2];
            c->nrest = norest;
            memcpy(c->rest, orest, norest * 4);
            break;
        }
        default:
            FAIL("an instruction that is not a copy");
        }
    }
    if (vertex != verts || ends != 1) FAIL("not one primitive of the input's size");
    if (!nmap[0]) FAIL("no copies");
    for (int v = 1; v < verts; v++) {
        if (nmap[v] != nmap[0]) FAIL("vertices copy different things");
        if (memcmp(map[v], map[0], nmap[0] * sizeof(cp))) FAIL("vertices copy different things");
    }

    vslots vsl;
    if (!novs && !vs_slots(&vm, &vsl)) FAIL("vertex outputs not understood");
    if (novs) memset(&vsl, 0, sizeof(vsl));
    if (vsl.clipcull) FAIL("the vertex shader writes clip / cull distances");
    int have_pos = 0, copy_psize = 0;
    for (uint32_t i = 0; i < nmap[0]; i++) {
        const cp *c = &map[0][i];
        slot so, si;
        if (!slot_of(&m, c->out, c->rest, c->nrest, 0, &so) || !slot_of(&m, c->in, c->rest, c->nrest, 1, &si)) FAIL("an output that is not a plain varying / built-in");
        if (so.builtin != si.builtin) FAIL("built-in copied to another");
        if (so.builtin >= 0) {
            if (so.builtin == BI_POSITION) have_pos = 1;
            else if (so.builtin == BI_POINTSIZE) copy_psize = 1;
            else FAIL("a built-in output other than Position / PointSize");
            continue;
        }
        if (so.loc != si.loc || so.comp != si.comp) FAIL("a copy to another location");
        if (so.flags != si.flags) FAIL("interpolation changes");
        if (!type_eq(&m, so.type, &m, si.type, 0)) FAIL("a copy to another type");
        int ok = novs;
        for (int k = 0; k < vsl.n && !ok; k++) {
            const slot *vsn = &vsl.s[k];
            ok = vsn->loc == so.loc && vsn->comp == so.comp && vsn->flags == so.flags && type_eq(&vm, vsn->type, &m, so.type, 0);
        }
        if (!ok) FAIL("the vertex shader does not produce it at the same location / type / interpolation");
    }
    if (!have_pos) FAIL("Position is not copied");
    if (!novs && in_kind == VKB_GSPASS_POINTS && vsl.pointsize != copy_psize) FAIL("PointSize differs between the stages");
    spv_free(&m);
    spv_free(&vm);
    *kind = in_kind;
    if (why) *why = NULL;
    return 1;
}
