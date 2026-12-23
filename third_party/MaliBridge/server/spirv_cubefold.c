/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Single-pass cube-map geometry shaders folded into multiview vertex shaders.
 *
 * What (Lies of P's D3D11 title on a Mali-G925 tablet): Unreal Engine's one-pass point-light shadows draw
 * every mesh through a geometry shader that takes one triangle and writes it into all six faces of a cube depth target (Layer =
 * face 0..5), each face's position from that face's matrix, with a per-face frustum cull around each face's three emits. Mali has no
 * geometry hardware; the driver emulates the stage, and those passes took 44.7 ms each, 86 % of the GPU's time (6.4 fps).
 *
 * The same picture without a geometry stage: a multiview draw (view mask (1 << K) - 1) whose vertex shader runs the geometry
 * shader's per-vertex code for face ViewIndex on its own vertex. That is exact when every value the geometry shader emits for vertex
 * j of face f depends only on input vertex j (plus uniforms and the constant f), which is checked by data flow, and when every
 * per-face condition around the emits only drops triangles the rasterizer would clip away anyway, which is proven from the
 * condition's shape. Anything else is refused with the reason.
 *
 * Recognized (vkb_cubefold_vs): Triangles in, a triangle strip out, Invocations 1, OutputVertices 3K; one function of straight
 * blocks and at most one level of if-without-else; K groups of exactly 3 OpEmitVertex + OpEndPrimitive, each group in one block;
 * every output stored before every emit; Layer an OpConstant per group, a permutation of 0..K-1. For group g, emit j, each stored
 * value is compared with emit 0's by a canonical walk in which an input load of vertex v must have v == j (OpSelect on a constant
 * condition looked through, the operands of commutative operations and the product of Fma taken in either order); a group's
 * condition must be a LogicalAnd of FOrdEqual(p, 0) where p is the product of N/FClamp(L_j, 0, 1) over the group's three vertices
 * and L_j = +-pos_j.c - pos_j.w (pos_j: what emit j stores to Position): a dropped group had all three vertices strictly outside one
 * plane that bounds the clip volume.
 *
 * Built: the vertex shader's outputs become Private variables (its code is unchanged); the geometry shader's types, constants and
 * descriptor variables that the folded code uses are brought over; a ViewIndex input; Output variables as the geometry shader's
 * (Layer left out: the view is the layer); and the entry function's OpReturn becomes a switch on ViewIndex whose case L is group
 * L's emit-0 code with its input loads reading the Private copies, then its stores.
 * Our own code from the SPIR-V and Vulkan specifications.
 */
#define _GNU_SOURCE
#include "spirv_cubefold.h"
#include "spirv_edit.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OP_UNDEF = 1, OP_EXT_INST = 12, OP_TYPE_MATRIX = 24, OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_SAMPLED_IMAGE = 27,
    OP_TYPE_FORWARD_POINTER = 39, OP_CONST_NULL = 46, OP_SPEC_FIRST = 48, OP_SPEC_LAST = 52, OP_FUNCTION_CALL = 57,
    OP_COPY_MEMORY = 63, OP_PHI = 245, OP_LOOP_MERGE = 246, OP_SWITCH = 251, OP_RETURN_VALUE = 254, OP_EMIT = 218, OP_END_PRIM = 219,
    OP_SELECT = 169, OP_FNEGATE = 127, OP_FADD = 129, OP_FSUB = 131, OP_FMUL = 133, OP_FORD_EQUAL = 180, OP_LOGICAL_AND = 167,
    OP_LOGICAL_NOT = 168,
    EM_INVOCATIONS = 0, EM_INPUT_POINTS = 19, EM_INPUT_LINES = 20, EM_INPUT_LINES_ADJ = 21, EM_TRIANGLES = 22, EM_INPUT_TRI_ADJ = 23,
    EM_OUTPUT_VERTICES = 26, EM_OUTPUT_POINTS = 27, EM_OUTPUT_LINE_STRIP = 28, EM_OUTPUT_TRIANGLE_STRIP = 29,
    BI_PRIMITIVE_ID = 7, BI_INVOCATION_ID = 8, BI_LAYER = 9, BI_VIEWPORT_INDEX = 10, BI_VIEW_INDEX = 4440,
    DEC_STREAM = 29, DEC_XFB_BUFFER = 36, DEC_XFB_STRIDE = 37, DEC_SPEC_ID = 1,
    CAP_GEOMETRY = 2, CAP_GEOMETRY_POINT_SIZE = 24, CAP_GEOMETRY_STREAMS = 54, CAP_MULTIVIEW = 4439,
    SC_UNIFORM_CONSTANT = 0, SC_UNIFORM = 2, SC_PUSH_CONSTANT = 9, SC_STORAGE_BUFFER = 12,
    GLSL_FCLAMP = 43, GLSL_NCLAMP = 81, GLSL_FMA = 50, GLSL_UMIN = 38, GLSL_SMIN = 39, GLSL_UMAX = 41, GLSL_SMAX = 42,
    GLSL_NMIN = 79, GLSL_NMAX = 80,
};

#define MAXK 16          /* faces */
#define MAXKEY 64        /* output keys per emit */
#define MAXIDX 3         /* constant indices of a key */
#define FAILH 1ull

typedef struct key {
    uint32_t var, n, idx[MAXIDX];
} key;

typedef struct slot {
    key k;
    uint32_t val;   /* value id stored */
    uint32_t ptype; /* the pointer type of the store's target */
} slot;

typedef struct emit {
    uint32_t block;  /* label id */
    uint32_t nslot;
    slot s[MAXKEY];
} emit;

typedef struct gsa {
    spv_mod m;
    uint32_t bound;
    int32_t *def;          /* id -> instruction index (-1) */
    uint32_t glsl;         /* the GLSL.std.450 import id */
    uint32_t fstart, fend; /* the function's instructions */
    uint32_t nemit, ngroup;
    emit *e;               /* 3 per group */
    uint32_t *guard;       /* per group: condition id (0: none) */
    uint32_t layer[MAXK];  /* per group */
    uint32_t layer_var, pos_var, pos_member; /* pos_member UINT32_MAX: Position is the variable itself */
    uint64_t *memo[3];
} gsa;

static void why(vkb_cubefold_result *r, const char *fmt, ...)
{
    if (r->why[0]) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->why, sizeof(r->why), fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ module helpers */

static int index_defs(spv_mod *m, int32_t **def, uint32_t *bound)
{
    *bound = m->header[3];
    *def = malloc((size_t)(*bound ? *bound : 1) * sizeof(int32_t));
    if (!*def) return -1;
    for (uint32_t i = 0; i < *bound; i++) (*def)[i] = -1;
    for (uint32_t i = 0; i < m->count; i++) {
        uint32_t id = spv_result_id(&m->ins[i]);
        if (id && id < *bound) (*def)[id] = (int32_t)i;
    }
    return 0;
}

static const spv_inst *dget(const gsa *a, uint32_t id) { return id && id < a->bound && a->def[id] >= 0 ? &a->m.ins[a->def[id]] : NULL; }

/* 1: has a result type in w[0] (value instructions inside a function) */
static int has_type(uint16_t op)
{
    switch (op) {
    case SpvOpStore: case SpvOpLabel: case SpvOpBranch: case SpvOpBranchConditional: case SpvOpSelectionMerge: case SpvOpReturn:
    case SpvOpFunctionEnd: case OP_EMIT: case OP_END_PRIM: case SpvOpLine: case SpvOpNoLine:
        return 0;
    default:
        return 1;
    }
}

/* Whether operand word k (w[k]) of a whitelisted function-body instruction is an id. -1: the instruction is not allowed. */
static int operand_is_id(const spv_inst *in, uint32_t k)
{
    uint16_t op = in->op;
    if (op == SpvOpStore) return k <= 1;
    if (!has_type(op)) return 0;
    if (k == 0) return 1; /* result type */
    if (k == 1) return 0; /* result id */
    switch (op) {
    case SpvOpCompositeExtract: return k == 2;
    case SpvOpCompositeInsert: return k == 2 || k == 3;
    case 79 /* VectorShuffle */: return k == 2 || k == 3;
    case OP_EXT_INST: return k == 2 || k >= 4;
    case SpvOpLoad: return k == 2;
    case 88 /* ImageSampleExplicitLod */: case 95 /* ImageFetch */: return k != 4;
    default: return 1;
    }
}

static int allowed_value_op(uint16_t op)
{
    if (op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain || op == SpvOpLoad || op == OP_EXT_INST) return 1;
    if (op >= 77 && op <= 84) return 1;                                    /* vector/composite ops, CopyObject, Transpose */
    if (op == 86 || op == 88 || op == 95 || op == 100 || op == 103 || op == 104 || op == 106) return 1; /* image reads */
    if ((op >= 109 && op <= 116) || op == 124) return 1;                   /* conversions, Bitcast */
    if (op >= 126 && op <= 148) return 1;                                  /* arithmetic, matrix, Dot */
    if (op >= 154 && op <= 157) return 1;                                  /* Any, All, IsNan, IsInf */
    if (op >= 164 && op <= 191) return 1;                                  /* logical, Select, comparisons */
    if (op >= 194 && op <= 205) return 1;                                  /* shifts, bitwise, bit fields */
    return 0;
}

static uint32_t storage_of_var(const gsa *a, uint32_t var)
{
    const spv_inst *v = dget(a, var);
    return v && v->op == SpvOpVariable ? v->w[2] : UINT32_MAX;
}

static int64_t deco(const spv_mod *m, uint32_t id, uint32_t d) { return spv_get_decoration(m, id, d); }

/* The member of a struct type decorated BuiltIn b, or -1. */
static int64_t member_builtin(const spv_mod *m, uint32_t st, uint32_t b)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpMemberDecorate && in->n >= 5 && in->w[0] == st && in->w[2] == SpvDecorationBuiltIn && in->w[3] == b)
            return in->w[1];
    }
    return -1;
}

/* pointee type of a pointer type */
static uint32_t pointee(const spv_mod *m, const int32_t *def, uint32_t bound, uint32_t ptype)
{
    if (!ptype || ptype >= bound || def[ptype] < 0) return 0;
    const spv_inst *p = &m->ins[def[ptype]];
    return p->op == SpvOpTypePointer ? p->w[2] : 0;
}

static int const_u32v(const gsa *a, uint32_t id, uint32_t *v)
{
    const spv_inst *c = dget(a, id);
    if (!c || c->op != SpvOpConstant || c->n != 4) return 0;
    *v = c->w[2];
    return 1;
}

static int const_f32(const gsa *a, uint32_t id, float *f)
{
    const spv_inst *c = dget(a, id);
    if (!c || c->op != SpvOpConstant || c->n != 4) return 0;
    const spv_inst *t = dget(a, c->w[0]);
    if (!t || t->op != SpvOpTypeFloat || t->w[1] != 32) return 0;
    memcpy(f, &c->w[2], 4);
    return 1;
}

/* A boolean computed from constants only: 1 true, 0 false, -1 not known. */
static int const_bool(const gsa *a, uint32_t id)
{
    const spv_inst *c = dget(a, id);
    if (!c) return -1;
    if (c->op == SpvOpConstantTrue) return 1;
    if (c->op == SpvOpConstantFalse) return 0;
    if (c->op < 170 || c->op > 179 || c->n != 5) return -1;
    uint32_t x, y;
    if (!const_u32v(a, c->w[2], &x) || !const_u32v(a, c->w[3], &y)) return -1;
    int32_t sx = (int32_t)x, sy = (int32_t)y;
    switch (c->op) {
    case 170: return x == y;
    case 171: return x != y;
    case 172: return x > y;
    case 173: return sx > sy;
    case 174: return x >= y;
    case 175: return sx >= sy;
    case 176: return x < y;
    case 177: return sx < sy;
    case 178: return x <= y;
    case 179: return sx <= sy;
    }
    return -1;
}

/* through OpSelect with a constant condition */
static uint32_t look_through(const gsa *a, uint32_t id)
{
    for (int guard = 0; guard < 16; guard++) {
        const spv_inst *s = dget(a, id);
        if (!s || s->op != OP_SELECT || s->n != 6) return id;
        int b = const_bool(a, s->w[2]);
        if (b < 0) return id;
        id = b ? s->w[3] : s->w[4];
    }
    return id;
}

/* ------------------------------------------------------------------ canonical hashing */

static uint64_t mix(uint64_t h, uint64_t x)
{
    h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

static uint64_t fin(uint64_t h) { return h < 2 ? h + 2 : h; }

static int commutative(const gsa *a, const spv_inst *in)
{
    switch (in->op) {
    case 128: case 129: case 132: case 133: case 148: case 164: case 165: case 166: case 167: case 170: case 171:
    case 180: case 181: case 182: case 183: case 197: case 198: case 199:
        return 1;
    case OP_EXT_INST:
        if (in->n < 7 || in->w[2] != a->glsl) return 0;
        return in->w[3] == GLSL_FMA || in->w[3] == GLSL_NMIN || in->w[3] == GLSL_NMAX || in->w[3] == GLSL_UMIN || in->w[3] == GLSL_SMIN ||
               in->w[3] == GLSL_UMAX || in->w[3] == GLSL_SMAX;
    }
    return 0;
}

static int is_input_arrayed(const gsa *a, uint32_t var)
{
    const spv_inst *v = dget(a, var);
    if (!v || v->op != SpvOpVariable || v->w[2] != SpvStorageClassInput) return 0;
    const spv_inst *t = dget(a, pointee(&a->m, a->def, a->bound, v->w[0]));
    return t && t->op == SpvOpTypeArray;
}

static uint64_t canon(gsa *a, uint32_t id, uint32_t vtx);

/* A pointer as a load sees it. */
static uint64_t canon_ptr(gsa *a, uint32_t p, uint32_t vtx)
{
    const spv_inst *d = dget(a, p);
    if (!d) return FAILH;
    if (d->op == SpvOpVariable) {
        uint32_t sc = d->w[2];
        if (sc == SpvStorageClassInput) return FAILH; /* a whole per-vertex array, or PrimitiveId/InvocationId */
        if (sc != SC_UNIFORM && sc != SC_UNIFORM_CONSTANT && sc != SC_STORAGE_BUFFER && sc != SC_PUSH_CONSTANT) return FAILH;
        return fin(mix(0x6770, p));
    }
    if (d->op != SpvOpAccessChain && d->op != SpvOpInBoundsAccessChain) return FAILH;
    uint32_t base = d->w[2];
    const spv_inst *b = dget(a, base);
    if (!b || b->op != SpvOpVariable) return FAILH;
    uint64_t h;
    if (b->w[2] == SpvStorageClassInput) {
        uint32_t v;
        if (!is_input_arrayed(a, base) || d->n < 5 || !const_u32v(a, d->w[3], &v) || v != vtx) return FAILH;
        h = mix(0x696e, base);
        for (uint32_t k = 4; k < (uint32_t)d->n - 1; k++) {
            uint32_t c;
            if (!const_u32v(a, d->w[k], &c)) return FAILH;
            h = mix(h, c);
        }
        return fin(h);
    }
    uint64_t hb = canon_ptr(a, base, vtx);
    if (hb == FAILH) return FAILH;
    h = mix(0x6368, hb);
    for (uint32_t k = 3; k < (uint32_t)d->n - 1; k++) {
        uint64_t hi = canon(a, d->w[k], vtx);
        if (hi == FAILH) return FAILH;
        h = mix(h, hi);
    }
    return fin(h);
}

static uint64_t canon_const(gsa *a, const spv_inst *c)
{
    uint64_t h = mix(0x636f, c->op);
    const spv_inst *t = dget(a, c->w[0]);
    if (t) h = mix(h, ((uint64_t)t->op << 32) | (t->n > 2 ? t->w[1] : 0));
    if (t && t->n > 3) h = mix(h, t->w[2]);
    for (uint32_t k = 2; k < (uint32_t)c->n - 1; k++) {
        if (c->op == SpvOpConstantComposite) {
            const spv_inst *e = dget(a, c->w[k]);
            h = mix(h, e ? canon_const(a, e) : 0);
        } else {
            h = mix(h, c->w[k]);
        }
    }
    return fin(h);
}

static uint64_t canon(gsa *a, uint32_t id, uint32_t vtx)
{
    if (!id || id >= a->bound) return FAILH;
    if (a->memo[vtx][id]) return a->memo[vtx][id];
    const spv_inst *in = dget(a, id);
    uint64_t h = FAILH;
    if (!in) goto out;
    uint32_t at = (uint32_t)a->def[id];
    if (in->op == SpvOpConstant || in->op == SpvOpConstantTrue || in->op == SpvOpConstantFalse || in->op == SpvOpConstantComposite ||
        in->op == OP_CONST_NULL) {
        h = canon_const(a, in);
        goto out;
    }
    if (in->op == SpvOpVariable && (at < a->fstart || at >= a->fend)) {
        h = fin(mix(0x7661, id));
        goto out;
    }
    if (at < a->fstart || at >= a->fend || !allowed_value_op(in->op)) goto out; /* spec constants, undef, anything else */
    if (in->op == OP_SELECT && const_bool(a, in->w[2]) >= 0) {
        h = canon(a, look_through(a, id), vtx);
        goto out;
    }
    if (in->op == SpvOpLoad) {
        if (in->n > 4 && (in->w[3] & 0x18)) goto out; /* availability/visibility scopes */
        uint64_t hp = canon_ptr(a, in->w[2], vtx);
        if (hp == FAILH) goto out;
        h = fin(mix(mix(0x6c64, in->w[0]), hp));
        goto out;
    }
    if (in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) goto out; /* only through a load */
    if (in->op == SpvOpCompositeExtract && in->n == 5) {
        /* a component of a vector built from scalars: that scalar */
        const spv_inst *cc = dget(a, look_through(a, in->w[2]));
        if (cc && cc->op == SpvOpCompositeConstruct && in->w[3] + 3 < cc->n) {
            const spv_inst *st = dget(a, cc->w[0]);
            if (st && st->op == SpvOpTypeVector && (uint32_t)cc->n - 3 == st->w[2]) {
                h = canon(a, cc->w[2 + in->w[3]], vtx);
                goto out;
            }
        }
    }
    h = mix(0x6f70, in->op);
    h = mix(h, in->w[0]);
    uint64_t ops[16];
    uint32_t nops = 0;
    int ok = 1;
    for (uint32_t k = 2; k < (uint32_t)in->n - 1 && ok; k++) {
        uint64_t x;
        if (operand_is_id(in, k)) {
            if (in->op == OP_EXT_INST && k == 2) x = mix(0x6578, in->w[k]); /* the import itself */
            else x = canon(a, in->w[k], vtx);
            if (x == FAILH) ok = 0;
        } else {
            x = mix(0x6c69, in->w[k]);
        }
        if (nops < 16) ops[nops++] = x;
        else h = mix(h, x);
    }
    if (!ok) goto out;
    if (commutative(a, in)) {
        uint32_t first = in->op == OP_EXT_INST ? 2 : 0; /* after the import and the instruction number */
        if (nops >= first + 2 && ops[first] > ops[first + 1]) {
            uint64_t t = ops[first];
            ops[first] = ops[first + 1];
            ops[first + 1] = t;
        }
    }
    for (uint32_t k = 0; k < nops; k++) h = mix(h, ops[k]);
    h = fin(h);
out:
    a->memo[vtx][id] = h;
    return h;
}

/* ------------------------------------------------------------------ geometry shader analysis */

static int key_cmp(const void *x, const void *y)
{
    const slot *a = x, *b = y;
    if (a->k.var != b->k.var) return a->k.var < b->k.var ? -1 : 1;
    if (a->k.n != b->k.n) return a->k.n < b->k.n ? -1 : 1;
    for (uint32_t i = 0; i < a->k.n; i++)
        if (a->k.idx[i] != b->k.idx[i]) return a->k.idx[i] < b->k.idx[i] ? -1 : 1;
    return 0;
}

/* The hash of position component c that emit e of a group stores, as canon() would give it for vertex j. */
static uint64_t pos_comp(gsa *a, const emit *e, uint32_t c, uint32_t j)
{
    uint32_t want_n = a->pos_member == UINT32_MAX ? 0 : 1;
    for (uint32_t i = 0; i < e->nslot; i++) {
        const slot *s = &e->s[i];
        if (s->k.var != a->pos_var) continue;
        if (want_n == 1 && s->k.idx[0] != a->pos_member) continue;
        if (s->k.n == want_n + 1 && s->k.idx[want_n] == c) return canon(a, s->val, j);
        if (s->k.n == want_n) {
            /* the whole vector: what CompositeExtract(c) of it hashes to */
            const spv_inst *v = dget(a, look_through(a, s->val));
            const spv_inst *vt = v ? dget(a, v->w[0]) : NULL;
            if (!vt || vt->op != SpvOpTypeVector) return FAILH;
            if (v->op == SpvOpCompositeConstruct && (uint32_t)v->n - 3 == vt->w[2] && c < vt->w[2]) return canon(a, v->w[2 + c], j);
            uint64_t hv = canon(a, s->val, j);
            if (hv == FAILH) return FAILH;
            uint64_t h = mix(0x6f70, SpvOpCompositeExtract);
            h = mix(h, vt->w[1]);
            h = mix(h, hv);
            h = mix(h, mix(0x6c69, c));
            return fin(h);
        }
    }
    return FAILH;
}

/* coefficients of an expression over pos[0..3] (each +-1 steps); nadd counts FAdd/FSub nodes */
static int lin(gsa *a, uint32_t id, uint32_t j, const uint64_t pos[4], int sign, int coef[4], int *nadd, int depth)
{
    if (depth > 8) return 0;
    id = look_through(a, id);
    uint64_t h = canon(a, id, j);
    if (h == FAILH) return 0;
    for (int c = 0; c < 4; c++)
        if (pos[c] != FAILH && h == pos[c]) {
            coef[c] += sign;
            return 1;
        }
    const spv_inst *in = dget(a, id);
    if (!in || in->n < 4) return 0;
    if (in->op == OP_FNEGATE) return lin(a, in->w[2], j, pos, -sign, coef, nadd, depth + 1);
    if ((in->op == OP_FADD || in->op == OP_FSUB) && in->n == 5) {
        (*nadd)++;
        return lin(a, in->w[2], j, pos, sign, coef, nadd, depth + 1) &&
               lin(a, in->w[3], j, pos, in->op == OP_FSUB ? -sign : sign, coef, nadd, depth + 1);
    }
    return 0;
}

/* One factor N/FClamp(L, 0, 1): the plane it tests for vertex j, as (c, a) with L = a * pos.c - pos.w. */
static int factor_plane(gsa *a, uint32_t id, const emit *e, uint32_t j, int *c_out, int *a_out)
{
    id = look_through(a, id);
    const spv_inst *in = dget(a, id);
    float lo, hi;
    if (!in || in->op != OP_EXT_INST || in->n != 8 || in->w[2] != a->glsl || (in->w[3] != GLSL_NCLAMP && in->w[3] != GLSL_FCLAMP))
        return 0;
    if (!const_f32(a, in->w[5], &lo) || !const_f32(a, in->w[6], &hi) || lo != 0.0f || !(hi > 0.0f)) return 0;
    uint64_t pos[4];
    for (int c = 0; c < 4; c++) pos[c] = pos_comp(a, e, (uint32_t)c, j);
    int coef[4] = {0, 0, 0, 0}, nadd = 0;
    if (!lin(a, in->w[4], j, pos, 1, coef, &nadd, 0) || nadd != 1 || coef[3] != -1) return 0;
    int which = -1;
    for (int c = 0; c < 3; c++) {
        if (!coef[c]) continue;
        if (which >= 0 || (coef[c] != 1 && coef[c] != -1)) return 0;
        which = c;
    }
    if (which < 0) return 0;
    *c_out = which;
    *a_out = coef[which];
    return 1;
}

/* The leaves of an FMul tree */
static int fmul_leaves(gsa *a, uint32_t id, uint32_t *out, int *n, int depth)
{
    id = look_through(a, id);
    const spv_inst *in = dget(a, id);
    if (depth < 4 && in && in->op == OP_FMUL && in->n == 5)
        return fmul_leaves(a, in->w[2], out, n, depth + 1) && fmul_leaves(a, in->w[3], out, n, depth + 1);
    if (*n >= 3) return 0;
    out[(*n)++] = id;
    return 1;
}

/* One term FOrdEqual(prod, 0): the plane all 3 vertices must be outside of for the term to be false. */
static int cull_term(gsa *a, uint32_t id, uint32_t g, int *uses_z)
{
    id = look_through(a, id);
    const spv_inst *in = dget(a, id);
    float z;
    if (!in || in->op != OP_FORD_EQUAL || in->n != 5) return 0;
    uint32_t prod = in->w[2];
    if (const_f32(a, in->w[2], &z)) prod = in->w[3];
    else if (!const_f32(a, in->w[3], &z)) return 0;
    if (z != 0.0f) return 0;
    uint32_t leaf[3];
    int n = 0;
    if (!fmul_leaves(a, prod, leaf, &n, 0) || n != 3) return 0;
    int used = 0, pc = -1, pa = 0;
    for (int i = 0; i < 3; i++) {
        int got = 0;
        for (uint32_t j = 0; j < 3 && !got; j++) {
            if (used & (1 << j)) continue;
            int c, s;
            if (factor_plane(a, leaf[i], &a->e[g * 3 + j], j, &c, &s)) {
                if (pc >= 0 && (c != pc || s != pa)) return 0;
                pc = c, pa = s;
                used |= 1 << j;
                got = 1;
            }
        }
        if (!got) return 0;
    }
    /* L = pa * pos.c - pos.w > 0 for all three: x/y: |x| > w side; z: z > w or z < -w; each half-space misses 0 <= z <= w, |x|,|y| <= w */
    if (pc == 2) *uses_z |= pa > 0 ? 2 : 1; /* 2: z > w (beyond the far plane), 1: z < -w (in front of the near plane) */
    return used == 7;
}

static int cull_cond(gsa *a, uint32_t id, uint32_t g, int *uses_z, int depth)
{
    id = look_through(a, id);
    const spv_inst *in = dget(a, id);
    if (!in || depth > 12) return 0;
    if (in->op == OP_LOGICAL_AND && in->n == 5) return cull_cond(a, in->w[2], g, uses_z, depth + 1) && cull_cond(a, in->w[3], g, uses_z, depth + 1);
    return cull_term(a, id, g, uses_z);
}

static void gsa_free(gsa *a)
{
    free(a->def);
    free(a->e);
    free(a->guard);
    for (int j = 0; j < 3; j++) free(a->memo[j]);
    spv_free(&a->m);
}

static int analyse_gs(gsa *a, const uint32_t *code, size_t size, uint32_t max_views, vkb_cubefold_result *r)
{
    memset(a, 0, sizeof(*a));
    if (spv_parse(&a->m, code, size) != 0 || index_defs(&a->m, &a->def, &a->bound) != 0) return why(r, "geometry shader unreadable"), 0;
    spv_mod *m = &a->m;
    if (spv_execution_model(m) != SpvExecutionModelGeometry) return why(r, "not a geometry shader"), 0;
    for (int j = 0; j < 3; j++)
        if (!(a->memo[j] = calloc(a->bound ? a->bound : 1, sizeof(uint64_t)))) return why(r, "out of memory"), 0;
    int tri = 0, strip = 0, nfunc = 0, neps = 0;
    uint32_t outv = 0, inv = 1, ep_func = 0;
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        switch (in->op) {
        case SpvOpEntryPoint: neps++, ep_func = in->w[1]; break;
        case SpvOpExecutionMode:
            if (in->w[1] == EM_TRIANGLES) tri = 1;
            if (in->w[1] == EM_OUTPUT_TRIANGLE_STRIP) strip = 1;
            if (in->w[1] == EM_OUTPUT_VERTICES && in->n >= 4) outv = in->w[2];
            if (in->w[1] == EM_INVOCATIONS && in->n >= 4) inv = in->w[2];
            break;
        case SpvOpCapability: if (in->w[0] == CAP_GEOMETRY_STREAMS) return why(r, "geometry streams"), 0; break;
        case SpvOpDecorate:
            if (in->w[1] == DEC_STREAM || in->w[1] == DEC_XFB_BUFFER || in->w[1] == DEC_XFB_STRIDE) return why(r, "transform feedback"), 0;
            if (in->w[1] == DEC_SPEC_ID) return why(r, "specialization constants"), 0;
            if (in->w[1] == SpvDecorationBuiltIn && (in->w[2] == BI_PRIMITIVE_ID || in->w[2] == BI_INVOCATION_ID || in->w[2] == BI_VIEWPORT_INDEX ||
                                                     in->w[2] == SpvBuiltInClipDistance || in->w[2] == SpvBuiltInCullDistance))
                return why(r, "reads or writes built-in %u", in->w[2]), 0;
            if (in->w[1] == SpvDecorationBuiltIn && in->w[2] == BI_LAYER) a->layer_var = in->w[0];
            if (in->w[1] == SpvDecorationBuiltIn && in->w[2] == SpvBuiltInPosition && storage_of_var(a, in->w[0]) == SpvStorageClassOutput) {
                a->pos_var = in->w[0];
                a->pos_member = UINT32_MAX;
            }
            break;
        case SpvOpMemberDecorate:
            if (in->w[2] == DEC_STREAM || in->w[2] == DEC_XFB_BUFFER) return why(r, "transform feedback"), 0;
            break;
        case SpvOpFunction: nfunc++; break;
        case SpvOpExtInstImport:
            if (in->n >= 6 && !memcmp(&in->w[1], "GLSL.std.450", 13)) a->glsl = in->w[0];
            break;
        default: break;
        }
    }
    if (neps != 1 || nfunc != 1) return why(r, "%d entry points, %d functions", neps, nfunc), 0;
    if (!tri || !strip || inv != 1 || !outv || outv % 3) return why(r, "not triangles in, a strip out, 1 invocation (%u vertices, %u invocations)", outv, inv), 0;
    if (outv / 3 < 2 || outv / 3 > MAXK || outv / 3 > max_views) return why(r, "%u faces (views up to %u)", outv / 3, max_views), 0;
    if (!a->layer_var) return why(r, "no Layer output"), 0;
    /* Position as a block member of an output variable */
    if (!a->pos_var)
        for (uint32_t i = 0; i < m->count; i++) {
            const spv_inst *in = &m->ins[i];
            if (in->op != SpvOpVariable || in->w[2] != SpvStorageClassOutput) continue;
            uint32_t st = pointee(m, a->def, a->bound, in->w[0]);
            int64_t mb = member_builtin(m, st, SpvBuiltInPosition);
            if (mb >= 0) a->pos_var = in->w[1], a->pos_member = (uint32_t)mb;
        }
    if (!a->pos_var) return why(r, "no Position output"), 0;
    /* the function */
    int f = spv_find_op(m, SpvOpFunction, 0);
    a->fstart = (uint32_t)f;
    a->fend = a->fstart;
    while (a->fend < m->count && m->ins[a->fend].op != SpvOpFunctionEnd) a->fend++;
    if (m->ins[f].w[1] != ep_func) return why(r, "entry point is not the function"), 0;
    a->e = calloc(outv, sizeof(emit));
    a->guard = calloc(outv / 3, sizeof(uint32_t));
    if (!a->e || !a->guard) return why(r, "out of memory"), 0;
    /* blocks: straight, or the then-block of an if without else */
    uint32_t cur_block = 0, cur_guard = 0, then_block = 0, merge_block = 0, pending_cond = 0, pending_merge = 0;
    slot live[MAXKEY];
    uint32_t nlive = 0, since_end = 0;
    for (uint32_t i = a->fstart + 1; i < a->fend; i++) {
        const spv_inst *in = &m->ins[i];
        switch (in->op) {
        case SpvOpLabel:
            cur_block = in->w[0];
            if (pending_merge && cur_block == then_block) {
                cur_guard = pending_cond;
            } else if (merge_block && cur_block == merge_block) {
                cur_guard = 0;
                merge_block = 0;
            } else if (pending_merge || then_block) {
                return why(r, "unexpected block order"), 0;
            }
            pending_merge = 0;
            continue;
        case SpvOpSelectionMerge:
            if (cur_guard || then_block) return why(r, "nested selection"), 0;
            pending_merge = in->w[0];
            continue;
        case SpvOpBranchConditional:
            if (!pending_merge || in->n < 4) return why(r, "branch without a merge"), 0;
            if (since_end) return why(r, "a group split over blocks"), 0;
            /* w[0] condition, w[1] true label, w[2] false label: emit when true, the false edge to the merge */
            if (in->w[1] == pending_merge) return why(r, "an if whose then-block is the merge"), 0;
            if (in->w[2] != pending_merge) return why(r, "an if with an else"), 0;
            then_block = in->w[1];
            merge_block = pending_merge;
            pending_cond = in->w[0];
            /* the next label must be the then-block */
            if (i + 1 >= a->fend || m->ins[i + 1].op != SpvOpLabel || m->ins[i + 1].w[0] != then_block) return why(r, "then-block not next"), 0;
            continue;
        case SpvOpBranch:
            if (since_end) return why(r, "a group split over blocks"), 0;
            if (then_block && cur_block == then_block) {
                if (in->w[0] != merge_block) return why(r, "then-block does not end at its merge"), 0;
                then_block = 0;
                pending_merge = 1; /* the merge label comes next */
                if (i + 1 >= a->fend || m->ins[i + 1].op != SpvOpLabel || m->ins[i + 1].w[0] != merge_block) return why(r, "merge not next"), 0;
                pending_merge = 0;
            } else {
                if (i + 1 >= a->fend || m->ins[i + 1].op != SpvOpLabel || m->ins[i + 1].w[0] != in->w[0]) return why(r, "jump"), 0;
            }
            continue;
        case SpvOpReturn: case SpvOpLine: case SpvOpNoLine:
            continue;
        case SpvOpStore: {
            if (in->n > 3 && (in->w[2] & 0x18)) return why(r, "store with scopes"), 0;
            const spv_inst *p = dget(a, in->w[0]);
            key k;
            memset(&k, 0, sizeof(k));
            uint32_t ptype = 0;
            if (p && p->op == SpvOpVariable && p->w[2] == SpvStorageClassOutput) {
                k.var = in->w[0];
                ptype = p->w[0];
            } else if (p && (p->op == SpvOpAccessChain || p->op == SpvOpInBoundsAccessChain) && storage_of_var(a, p->w[2]) == SpvStorageClassOutput) {
                k.var = p->w[2];
                ptype = p->w[0];
                for (uint32_t q = 3; q < (uint32_t)p->n - 1; q++) {
                    if (k.n == MAXIDX || !const_u32v(a, p->w[q], &k.idx[k.n])) return why(r, "output store through a variable index"), 0;
                    k.n++;
                }
            } else {
                return why(r, "a store to memory"), 0;
            }
            uint32_t s;
            for (s = 0; s < nlive; s++)
                if (!key_cmp(&live[s], &(slot){k, 0, 0})) break;
            if (s == nlive) {
                if (nlive == MAXKEY) return why(r, "too many outputs"), 0;
                nlive++;
            }
            live[s].k = k, live[s].val = in->w[1], live[s].ptype = ptype;
            continue;
        }
        case OP_EMIT: {
            if (a->nemit >= outv) return why(r, "more emits than OutputVertices"), 0;
            emit *e = &a->e[a->nemit++];
            e->block = cur_block;
            e->nslot = nlive;
            memcpy(e->s, live, nlive * sizeof(slot));
            qsort(e->s, e->nslot, sizeof(slot), key_cmp);
            nlive = 0; /* outputs are undefined after an emit */
            if (since_end == 0) a->guard[a->ngroup] = cur_guard;
            else if (a->e[a->nemit - 2].block != cur_block) return why(r, "a group over blocks"), 0;
            since_end++;
            if (since_end > 3) return why(r, "a strip of more than 3 vertices"), 0;
            continue;
        }
        case OP_END_PRIM:
            if (since_end != 3) return why(r, "a primitive of %u vertices", since_end), 0;
            since_end = 0;
            a->ngroup++;
            continue;
        default:
            if (!allowed_value_op(in->op)) return why(r, "instruction %u in the geometry shader", in->op), 0;
            if (in->op == SpvOpLoad && in->n > 4 && (in->w[3] & 0x18)) return why(r, "load with scopes"), 0;
            if (in->op == OP_EXT_INST && in->w[2] != a->glsl) return why(r, "extended instruction set"), 0;
            continue;
        }
    }
    if (since_end || a->ngroup * 3 != outv || a->nemit != outv) return why(r, "%u groups of 3 for %u vertices", a->ngroup, outv), 0;
    /* same keys before every emit; Layer constant per group, a permutation */
    uint32_t seen = 0;
    for (uint32_t e = 0; e < a->nemit; e++) {
        if (a->e[e].nslot != a->e[0].nslot) return why(r, "outputs differ between emits"), 0;
        for (uint32_t s = 0; s < a->e[e].nslot; s++) {
            if (key_cmp(&a->e[e].s[s], &a->e[0].s[s])) return why(r, "outputs differ between emits"), 0;
            if (s && a->e[e].s[s].k.var == a->e[e].s[s - 1].k.var && a->e[e].s[s].k.n != a->e[e].s[s - 1].k.n)
                return why(r, "overlapping output stores"), 0;
        }
    }
    for (uint32_t g = 0; g < a->ngroup; g++) {
        uint32_t L = UINT32_MAX;
        for (uint32_t j = 0; j < 3; j++) {
            const emit *e = &a->e[g * 3 + j];
            uint32_t v = UINT32_MAX;
            for (uint32_t s = 0; s < e->nslot; s++)
                if (e->s[s].k.var == a->layer_var && e->s[s].k.n == 0 && !const_u32v(a, look_through(a, e->s[s].val), &v)) v = UINT32_MAX - 1;
            if (v >= a->ngroup) return why(r, "Layer not a constant face index"), 0;
            if (j && v != L) return why(r, "Layer differs inside a group"), 0;
            L = v;
        }
        if (seen & (1u << L)) return why(r, "two groups on layer %u", L), 0;
        seen |= 1u << L;
        a->layer[g] = L;
    }
    /* exactness: emit j of each group is emit 0's function of its own vertex */
    for (uint32_t g = 0; g < a->ngroup; g++)
        for (uint32_t s = 0; s < a->e[0].nslot; s++) {
            uint64_t h0 = canon(a, a->e[g * 3].s[s].val, 0);
            if (h0 == FAILH) return why(r, "face %u output %u reads another vertex or something not foldable", g, a->e[0].s[s].k.var), 0;
            for (uint32_t j = 1; j < 3; j++)
                if (canon(a, a->e[g * 3 + j].s[s].val, j) != h0)
                    return why(r, "face %u vertex %u output %u is not vertex 0's function of its own vertex", g, j, a->e[0].s[s].k.var), 0;
        }
    /* the per-face culls */
    for (uint32_t g = 0; g < a->ngroup; g++) {
        if (!a->guard[g]) continue;
        if (!cull_cond(a, a->guard[g], g, &r->uses_z, 0)) return why(r, "face %u's condition is not a frustum cull", g), 0;
        r->culled++;
    }
    r->k = a->ngroup;
    return 1;
}

/* ------------------------------------------------------------------ the vertex shader */

typedef struct vsb {
    spv_mod v;
    int32_t *vdef; /* stale after inserts: only used before them */
    uint32_t vbound;
    uint32_t *imp; /* gs id -> vs id (globals) */
    gsa *a;
    vkb_cubefold_result *r;
    int fail;
} vsb;

static int vs_find_dup(spv_mod *v, uint16_t op, const uint32_t *w, uint16_t n)
{
    /* an existing non-aggregate type with the same operands (w[0] the result id is skipped) */
    uint32_t end = spv_types_end(v);
    for (uint32_t i = 0; i < end; i++) {
        const spv_inst *in = &v->ins[i];
        if (in->op != op || in->n != n + 1) continue;
        if (n <= 1 || !memcmp(in->w + 1, w + 1, (size_t)(n - 1) * 4)) return (int)in->w[0];
    }
    return 0;
}

static void copy_decorations(vsb *b, uint32_t gid, uint32_t vid)
{
    spv_mod *g = &b->a->m;
    for (uint32_t i = 0; i < g->count; i++) {
        const spv_inst *in = &g->ins[i];
        if ((in->op == SpvOpDecorate || in->op == SpvOpMemberDecorate) && in->w[0] == gid) {
            uint32_t w[16];
            uint16_t n = (uint16_t)(in->n - 1);
            if (n > 16) continue;
            memcpy(w, in->w, (size_t)n * 4);
            w[0] = vid;
            spv_insert(&b->v, spv_annotations_end(&b->v), in->op, w, n);
        }
    }
}

static uint32_t imp(vsb *b, uint32_t gid);

static uint32_t imp_inner(vsb *b, uint32_t gid)
{
    const spv_inst *in = dget(b->a, gid);
    spv_mod *v = &b->v;
    if (!in) return 0;
    uint32_t w[256];
    if (in->n - 1 > 256) {
        why(b->r, "instruction %u too long to bring over", in->op);
        return 0;
    }
    uint16_t n = (uint16_t)(in->n - 1);
    memcpy(w, in->w, (size_t)n * 4);
    switch (in->op) {
    case SpvOpExtInstImport:
        return gid == b->a->glsl ? spv_glsl_std450(v) : 0;
    case SpvOpTypeVoid: case SpvOpTypeBool: case SpvOpTypeInt: case SpvOpTypeFloat: case SpvOpTypeVector: case OP_TYPE_MATRIX:
    case OP_TYPE_IMAGE: case OP_TYPE_SAMPLER: case OP_TYPE_SAMPLED_IMAGE: case SpvOpTypePointer: {
        /* non-aggregate: must be unique; operands mapped first */
        if (in->op == SpvOpTypeVector || in->op == OP_TYPE_MATRIX || in->op == OP_TYPE_SAMPLED_IMAGE) {
            if (!(w[1] = imp(b, w[1]))) return 0;
        } else if (in->op == OP_TYPE_IMAGE) {
            if (!(w[1] = imp(b, w[1]))) return 0;
        } else if (in->op == SpvOpTypePointer) {
            if (!(w[2] = imp(b, w[2]))) return 0;
        }
        int d = vs_find_dup(v, in->op, w, n);
        if (d) return (uint32_t)d;
        w[0] = spv_new_id(v);
        spv_insert(v, spv_types_end(v), in->op, w, n);
        return w[0];
    }
    case SpvOpTypeArray: case SpvOpTypeRuntimeArray: case SpvOpTypeStruct: {
        uint32_t first = 1, last = in->op == SpvOpTypeArray ? 3 : n;
        for (uint32_t k = first; k < last; k++)
            if (!(w[k] = imp(b, w[k]))) return 0;
        w[0] = spv_new_id(v);
        spv_insert(v, spv_types_end(v), in->op, w, n);
        copy_decorations(b, gid, w[0]);
        return w[0];
    }
    case SpvOpConstant: case SpvOpConstantTrue: case SpvOpConstantFalse: case OP_CONST_NULL: case SpvOpConstantComposite: {
        if (!(w[0] = imp(b, w[0]))) return 0;
        if (in->op == SpvOpConstantComposite)
            for (uint32_t k = 2; k < n; k++)
                if (!(w[k] = imp(b, w[k]))) return 0;
        w[1] = spv_new_id(v);
        spv_insert(v, spv_types_end(v), in->op, w, n);
        return w[1];
    }
    case SpvOpVariable: {
        uint32_t sc = w[2];
        if (sc != SC_UNIFORM && sc != SC_UNIFORM_CONSTANT && sc != SC_STORAGE_BUFFER) {
            why(b->r, "the geometry shader reads storage class %u", sc);
            return 0;
        }
        if (n != 3 || !(w[0] = imp(b, w[0]))) return 0;
        w[1] = spv_new_id(v);
        spv_insert(v, spv_types_end(v), SpvOpVariable, w, 3);
        copy_decorations(b, gid, w[1]);
        if (spv_version(v) >= 0x00010400) spv_add_interface(v, w[1]);
        return w[1];
    }
    default:
        why(b->r, "cannot bring over instruction %u", in->op);
        return 0;
    }
}

static uint32_t imp(vsb *b, uint32_t gid)
{
    if (!gid || gid >= b->a->bound) return 0;
    if (b->imp[gid]) return b->imp[gid];
    uint32_t id = imp_inner(b, gid);
    if (!id) b->fail = 1;
    b->imp[gid] = id;
    return id;
}

typedef struct vsout {
    uint32_t var;        /* the VS's (now Private) variable */
    uint32_t loc;        /* Location, or UINT32_MAX for Position */
    uint32_t member;     /* Position's member in a block, or UINT32_MAX */
    uint32_t type;       /* pointee type */
} vsout;

/* Type equality across the two modules for scalar/vector types (by shape). */
static int same_shape(const spv_mod *g, const int32_t *gdef, uint32_t gb, uint32_t gt, const spv_mod *v, const int32_t *vdef, uint32_t vb, uint32_t vt)
{
    (void)vdef, (void)vb; /* the vertex module may have been edited: its ids are looked up afresh */
    int yd = vt ? spv_find_def(v, vt) : -1;
    if (!gt || gt >= gb || gdef[gt] < 0 || yd < 0) return 0;
    const spv_inst *x = &g->ins[gdef[gt]], *y = &v->ins[yd];
    if (x->op != y->op || x->n != y->n) return 0;
    if (x->op == SpvOpTypeFloat || x->op == SpvOpTypeInt) return !memcmp(x->w + 1, y->w + 1, (size_t)(x->n - 2) * 4);
    if (x->op == SpvOpTypeVector) return x->w[2] == y->w[2] && same_shape(g, gdef, gb, x->w[1], v, vdef, vb, y->w[1]);
    return 0;
}

/* float controls and other modes that change arithmetic must be the same in both */
static int modes_match(gsa *a, spv_mod *v, int32_t *vdef, uint32_t vbound)
{
    uint64_t gm[16], vm[16];
    int ng = 0, nv = 0;
    for (int pass = 0; pass < 2; pass++) {
        const spv_mod *m = pass ? v : &a->m;
        for (uint32_t i = 0; i < m->count; i++) {
            const spv_inst *in = &m->ins[i];
            if (in->op != SpvOpExecutionMode && in->op != SpvOpExecutionModeId) continue;
            uint32_t mode = in->w[1];
            if (!pass && (mode == EM_INVOCATIONS || (mode >= EM_INPUT_POINTS && mode <= EM_OUTPUT_TRIANGLE_STRIP))) continue;
            uint64_t h = mix(0x6d64, mode);
            for (uint32_t k = 2; k < (uint32_t)in->n - 1; k++) {
                uint32_t x = in->w[k];
                if (in->op == SpvOpExecutionModeId) {
                    /* ids: a type (by width) or a constant (by value) */
                    const spv_inst *d = NULL;
                    if (pass) d = x < vbound && vdef[x] >= 0 ? &v->ins[vdef[x]] : NULL;
                    else d = dget(a, x);
                    if (!d) return 0;
                    x = (d->op == SpvOpTypeFloat || d->op == SpvOpTypeInt) ? 0x10000u | d->w[1] : d->op == SpvOpConstant ? d->w[2] : 0xffffffffu;
                }
                h = mix(h, x);
            }
            if (pass) {
                if (nv < 16) vm[nv++] = h;
            } else if (ng < 16) {
                gm[ng++] = h;
            }
        }
    }
    if (ng != nv) return 0;
    for (int i = 0; i < ng; i++) {
        int found = 0;
        for (int k = 0; k < nv && !found; k++)
            if (gm[i] == vm[k]) vm[k] = 0, found = 1;
        if (!found) return 0;
    }
    return 1;
}

uint32_t *vkb_cubefold_vs(const uint32_t *vs, size_t vs_size, const uint32_t *gs, size_t gs_size, uint32_t max_views, size_t *out_size,
                          vkb_cubefold_result *r)
{
    memset(r, 0, sizeof(*r));
    *out_size = 0;
    gsa a;
    vsb b;
    memset(&b, 0, sizeof(b));
    uint32_t *out = NULL;
    vsout vo[64];
    uint32_t nvo = 0;
    if (!analyse_gs(&a, gs, gs_size, max_views, r)) goto done_gs;
    b.a = &a;
    b.r = r;
    spv_mod *v = &b.v;
    if (spv_parse(v, vs, vs_size) != 0 || index_defs(v, &b.vdef, &b.vbound) != 0) {
        why(r, "vertex shader unreadable");
        goto done;
    }
    if (spv_execution_model(v) != SpvExecutionModelVertex) {
        why(r, "not a vertex shader");
        goto done;
    }
    b.imp = calloc(a.bound, sizeof(uint32_t));
    if (!b.imp) goto done;
    /* entry point, memory model, modes */
    uint32_t ep_func = 0;
    int neps = 0;
    for (uint32_t i = 0; i < v->count; i++)
        if (v->ins[i].op == SpvOpEntryPoint) neps++, ep_func = v->ins[i].w[1];
    int gmm = spv_find_op(&a.m, SpvOpMemoryModel, 0), vmm = spv_find_op(v, SpvOpMemoryModel, 0);
    if (neps != 1 || gmm < 0 || vmm < 0 || a.m.ins[gmm].w[0] != v->ins[vmm].w[0] || a.m.ins[gmm].w[1] != v->ins[vmm].w[1]) {
        why(r, "entry points or memory models differ");
        goto done;
    }
    if (!modes_match(&a, v, b.vdef, b.vbound)) {
        why(r, "the shaders' float-control modes differ");
        goto done;
    }
    /* the VS's outputs; no pointer to an output passed to a function; no ViewIndex */
    for (uint32_t i = 0; i < v->count; i++) {
        const spv_inst *in = &v->ins[i];
        if (in->op == SpvOpDecorate && in->w[1] == SpvDecorationBuiltIn && in->w[2] == BI_VIEW_INDEX) {
            why(r, "the vertex shader reads ViewIndex");
            goto done;
        }
        if (in->op == SpvOpTypeFunction)
            for (uint32_t k = 2; k < (uint32_t)in->n - 1; k++) {
                int d = b.vdef[in->w[k]];
                if (d >= 0 && v->ins[d].op == SpvOpTypePointer && v->ins[d].w[1] == SpvStorageClassOutput) {
                    why(r, "an output pointer passed to a function");
                    goto done;
                }
            }
        if (in->op == OP_COPY_MEMORY) {
            why(r, "OpCopyMemory in the vertex shader");
            goto done;
        }
        if (in->op != SpvOpVariable || in->w[2] != SpvStorageClassOutput) continue;
        if (nvo == 64) {
            why(r, "too many vertex outputs");
            goto done;
        }
        uint32_t var = in->w[1], t = pointee(v, b.vdef, b.vbound, in->w[0]);
        int64_t loc = deco(v, var, SpvDecorationLocation), bi = deco(v, var, SpvDecorationBuiltIn), cmp = deco(v, var, SpvDecorationComponent);
        vo[nvo].var = var, vo[nvo].type = t, vo[nvo].member = UINT32_MAX, vo[nvo].loc = UINT32_MAX - 1;
        if (loc >= 0) {
            if (cmp > 0) {
                why(r, "a vertex output with a component");
                goto done;
            }
            vo[nvo].loc = (uint32_t)loc;
        } else if (bi == SpvBuiltInPosition) {
            vo[nvo].loc = UINT32_MAX;
        } else if (bi < 0) {
            int64_t mb = member_builtin(v, t, SpvBuiltInPosition);
            if (mb >= 0) vo[nvo].loc = UINT32_MAX, vo[nvo].member = (uint32_t)mb;
        }
        nvo++;
    }
    /* ------------------------------------------------ edits from here (vdef is stale after the first insert) */
    /* 1. outputs -> Private. Phase a (definition table still fresh): every pointer into a demoted variable (the variables and the
     * access chains built on them, in order) and its pointee; any other use of such a pointer is refused. Phase b: the Private pointer
     * types (inserts). Phase c: the result types swapped in place. */
    int32_t *vdef = b.vdef;
    uint32_t vbound = b.vbound;
    uint32_t dptr[512], dpt[512], nd = 0;
    {
        for (uint32_t o = 0; o < nvo; o++) {
            const spv_inst *vi = &v->ins[vdef[vo[o].var]];
            dptr[nd] = vo[o].var, dpt[nd++] = pointee(v, vdef, vbound, vi->w[0]);
        }
        int infunc = 0;
        for (uint32_t i = 0; i < v->count; i++) {
            const spv_inst *in = &v->ins[i];
            if (in->op == SpvOpFunction) infunc = 1;
            if (in->op == SpvOpFunctionEnd) infunc = 0;
            if (!infunc) continue;
            int base_hit = 0;
            if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 4) {
                for (uint32_t q = 0; q < nd; q++) base_hit |= dptr[q] == in->w[2];
                if (base_hit) {
                    if (nd == 512) {
                        why(r, "too many output pointers");
                        goto done;
                    }
                    dptr[nd] = in->w[1], dpt[nd++] = pointee(v, vdef, vbound, in->w[0]);
                }
                for (uint32_t k = 3; k < (uint32_t)in->n - 1; k++)
                    for (uint32_t q = 0; q < nd; q++)
                        if (in->w[k] == dptr[q]) {
                            why(r, "an output pointer used as an index");
                            goto done;
                        }
                continue;
            }
            uint32_t from = 0;
            if (in->op == OP_EXT_INST) continue;    /* a pointer operand (Modf/Frexp's out parameter) takes a Private one as well */
            if (in->op == SpvOpLoad) from = 3;      /* the pointer operand is fine */
            else if (in->op == SpvOpStore) from = 1; /* the pointer operand is fine */
            else if (has_type(in->op) && spv_result_id(in)) from = 2;
            for (uint32_t k = from; k < (uint32_t)in->n - 1; k++)
                for (uint32_t q = 0; q < nd; q++)
                    if (in->w[k] == dptr[q]) {
                        why(r, "an output pointer used by instruction %u", in->op);
                        goto done;
                    }
        }
        uint32_t np[512];
        for (uint32_t q = 0; q < nd; q++) {
            if (!dpt[q]) {
                why(r, "output pointer type");
                goto done;
            }
            np[q] = spv_type_pointer(v, SpvStorageClassPrivate, dpt[q]);
        }
        for (uint32_t i = 0; i < v->count; i++) {
            spv_inst *in = &v->ins[i];
            if (in->op != SpvOpVariable && in->op != SpvOpAccessChain && in->op != SpvOpInBoundsAccessChain) continue;
            for (uint32_t q = 0; q < nd; q++)
                if (in->w[1] == dptr[q]) {
                    in->w[0] = np[q];
                    if (in->op == SpvOpVariable) in->w[2] = SpvStorageClassPrivate;
                }
        }
        /* the variables after their new pointer types: moved to the end of the globals */
        for (uint32_t o = 0; o < nvo; o++)
            for (uint32_t i = 0; i < v->count; i++) {
                spv_inst *in = &v->ins[i];
                if (in->op != SpvOpVariable || in->w[1] != vo[o].var) continue;
                uint32_t w[4];
                uint16_t n = (uint16_t)(in->n - 1);
                if (n > 4) {
                    why(r, "an output with an initializer");
                    goto done;
                }
                memcpy(w, in->w, n * 4u);
                spv_remove(v, i);
                spv_insert(v, spv_types_end(v), SpvOpVariable, w, n);
                break;
            }
        /* decorations of the demoted variables and of Position's block type */
        for (uint32_t o = 0; o < nvo; o++) {
            static const uint32_t drop[] = {SpvDecorationLocation, SpvDecorationComponent, SpvDecorationFlat, 13 /* NoPerspective */, 16 /* Centroid */,
                                            17 /* Sample */, 18 /* Invariant */, SpvDecorationBuiltIn, 32 /* Index */, DEC_XFB_BUFFER, DEC_XFB_STRIDE, 35 /* Offset */};
            for (size_t d = 0; d < sizeof(drop) / sizeof(drop[0]); d++) spv_remove_decoration(v, vo[o].var, drop[d]);
            uint32_t st = vo[o].type;
            int is_block = 0;
            for (uint32_t i = 0; i < v->count; i++)
                if (v->ins[i].op == SpvOpMemberDecorate && v->ins[i].w[0] == st && v->ins[i].w[2] == SpvDecorationBuiltIn) is_block = 1;
            if (is_block) {
                /* the block type must be this variable's alone */
                int users = 0;
                for (uint32_t i = 0; i < v->count; i++) {
                    const spv_inst *in = &v->ins[i];
                    if (in->op == SpvOpTypePointer && in->w[2] == st) users++;
                    if ((in->op == SpvOpTypeArray || in->op == SpvOpTypeRuntimeArray) && in->w[1] == st) users += 2;
                    if (in->op == SpvOpTypeStruct)
                        for (uint32_t k = 1; k < (uint32_t)in->n - 1; k++) users += in->w[k] == st ? 2 : 0;
                }
                if (users > 2) {
                    why(r, "the vertex output block type is shared");
                    goto done;
                }
                for (uint32_t i = 0; i < v->count;) {
                    const spv_inst *in = &v->ins[i];
                    if ((in->op == SpvOpMemberDecorate && in->w[0] == st) || (in->op == SpvOpDecorate && in->w[0] == st && in->w[1] == SpvDecorationBlock))
                        spv_remove(v, i);
                    else
                        i++;
                }
            }
        }
        if (spv_version(v) < 0x00010400)
            for (uint32_t i = 0; i < v->count; i++) {
                spv_inst *in = &v->ins[i];
                if (in->op != SpvOpEntryPoint) continue;
                /* interface ids start after the name's words */
                uint32_t k = 2;
                while (k < (uint32_t)in->n - 1 && memchr(&in->w[k], 0, 4) == NULL) k++;
                k++;
                for (uint32_t q = k; q < (uint32_t)in->n - 1;) {
                    int drop = 0;
                    for (uint32_t o = 0; o < nvo; o++) drop |= in->w[q] == vo[o].var;
                    if (drop) {
                        memmove(&in->w[q], &in->w[q + 1], (size_t)(in->n - 2 - q) * 4);
                        in->n--;
                    } else {
                        q++;
                    }
                }
            }
    }
    if (v->err) goto done;
    /* 2. ViewIndex */
    uint32_t u32 = spv_type_int(v, 32, 0);
    uint32_t vi_ptr = spv_type_pointer(v, SpvStorageClassInput, u32);
    uint32_t vi_var = spv_new_id(v);
    {
        uint32_t w[3] = {vi_ptr, vi_var, SpvStorageClassInput};
        spv_insert(v, spv_types_end(v), SpvOpVariable, w, 3);
        uint32_t d[3] = {vi_var, SpvDecorationBuiltIn, BI_VIEW_INDEX};
        spv_insert(v, spv_annotations_end(v), SpvOpDecorate, d, 3);
        spv_add_interface(v, vi_var);
        spv_add_capability(v, CAP_MULTIVIEW);
        if (spv_version(v) < 0x00010300) {
            static const char ext[] = "SPV_KHR_multiview";
            uint32_t ew[8] = {0};
            memcpy(ew, ext, sizeof(ext));
            int at = spv_find_op(v, SpvOpExtInstImport, 0);
            if (at < 0) at = spv_find_op(v, SpvOpMemoryModel, 0);
            if (at >= 0) spv_insert(v, (uint32_t)at, SpvOpExtension, ew, (uint16_t)((sizeof(ext) + 4) / 4));
        }
    }
    /* capabilities and extensions the geometry shader's code may need */
    for (uint32_t i = 0; i < a.m.count; i++) {
        const spv_inst *in = &a.m.ins[i];
        if (in->op == SpvOpCapability && in->w[0] != CAP_GEOMETRY && in->w[0] != CAP_GEOMETRY_POINT_SIZE && in->w[0] != CAP_GEOMETRY_STREAMS)
            spv_add_capability(v, in->w[0]);
        if (in->op == SpvOpExtension) {
            int have = 0;
            for (uint32_t q = 0; q < v->count && !have; q++)
                have = v->ins[q].op == SpvOpExtension && v->ins[q].n == in->n && !memcmp(v->ins[q].w, in->w, (size_t)(in->n - 1) * 4);
            if (!have) spv_insert(v, 0, SpvOpExtension, in->w, (uint16_t)(in->n - 1));
        }
    }
    /* keep capabilities before extensions: SPIR-V's layout wants Capability, Extension, ExtInstImport, MemoryModel */
    for (uint32_t i = 1; i < v->count; i++) {
        if (v->ins[i].op != SpvOpCapability) continue;
        uint32_t j = i;
        while (j > 0 && v->ins[j - 1].op == SpvOpExtension) {
            spv_inst t = v->ins[j - 1];
            v->ins[j - 1] = v->ins[j];
            v->ins[j] = t;
            j--;
        }
    }
    /* 3. new outputs: one per geometry output variable but Layer */
    uint32_t gout[MAXKEY], vout[MAXKEY], ngout = 0;
    for (uint32_t s = 0; s < a.e[0].nslot; s++) {
        uint32_t gv = a.e[0].s[s].k.var;
        if (gv == a.layer_var) continue;
        int have = 0;
        for (uint32_t q = 0; q < ngout; q++) have |= gout[q] == gv;
        if (have) continue;
        const spv_inst *gvi = dget(&a, gv);
        uint32_t pt = imp(&b, gvi->w[0]);
        if (!pt) goto done;
        uint32_t nv = spv_new_id(v), w[3] = {pt, nv, SpvStorageClassOutput};
        spv_insert(v, spv_types_end(v), SpvOpVariable, w, 3);
        copy_decorations(&b, gv, nv);
        spv_add_interface(v, nv);
        gout[ngout] = gv, vout[ngout++] = nv;
    }
    if (b.fail || v->err) {
        why(r, "outputs could not be declared");
        goto done;
    }
    /* 4. the switch at the entry function's OpReturn: built into a list, then inserted */
    {
        uint32_t cap = 4096, nw = 0;
        typedef struct { uint16_t op, n; uint32_t w[32]; } ins_t;
        ins_t *code = malloc(cap * sizeof(ins_t));
        uint32_t *map = calloc(a.bound, sizeof(uint32_t));
        uint8_t *need = calloc(a.bound, 1);
        if (!code || !map || !need) {
            free(code), free(map), free(need);
            goto done;
        }
#define EMIT(OP, ...)                                                                   \
    do {                                                                                \
        uint32_t w_[] = {__VA_ARGS__};                                                  \
        if (nw == cap || sizeof(w_) / 4 > 32) { b.fail = 1; break; }                    \
        code[nw].op = (OP), code[nw].n = (uint16_t)(sizeof(w_) / 4);                    \
        memcpy(code[nw].w, w_, sizeof(w_));                                             \
        nw++;                                                                           \
    } while (0)
        uint32_t sel = spv_new_id(v), merge = spv_new_id(v), labels[MAXK];
        for (uint32_t g = 0; g < a.ngroup; g++) labels[a.layer[g]] = spv_new_id(v);
        EMIT(SpvOpLoad, u32, sel, vi_var);
        EMIT(SpvOpSelectionMerge, merge, 0);
        {
            uint32_t w[2 + 2 * MAXK];
            uint32_t n = 0;
            w[n++] = sel;
            w[n++] = labels[0];
            for (uint32_t L = 0; L < a.ngroup; L++) w[n++] = L, w[n++] = labels[L];
            code[nw].op = OP_SWITCH, code[nw].n = (uint16_t)n;
            memcpy(code[nw].w, w, n * 4);
            nw++;
        }
        for (uint32_t g = 0; g < a.ngroup && !b.fail; g++) {
            const emit *e = &a.e[g * 3];
            EMIT(SpvOpLabel, labels[a.layer[g]]);
            /* the slice: every function-local id the stored values reach */
            memset(need, 0, a.bound);
            memset(map, 0, a.bound * sizeof(uint32_t));
            uint32_t stack[4096], sp = 0;
            for (uint32_t s = 0; s < e->nslot; s++)
                if (e->s[s].k.var != a.layer_var && sp < 4096) stack[sp++] = e->s[s].val;
            while (sp && !b.fail) {
                uint32_t id = stack[--sp];
                const spv_inst *in = dget(&a, id);
                if (!in || need[id]) continue;
                uint32_t at = (uint32_t)a.def[id];
                if (at < a.fstart || at >= a.fend) continue; /* a global */
                if (in->op == OP_SELECT && const_bool(&a, in->w[2]) >= 0) {
                    need[id] = 2; /* replaced by its chosen operand */
                    if (sp < 4096) stack[sp++] = look_through(&a, id);
                    continue;
                }
                need[id] = 1;
                for (uint32_t k = 0; k < (uint32_t)in->n - 1; k++)
                    if (operand_is_id(in, k) && k != 0 && !(in->op == OP_EXT_INST && k == 2) && sp < 4096) stack[sp++] = in->w[k];
                if (sp >= 4096) b.fail = 1;
            }
            /* clone in order */
            for (uint32_t i = a.fstart + 1; i < a.fend && !b.fail; i++) {
                const spv_inst *in = &a.m.ins[i];
                uint32_t id = spv_result_id(in);
                if (!id || id >= a.bound || !need[id]) continue;
                if (need[id] == 2) continue;
                if (in->n - 1 > 32) {
                    b.fail = 1;
                    why(r, "an instruction too long to copy");
                    break;
                }
                if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && storage_of_var(&a, in->w[2]) == SpvStorageClassInput) {
                    /* input of vertex 0 -> the VS's Private copy */
                    uint32_t gvar = in->w[2], gt = pointee(&a.m, a.def, a.bound, in->w[0]);
                    int64_t loc = deco(&a.m, gvar, SpvDecorationLocation);
                    const spv_inst *gvi = dget(&a, gvar);
                    const spv_inst *arr = dget(&a, pointee(&a.m, a.def, a.bound, gvi->w[0]));
                    uint32_t elem = arr ? arr->w[1] : 0, first = 4; /* indices after the vertex */
                    const vsout *src = NULL;
                    uint32_t lead[2], nlead = 0;
                    if (loc >= 0) {
                        if (deco(&a.m, gvar, SpvDecorationComponent) > 0) {
                            why(r, "a geometry input with a component");
                            b.fail = 1;
                            break;
                        }
                        for (uint32_t o = 0; o < nvo; o++)
                            if (vo[o].loc == (uint32_t)loc) src = &vo[o];
                        if (!src) {
                            why(r, "the vertex shader does not write location %lld", (long long)loc);
                            b.fail = 1;
                            break;
                        }
                        /* same element shape, or component reads of a wider vector */
                        if (!same_shape(&a.m, a.def, a.bound, elem, v, vdef, vbound, src->type)) {
                            const spv_inst *ge = dget(&a, elem);
                            int ok = ge && ge->op == SpvOpTypeVector && in->n == 6; /* one component index */
                            const spv_inst *ve = NULL;
                            for (uint32_t q = 0; ok && q < v->count; q++)
                                if (spv_result_id(&v->ins[q]) == src->type) ve = &v->ins[q];
                            ok = ok && ve && ve->op == SpvOpTypeVector && ve->w[2] >= ge->w[2] &&
                                 same_shape(&a.m, a.def, a.bound, ge->w[1], v, vdef, vbound, ve->w[1]);
                            if (!ok) {
                                why(r, "location %lld has another type in the vertex shader", (long long)loc);
                                b.fail = 1;
                                break;
                            }
                        }
                    } else {
                        /* gl_in[v].gl_Position: a block member, or a loose arrayed Position input (DXVK's own form, before the
                         * per-vertex fold of the layers beneath) */
                        const spv_inst *st = dget(&a, elem);
                        int loose = deco(&a.m, gvar, SpvDecorationBuiltIn) == SpvBuiltInPosition;
                        int64_t mp = st && st->op == SpvOpTypeStruct ? member_builtin(&a.m, elem, SpvBuiltInPosition) : -1;
                        uint32_t mi = 0;
                        if (!loose && (mp < 0 || in->n < 6 || !const_u32v(&a, in->w[4], &mi) || mi != (uint32_t)mp)) {
                            why(r, "a geometry input that is not a location or Position");
                            b.fail = 1;
                            break;
                        }
                        for (uint32_t o = 0; o < nvo; o++)
                            if (vo[o].loc == UINT32_MAX) src = &vo[o];
                        if (!src) {
                            why(r, "the vertex shader writes no Position");
                            b.fail = 1;
                            break;
                        }
                        first = loose ? 4 : 5;
                        if (src->member != UINT32_MAX) lead[nlead++] = spv_const_u32(v, src->member);
                    }
                    uint32_t nidx = (uint32_t)in->n - 1 - first;
                    if (nidx == 0 && nlead == 0) {
                        map[id] = src->var;
                        continue;
                    }
                    uint32_t vt = imp(&b, gt);
                    uint32_t pt = vt ? spv_type_pointer(v, SpvStorageClassPrivate, vt) : 0;
                    if (!pt) {
                        b.fail = 1;
                        break;
                    }
                    uint32_t w[32], n = 0;
                    w[n++] = pt;
                    w[n++] = map[id] = spv_new_id(v);
                    w[n++] = src->var;
                    for (uint32_t q = 0; q < nlead; q++) w[n++] = lead[q];
                    for (uint32_t q = first; q < (uint32_t)in->n - 1 && n < 32; q++) {
                        uint32_t c;
                        if (!const_u32v(&a, in->w[q], &c)) {
                            b.fail = 1;
                            break;
                        }
                        w[n++] = spv_const_u32(v, c);
                    }
                    code[nw].op = in->op, code[nw].n = (uint16_t)n;
                    memcpy(code[nw].w, w, n * 4);
                    if (++nw == cap) b.fail = 1;
                    continue;
                }
                /* any other instruction: operands mapped */
                uint32_t w[32];
                uint32_t n = (uint32_t)in->n - 1;
                memcpy(w, in->w, n * 4);
                for (uint32_t k = 0; k < n && !b.fail; k++) {
                    if (k == 1 && has_type(in->op)) {
                        w[k] = map[id] = spv_new_id(v);
                        continue;
                    }
                    if (!operand_is_id(in, k)) continue;
                    uint32_t x = in->w[k];
                    if (in->op == OP_EXT_INST && k == 2) {
                        w[k] = imp(&b, x);
                        continue;
                    }
                    if (x < a.bound && need[x] == 2) x = look_through(&a, x);
                    uint32_t at = x < a.bound && a.def[x] >= 0 ? (uint32_t)a.def[x] : 0;
                    if (at > a.fstart && at < a.fend) {
                        if (!map[x]) {
                            why(r, "copy order");
                            b.fail = 1;
                        }
                        w[k] = map[x];
                    } else {
                        w[k] = imp(&b, x);
                    }
                }
                if (b.fail) break;
                code[nw].op = in->op, code[nw].n = (uint16_t)n;
                memcpy(code[nw].w, w, n * 4);
                if (++nw == cap) b.fail = 1;
            }
            /* decorations of the copied results (NoContraction and the like) */
            for (uint32_t i = 0; i < a.m.count && !b.fail; i++) {
                const spv_inst *in = &a.m.ins[i];
                if (in->op != SpvOpDecorate || in->w[0] >= a.bound || !map[in->w[0]] || in->n - 1 > 8) continue;
                uint32_t w[8];
                memcpy(w, in->w, (size_t)(in->n - 1) * 4);
                w[0] = map[in->w[0]];
                spv_insert(v, spv_annotations_end(v), SpvOpDecorate, w, (uint16_t)(in->n - 1));
            }
            /* the stores */
            for (uint32_t s = 0; s < e->nslot && !b.fail; s++) {
                const slot *sl = &e->s[s];
                if (sl->k.var == a.layer_var) continue;
                uint32_t nv = 0;
                for (uint32_t q = 0; q < ngout; q++)
                    if (gout[q] == sl->k.var) nv = vout[q];
                uint32_t val = look_through(&a, sl->val);
                uint32_t at = val < a.bound && a.def[val] >= 0 ? (uint32_t)a.def[val] : 0;
                uint32_t vval = (at > a.fstart && at < a.fend) ? map[val] : imp(&b, val);
                if (!nv || !vval) {
                    b.fail = 1;
                    break;
                }
                uint32_t ptr = nv;
                if (sl->k.n) {
                    uint32_t pt = imp(&b, sl->ptype);
                    if (!pt) {
                        b.fail = 1;
                        break;
                    }
                    uint32_t w[3 + MAXIDX], n = 0;
                    w[n++] = pt;
                    w[n++] = ptr = spv_new_id(v);
                    w[n++] = nv;
                    for (uint32_t q = 0; q < sl->k.n; q++) w[n++] = spv_const_u32(v, sl->k.idx[q]);
                    code[nw].op = SpvOpAccessChain, code[nw].n = (uint16_t)n;
                    memcpy(code[nw].w, w, n * 4);
                    if (++nw == cap) b.fail = 1;
                }
                EMIT(SpvOpStore, ptr, vval);
            }
            EMIT(SpvOpBranch, merge);
        }
        EMIT(SpvOpLabel, merge);
        if (b.fail || v->err) {
            free(code), free(map), free(need);
            goto done;
        }
        /* the entry function's OpReturn */
        int f = -1, ret = -1;
        for (uint32_t i = 0; i < v->count; i++) {
            if (v->ins[i].op == SpvOpFunction && v->ins[i].w[1] == ep_func) f = (int)i;
            if (f >= 0 && v->ins[i].op == SpvOpFunctionEnd) break;
            if (f >= 0 && v->ins[i].op == SpvOpReturn) {
                if (ret >= 0) {
                    why(r, "the vertex shader returns twice");
                    break;
                }
                ret = (int)i;
            }
        }
        if (ret < 0 || r->why[0]) {
            why(r, "no single OpReturn in the vertex shader");
            free(code), free(map), free(need);
            goto done;
        }
        for (uint32_t q = 0; q < nw; q++) spv_insert(v, (uint32_t)ret + q, code[q].op, code[q].w, code[q].n);
        free(code), free(map), free(need);
#undef EMIT
    }
    if (b.fail || v->err) goto done;
    size_t n = spv_write(v, &out);
    if (!n) out = NULL;
    *out_size = n;
done:
    if (!out) why(r, "the vertex shader could not be built");
    free(b.vdef);
    free(b.imp);
    spv_free(&b.v);
done_gs:
    gsa_free(&a);
    if (out) r->why[0] = 0;
    return out;
}

/* 0 none, 1 reads Layer, -1 reads ViewIndex (or unreadable / not a fragment shader) */
static int fs_layer_kind(const spv_mod *m)
{
    if (spv_execution_model(m) != SpvExecutionModelFragment) return -1;
    int layer = 0;
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if ((in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn) ||
            (in->op == SpvOpMemberDecorate && in->n >= 5 && in->w[2] == SpvDecorationBuiltIn)) {
            uint32_t b = in->op == SpvOpDecorate ? in->w[2] : in->w[3];
            if (b == BI_VIEW_INDEX) return -1;
            if (b == BI_LAYER) layer = in->op == SpvOpDecorate ? 1 : -1; /* a Layer inside a block: not handled */
        }
    }
    return layer;
}

int vkb_cubefold_fs_ok(const uint32_t *fs, size_t size)
{
    spv_mod m;
    if (spv_parse(&m, fs, size) != 0) return 0;
    int k = fs_layer_kind(&m);
    spv_free(&m);
    return k == 0;
}

uint32_t *vkb_cubefold_fs_layer(const uint32_t *fs, size_t size, size_t *out_size)
{
    spv_mod m;
    *out_size = 0;
    if (spv_parse(&m, fs, size) != 0) return NULL;
    uint32_t *out = NULL;
    if (fs_layer_kind(&m) == 1) {
        int ok = 1;
        for (uint32_t i = 0; i < m.count && ok; i++) {
            spv_inst *in = &m.ins[i];
            if (in->op != SpvOpDecorate || in->n < 4 || in->w[1] != SpvDecorationBuiltIn || in->w[2] != BI_LAYER) continue;
            /* an Input variable of a 32-bit integer scalar: Layer and ViewIndex are both that */
            int d = spv_find_def(&m, in->w[0]);
            int pdef = d >= 0 && m.ins[d].op == SpvOpVariable && m.ins[d].w[2] == SpvStorageClassInput ? spv_find_def(&m, m.ins[d].w[0]) : -1;
            int t = pdef >= 0 ? spv_find_def(&m, m.ins[pdef].w[2]) : -1;
            ok = t >= 0 && m.ins[t].op == SpvOpTypeInt && m.ins[t].w[1] == 32;
            if (ok) in->w[2] = BI_VIEW_INDEX; /* the folded draw's view is the face the geometry shader wrote to Layer */
        }
        if (ok) {
            spv_add_capability(&m, CAP_MULTIVIEW);
            if (spv_version(&m) < 0x00010300) {
                static const char ext[] = "SPV_KHR_multiview";
                uint32_t ew[8] = {0};
                memcpy(ew, ext, sizeof(ext));
                int at = spv_find_op(&m, SpvOpExtInstImport, 0);
                if (at < 0) at = spv_find_op(&m, SpvOpMemoryModel, 0);
                if (at >= 0) spv_insert(&m, (uint32_t)at, SpvOpExtension, ew, (uint16_t)((sizeof(ext) + 4) / 4));
            }
            if (!m.err) {
                size_t n = spv_write(&m, &out);
                if (!n) out = NULL;
                *out_size = n;
            }
        }
    }
    spv_free(&m);
    return out;
}

int vkb_cubefold_is_gs(const uint32_t *code, size_t size)
{
    /* the first OpEntryPoint's execution model, read without parsing the module */
    if (size < 24 || code[0] != 0x07230203u) return 0;
    size_t words = size / 4;
    for (size_t pos = 5; pos < words;) {
        uint32_t n = code[pos] >> 16, op = code[pos] & 0xffff;
        if (!n || pos + n > words) return 0;
        if (op == SpvOpEntryPoint && n > 1) return code[pos + 1] == SpvExecutionModelGeometry;
        if (op == SpvOpFunction) return 0;
        pos += n;
    }
    return 0;
}
