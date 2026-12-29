/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * Workgroup memory zeroed by the shader itself instead of through initializers. DXVK gives a
 * compute shader's shared memory a zero initializer (VK_KHR_zero_initialize_workgroup_memory, so
 * D3D's "groupshared starts at zero" holds), and Arm's driver turns that into something very slow:
 * Dark Souls III's tiled-lighting shader (32x32 threads, three 1024-element arrays) spent 6.2 ms of
 * a frame on the G720 with it, 0.24 ms zeroing them by hand. Here each such variable loses its
 * initializer and every compute entry point starts by zeroing it across the workgroup, then one
 * workgroup barrier.
 *
 * What is zeroed is cut into targets: an array (nested arrays flattened, up to 4 levels) is a target
 * of its own, a struct holding arrays is split into its members, anything else is a single value.
 *   - an array whose rounds (elements / invocations) are known and at most WG_UNROLL: element
 *     i, i + size, ... unrolled, the last round guarded;
 *   - any other array (many rounds, a workgroup size or a length from specialization constants):
 *     a loop over the elements from the invocation's index in steps of the workgroup size, the
 *     size computed in the shader where the module does not fix it;
 *   - a single value: invocation 0 (all singles share one guarded block);
 *   - an initializer that is not the same value everywhere (Vulkan allows only OpConstantNull, but
 *     a module can carry another), or an array of 2^32 elements or more: invocation 0 stores the
 *     whole initializer.
 * Several compute entry points each get their own start (own size, own LocalInvocationIndex).
 * Left as they are: a module with an entry point that is not compute (mesh/task share workgroup
 * memory), two entry points sharing a function, no workgroup size anywhere, and more than
 * WG_MAX_TARGETS targets.
 */
#include "spirv_wginit.h"
#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

#define WG_UNROLL 64
#define WG_MAX_TARGETS 256
#define WG_MAX_ENTRIES 64
#define WG_DEPTH 4 /* struct levels split */
#define WG_DIMS 4  /* array levels flattened */

enum {
    OP_CONSTANT_NULL = 46, OP_CONTROL_BARRIER = 224, OP_PHI = 245, OP_IEQUAL = 170, OP_ULESS_THAN = 176,
    OP_SPEC_CONSTANT_COMPOSITE = 51, OP_CONSTANT_COMPOSITE = 44, OP_BITCAST = 124, OP_IMUL = 132, OP_UMOD = 137,
    OP_LOOP_MERGE = 246,
    STORAGE_WORKGROUP = 4, EXEC_LOCAL_SIZE = 17, EXEC_LOCAL_SIZE_ID = 38, BUILTIN_LOCAL_INVOCATION_INDEX = 29,
    BUILTIN_WORKGROUP_SIZE = 25, CAP_VULKAN_MEMORY_MODEL = 5345, SCOPE_WORKGROUP = 2,
    MEM_NON_PRIVATE_POINTER = 0x20,
};

typedef struct {
    uint32_t var, leaf, value; /* the variable; the type each store writes; its value (0: the zero of leaf) */
    uint32_t chain[WG_DEPTH];  /* struct member indices from the variable down */
    unsigned nchain;
    uint32_t dim[WG_DIMS];     /* array lengths, outermost first (ids) */
    int64_t dimc[WG_DIMS];     /* ... as numbers, -1 where not a plain constant */
    unsigned ndims;
    int64_t total;             /* elements in all, -1 if some length is not constant */
    int whole;                 /* invocation 0 stores `value` (the initializer) to the whole variable */
    /* made per entry point */
    uint32_t chain_id[WG_DEPTH], ptr, dimv[WG_DIMS], total_id, tail_c, full, rem;
    int unroll;
} wg_target;

typedef struct {
    spv_mod *m;
    uint32_t at;
} wg_emit;

static void emit(wg_emit *e, uint16_t op, const uint32_t *ops, uint16_t n)
{
    spv_insert(e->m, e->at++, op, ops, n);
}
#define EMIT(e, op, ...)                                       \
    do {                                                       \
        uint32_t o_[] = {__VA_ARGS__};                         \
        emit(e, op, o_, (uint16_t)(sizeof(o_) / sizeof(o_[0]))); \
    } while (0)

/* The value of a 32-bit OpConstant, or -1 */
static int64_t const_value(const spv_mod *m, uint32_t id)
{
    int d = spv_find_def(m, id);
    if (d < 0 || m->ins[d].op != SpvOpConstant || m->ins[d].n != 4) return -1;
    return m->ins[d].w[2];
}

static uint32_t null_of(spv_mod *m, uint32_t type)
{
    uint32_t end = spv_types_end(m);
    for (uint32_t i = 0; i < end; i++)
        if (m->ins[i].op == OP_CONSTANT_NULL && m->ins[i].w[0] == type) return m->ins[i].w[1];
    uint32_t id = spv_new_id(m), ops[2] = {type, id};
    spv_insert(m, spv_types_end(m), OP_CONSTANT_NULL, ops, 2);
    return id;
}

static int has_zero_byte(uint32_t w)
{
    return !(w & 0xffu) || !(w & 0xff00u) || !(w & 0xff0000u) || !(w & 0xff000000u);
}

/* Adds an interface variable to one entry point (once) */
static void entry_add_iface(spv_mod *m, uint32_t fn, uint32_t id)
{
    for (uint32_t i = 0; i < m->count; i++) {
        spv_inst *in = &m->ins[i];
        if (in->op != SpvOpEntryPoint || in->w[1] != fn) continue;
        uint32_t cnt = in->n - 1u, s = 2;
        while (s < cnt && !has_zero_byte(in->w[s])) s++;
        for (uint32_t k = s + 1; k < cnt; k++)
            if (in->w[k] == id) return;
        uint32_t *nw = realloc(in->w, ((size_t)cnt + 1) * 4);
        if (!nw) {
            m->err = 1;
            return;
        }
        nw[cnt] = id;
        in->w = nw;
        in->n++;
        return;
    }
}

/* A LocalInvocationIndex input of 32 bits, made if missing, and listed on the entry point;
 * *ptype is its integer type (a module may declare it signed) */
static uint32_t local_index_var(spv_mod *m, uint32_t fn, uint32_t *ptype)
{
    uint32_t var = 0;
    for (uint32_t i = 0; i < m->count && !var; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op != SpvOpDecorate || in->n < 4 || in->w[1] != SpvDecorationBuiltIn || in->w[2] != BUILTIN_LOCAL_INVOCATION_INDEX) continue;
        int d = spv_find_def(m, in->w[0]);
        if (d < 0 || m->ins[d].op != SpvOpVariable || m->ins[d].w[2] != SpvStorageClassInput) continue;
        int p = spv_find_def(m, m->ins[d].w[0]);
        if (p < 0 || m->ins[p].op != SpvOpTypePointer) continue;
        int t = spv_find_def(m, m->ins[p].w[2]);
        if (t < 0 || m->ins[t].op != SpvOpTypeInt || m->ins[t].w[1] != 32) continue;
        var = in->w[0];
        *ptype = m->ins[p].w[2];
    }
    if (!var) {
        *ptype = spv_type_int(m, 32, 0);
        uint32_t ptr = spv_type_pointer(m, SpvStorageClassInput, *ptype);
        var = spv_new_id(m);
        uint32_t vops[3] = {ptr, var, SpvStorageClassInput};
        spv_insert(m, spv_types_end(m), SpvOpVariable, vops, 3);
        uint32_t dops[3] = {var, SpvDecorationBuiltIn, BUILTIN_LOCAL_INVOCATION_INDEX};
        spv_insert(m, spv_annotations_end(m), SpvOpDecorate, dops, 3);
    }
    entry_add_iface(m, fn, var);
    return var;
}

/* ---- what is zeroed: targets ---- */

static int contains_array(const spv_mod *m, uint32_t type, int depth)
{
    int d = spv_find_def(m, type);
    if (d < 0 || depth > 8) return 0;
    if (m->ins[d].op == SpvOpTypeArray) return 1;
    if (m->ins[d].op == SpvOpTypeStruct)
        for (uint32_t k = 1; k + 1 < m->ins[d].n; k++)
            if (contains_array(m, m->ins[d].w[k], depth + 1)) return 1;
    return 0;
}

/* One level down an initializer: *cur (0: a null) becomes the value of struct member k or of the
 * array's elements (which must all be the same). 0 if the initializer does not say */
static int step(const spv_mod *m, uint32_t *cur, int array, unsigned k)
{
    if (!*cur) return 1;
    int d = spv_find_def(m, *cur);
    if (d < 0 || (m->ins[d].op != OP_CONSTANT_COMPOSITE && m->ins[d].op != OP_SPEC_CONSTANT_COMPOSITE)) return 0;
    const spv_inst *in = &m->ins[d];
    uint32_t cnt = in->n - 3u;
    if (!cnt) return 0;
    if (array) {
        for (uint32_t i = 1; i < cnt; i++)
            if (in->w[2 + i] != in->w[2]) return 0;
        k = 0;
    } else if (k >= cnt)
        return 0;
    uint32_t v = in->w[2 + k];
    int vd = spv_find_def(m, v);
    *cur = vd >= 0 && m->ins[vd].op == OP_CONSTANT_NULL ? 0 : v;
    return 1;
}

/* The targets of one variable (or part of it); 0: cannot be cut that way */
static int add_targets(spv_mod *m, wg_target *T, unsigned *nt, uint32_t var, uint32_t type, uint32_t *chain, unsigned nchain, uint32_t cur)
{
    if (*nt >= WG_MAX_TARGETS) return 0;
    int d = spv_find_def(m, type);
    if (d < 0) return 0;
    if (m->ins[d].op == SpvOpTypeStruct && nchain < WG_DEPTH && contains_array(m, type, 0)) {
        for (uint32_t k = 0; k + 2 < m->ins[d].n; k++) {
            uint32_t sub = cur;
            if (!step(m, &sub, 0, k)) return 0;
            chain[nchain] = k;
            if (!add_targets(m, T, nt, var, m->ins[d].w[1 + k], chain, nchain + 1, sub)) return 0;
        }
        return 1;
    }
    wg_target *t = &T[(*nt)++];
    memset(t, 0, sizeof(*t));
    t->var = var;
    t->nchain = nchain;
    memcpy(t->chain, chain, nchain * sizeof(*chain));
    t->total = 1;
    while (d >= 0 && m->ins[d].op == SpvOpTypeArray && t->ndims < WG_DIMS) {
        uint32_t n = t->ndims++;
        t->dim[n] = m->ins[d].w[2];
        t->dimc[n] = const_value(m, t->dim[n]);
        if (!step(m, &cur, 1, 0)) return 0;
        if (t->total >= 0) {
            t->total = t->dimc[n] < 0 ? -1 : t->total * t->dimc[n];
            if (t->total > 0xffffffffll) return 0;
        }
        type = m->ins[d].w[1];
        d = spv_find_def(m, type);
    }
    t->leaf = type;
    t->value = cur;
    return 1;
}

/* The workgroup size of an entry point: *known its product when plain constants, else -1; ids the
 * three sizes (0 when only the literal LocalSize says); 0 when nothing says */
static int entry_size(const spv_mod *m, uint32_t fn, int64_t *known, uint32_t ids[3])
{
    int64_t lit = -1;
    int have = 0;
    *known = -1;
    ids[0] = ids[1] = ids[2] = 0;
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn && in->w[2] == BUILTIN_WORKGROUP_SIZE) {
            int d = spv_find_def(m, in->w[0]);
            if (d >= 0 && m->ins[d].n == 6 && (m->ins[d].op == OP_CONSTANT_COMPOSITE || m->ins[d].op == OP_SPEC_CONSTANT_COMPOSITE)) {
                ids[0] = m->ins[d].w[2], ids[1] = m->ins[d].w[3], ids[2] = m->ins[d].w[4];
                have = 2; /* takes precedence over the execution modes */
            }
        }
    }
    for (uint32_t i = 0; i < m->count && have < 2; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpExecutionModeId && in->n >= 6 && in->w[0] == fn && in->w[1] == EXEC_LOCAL_SIZE_ID)
            ids[0] = in->w[2], ids[1] = in->w[3], ids[2] = in->w[4], have = 1;
        if (in->op == SpvOpExecutionMode && in->n >= 6 && in->w[0] == fn && in->w[1] == EXEC_LOCAL_SIZE)
            lit = (int64_t)in->w[2] * in->w[3] * in->w[4];
    }
    if (have) {
        int64_t x = const_value(m, ids[0]), y = const_value(m, ids[1]), z = const_value(m, ids[2]);
        if (x > 0 && y > 0 && z > 0) *known = x * y * z;
        return 1;
    }
    if (lit > 0) {
        *known = lit;
        return 1;
    }
    return 0;
}

/* id as a 32-bit unsigned (a bitcast emitted when its type is another integer type) */
static uint32_t as_u32(wg_emit *e, uint32_t id, uint32_t u32)
{
    int d = spv_find_def(e->m, id);
    if (d < 0 || e->m->ins[d].op == SpvOpLabel || e->m->ins[d].w[0] == u32) return id;
    uint32_t r = spv_new_id(e->m);
    EMIT(e, OP_BITCAST, u32, r, id);
    return r;
}

static void store(wg_emit *e, uint32_t ptr, uint32_t value, int vmm)
{
    if (vmm) EMIT(e, SpvOpStore, ptr, value, MEM_NON_PRIVATE_POINTER);
    else EMIT(e, SpvOpStore, ptr, value);
}

/* One element of an array target by its flat index (0: none), as the target's own struct path and
 * array indices; dimu the lengths as 32-bit values */
static void leaf_store(wg_emit *e, const wg_target *t, uint32_t flat, const uint32_t *dimu, uint32_t u32, int vmm)
{
    uint32_t idx[WG_DEPTH + WG_DIMS], n = 0;
    for (unsigned c = 0; c < t->nchain; c++) idx[n++] = t->chain_id[c];
    if (t->ndims) {
        uint32_t f = flat, ix[WG_DIMS];
        for (int d = (int)t->ndims - 1; d >= 1; d--) {
            uint32_t q = spv_new_id(e->m), r = spv_new_id(e->m);
            EMIT(e, OP_UMOD, u32, r, f, dimu[d]);
            EMIT(e, SpvOpUDiv, u32, q, f, dimu[d]);
            ix[d] = r;
            f = q;
        }
        ix[0] = f;
        for (unsigned d = 0; d < t->ndims; d++) idx[n++] = ix[d];
    }
    uint32_t ptr = t->var;
    if (n) {
        uint32_t ops[3 + WG_DEPTH + WG_DIMS];
        ptr = spv_new_id(e->m);
        ops[0] = t->ptr, ops[1] = ptr, ops[2] = t->var;
        memcpy(ops + 3, idx, n * sizeof(*idx));
        emit(e, SpvOpAccessChain, ops, (uint16_t)(3 + n));
    }
    store(e, ptr, t->value, vmm);
}

/* One compute entry point's start. 1 done, -1 cannot (*why) */
static int entry_start(spv_mod *m, uint32_t fn, wg_target *T, unsigned nt, int vmm, vkb_wginit_stats *st, const char **why)
{
    int64_t wgk;
    uint32_t sz[3];
    if (!entry_size(m, fn, &wgk, sz)) {
        *why = "no workgroup size";
        return -1;
    }
    uint32_t u32 = spv_type_int(m, 32, 0), boolean = spv_type_bool(m);
    uint32_t lid_type;
    uint32_t lidv = local_index_var(m, fn, &lid_type);
    uint32_t c_scope = spv_const_u32(m, SCOPE_WORKGROUP), c_zero = spv_const_u32(m, 0);
    uint32_t c_sem = spv_const_u32(m, vmm ? 0x6108u : 0x108u); /* AcquireRelease | WorkgroupMemory (| MakeAvailable | MakeVisible) */
    uint32_t c_wg = wgk > 0 ? spv_const_u32(m, (uint32_t)wgk) : 0;
    uint32_t koff[WG_UNROLL + 1] = {0};
    unsigned narrays = 0, nsingles = 0, nwhole = 0;
    /* constants, types and nulls, made before any code is placed (they go in front of the code) */
    for (unsigned k = 0; k < nt; k++) {
        wg_target *t = &T[k];
        t->unroll = 0;
        t->full = t->rem = t->tail_c = t->total_id = 0;
        if (t->whole) {
            nwhole++;
            continue;
        }
        if (!t->value) t->value = null_of(m, t->leaf);
        for (unsigned c = 0; c < t->nchain; c++) t->chain_id[c] = spv_const_u32(m, t->chain[c]);
        if (t->nchain || t->ndims) t->ptr = spv_type_pointer(m, STORAGE_WORKGROUP, t->leaf);
        if (!t->ndims) {
            nsingles++;
            continue;
        }
        if (t->total == 0) continue;
        narrays++;
        for (unsigned d = 0; d < t->ndims; d++) t->dimv[d] = t->dimc[d] >= 0 ? spv_const_u32(m, (uint32_t)t->dimc[d]) : t->dim[d];
        if (wgk > 0 && t->total > 0) {
            int64_t rounds = (t->total + wgk - 1) / wgk;
            t->unroll = rounds <= WG_UNROLL;
            t->full = (uint32_t)(t->total / wgk);
            t->rem = (uint32_t)(t->total % wgk);
            if (t->unroll) {
                for (uint32_t j = 1; j <= t->full; j++)
                    if (!koff[j]) koff[j] = spv_const_u32(m, j * (uint32_t)wgk);
                if (t->rem) t->tail_c = spv_const_u32(m, t->rem);
            }
        }
        if (!t->unroll && t->total > 0) t->total_id = spv_const_u32(m, (uint32_t)t->total);
    }
    if (m->err) {
        *why = "out of memory";
        return -1;
    }
    /* the entry function's first block: after its OpLabel and OpVariables */
    int f = -1;
    for (uint32_t i = 0; i < m->count; i++)
        if (m->ins[i].op == SpvOpFunction && m->ins[i].w[1] == fn) f = (int)i;
    if (f < 0) {
        *why = "no entry function";
        return -1;
    }
    uint32_t at = (uint32_t)f + 1;
    while (at < m->count && m->ins[at].op == SpvOpFunctionParameter) at++;
    if (at >= m->count || m->ins[at].op != SpvOpLabel) {
        *why = "no first block";
        return -1;
    }
    uint32_t first_label = m->ins[at].w[0];
    at++;
    while (at < m->count && (m->ins[at].op == SpvOpVariable || m->ins[at].op == SpvOpLine || m->ins[at].op == SpvOpNoLine)) at++;
    wg_emit E = {m, at}, *e = &E;
    uint32_t lid = spv_new_id(m);
    EMIT(e, SpvOpLoad, lid_type, lid, lidv);
    lid = as_u32(e, lid, u32);
    uint32_t wgv = c_wg;
    if (!wgv && narrays) { /* the size from the module's constants, multiplied in the shader */
        uint32_t x = as_u32(e, sz[0], u32), y = as_u32(e, sz[1], u32), z = as_u32(e, sz[2], u32);
        uint32_t xy = spv_new_id(m);
        wgv = spv_new_id(m);
        EMIT(e, OP_IMUL, u32, xy, x, y);
        EMIT(e, OP_IMUL, u32, wgv, xy, z);
    }
    uint32_t last_label = first_label;
    for (unsigned k = 0; k < nt; k++) {
        wg_target *t = &T[k];
        if (t->whole || !t->ndims || t->total == 0) continue;
        uint32_t dimu[WG_DIMS];
        for (unsigned d = 0; d < t->ndims; d++) dimu[d] = t->dimc[d] >= 0 ? t->dimv[d] : as_u32(e, t->dim[d], u32);
        if (t->unroll) {
            for (uint32_t j = 0; j < t->full; j++) {
                uint32_t idx = lid;
                if (j) {
                    idx = spv_new_id(m);
                    EMIT(e, SpvOpIAdd, u32, idx, lid, koff[j]);
                }
                leaf_store(e, t, idx, dimu, u32, vmm);
                st->stores++;
            }
            if (t->rem) { /* the last, partial round: only the invocations below the remainder */
                uint32_t c = spv_new_id(m), th = spv_new_id(m), mg = spv_new_id(m);
                EMIT(e, OP_ULESS_THAN, boolean, c, lid, t->tail_c);
                EMIT(e, SpvOpSelectionMerge, mg, 0);
                EMIT(e, SpvOpBranchConditional, c, th, mg);
                EMIT(e, SpvOpLabel, th);
                uint32_t idx = lid;
                if (t->full) {
                    idx = spv_new_id(m);
                    EMIT(e, SpvOpIAdd, u32, idx, lid, koff[t->full]);
                }
                leaf_store(e, t, idx, dimu, u32, vmm);
                EMIT(e, SpvOpBranch, mg);
                EMIT(e, SpvOpLabel, mg);
                last_label = mg;
                st->stores++;
            }
        } else { /* for (i = lid; i < total; i += size) */
            uint32_t total = t->total_id;
            if (!total) {
                total = dimu[0];
                for (unsigned d = 1; d < t->ndims; d++) {
                    uint32_t p = spv_new_id(m);
                    EMIT(e, OP_IMUL, u32, p, total, dimu[d]);
                    total = p;
                }
            }
            uint32_t head = spv_new_id(m), body = spv_new_id(m), cont = spv_new_id(m), mg = spv_new_id(m);
            uint32_t i = spv_new_id(m), next = spv_new_id(m), c = spv_new_id(m);
            EMIT(e, SpvOpBranch, head);
            EMIT(e, SpvOpLabel, head);
            EMIT(e, OP_PHI, u32, i, lid, last_label, next, cont);
            EMIT(e, OP_ULESS_THAN, boolean, c, i, total);
            EMIT(e, OP_LOOP_MERGE, mg, cont, 0);
            EMIT(e, SpvOpBranchConditional, c, body, mg);
            EMIT(e, SpvOpLabel, body);
            leaf_store(e, t, i, dimu, u32, vmm);
            EMIT(e, SpvOpBranch, cont);
            EMIT(e, SpvOpLabel, cont);
            EMIT(e, SpvOpIAdd, u32, next, i, wgv);
            EMIT(e, SpvOpBranch, head);
            EMIT(e, SpvOpLabel, mg);
            last_label = mg;
            st->stores++;
            st->loops++;
        }
        st->arrays++;
    }
    if (nsingles || nwhole) { /* the rest by invocation 0 */
        uint32_t c = spv_new_id(m), th = spv_new_id(m), mg = spv_new_id(m);
        EMIT(e, OP_IEQUAL, boolean, c, lid, c_zero);
        EMIT(e, SpvOpSelectionMerge, mg, 0);
        EMIT(e, SpvOpBranchConditional, c, th, mg);
        EMIT(e, SpvOpLabel, th);
        for (unsigned k = 0; k < nt; k++) {
            wg_target *t = &T[k];
            if (t->ndims && !t->whole) continue;
            if (t->whole) store(e, t->var, t->value, vmm), st->wholes++;
            else leaf_store(e, t, 0, NULL, u32, vmm), st->singles++;
            st->stores++;
        }
        EMIT(e, SpvOpBranch, mg);
        EMIT(e, SpvOpLabel, mg);
        last_label = mg;
    }
    EMIT(e, OP_CONTROL_BARRIER, c_scope, c_scope, c_sem);
    /* the original first block now ends in the last merge block: phis that named it name that one */
    if (last_label != first_label)
        for (uint32_t i = e->at; i < m->count; i++) {
            spv_inst *in = &m->ins[i];
            if (in->op != OP_PHI) continue;
            for (uint32_t a = 3; a + 1 < in->n; a += 2)
                if (in->w[a] == first_label) in->w[a] = last_label;
        }
    st->entries++;
    return m->err ? -1 : 1;
}

int vkb_spv_wg_init(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, vkb_wginit_stats *st, const char **why)
{
    memset(st, 0, sizeof(*st));
    *why = NULL;
    spv_mod m;
    if (spv_parse(&m, code, size) < 0) {
        *why = "not SPIR-V";
        return -1;
    }
    int r = 0;
    wg_target *T = calloc(WG_MAX_TARGETS, sizeof(*T));
    uint32_t vars[WG_MAX_TARGETS], var_ids[WG_MAX_TARGETS]; /* instruction indices (until code is inserted), ids */
    unsigned nv = 0, nt = 0;
    if (!T) {
        spv_free(&m);
        *why = "out of memory";
        return -1;
    }
    for (uint32_t i = 0; i < spv_types_end(&m); i++) {
        spv_inst *in = &m.ins[i];
        if (in->op == SpvOpVariable && in->n == 5 && in->w[2] == STORAGE_WORKGROUP) {
            if (nv == WG_MAX_TARGETS) {
                *why = "too many initialized workgroup variables";
                r = -1;
                goto done;
            }
            vars[nv++] = i;
        }
    }
    if (!nv) goto done;
    /* compute entry points only, each with a function of its own */
    uint32_t fns[WG_MAX_ENTRIES];
    unsigned nf = 0;
    for (uint32_t i = 0; i < m.count; i++) {
        if (m.ins[i].op != SpvOpEntryPoint) continue;
        if (m.ins[i].w[0] != SpvExecutionModelGLCompute) {
            *why = "an entry point that is not compute";
            r = -1;
            goto done;
        }
        for (unsigned k = 0; k < nf; k++)
            if (fns[k] == m.ins[i].w[1]) {
                *why = "entry points sharing a function";
                r = -1;
                goto done;
            }
        if (nf == WG_MAX_ENTRIES) {
            *why = "too many entry points";
            r = -1;
            goto done;
        }
        fns[nf++] = m.ins[i].w[1];
    }
    if (!nf) {
        *why = "no entry point";
        r = -1;
        goto done;
    }
    /* the variables cut into targets: the initializer's value is kept for those that carry one */
    for (unsigned k = 0; k < nv; k++) {
        const spv_inst *vi = &m.ins[vars[k]];
        uint32_t var = vi->w[1], init = vi->w[3], chain[WG_DEPTH];
        var_ids[k] = var;
        int p = spv_find_def(&m, vi->w[0]);
        if (p < 0 || m.ins[p].op != SpvOpTypePointer) {
            *why = "a variable of an unknown type";
            r = -1;
            goto done;
        }
        uint32_t type = m.ins[p].w[2];
        int id = spv_find_def(&m, init);
        unsigned start = nt;
        if (!add_targets(&m, T, &nt, var, type, chain, 0, id >= 0 && m.ins[id].op == OP_CONSTANT_NULL ? 0 : init)) {
            nt = start;
            if (nt >= WG_MAX_TARGETS) {
                *why = "too many workgroup memory targets";
                r = -1;
                goto done;
            }
            memset(&T[nt], 0, sizeof(T[nt]));
            T[nt].var = var, T[nt].leaf = type, T[nt].value = init, T[nt].whole = 1;
            nt++;
        }
    }
    int vmm = spv_has_capability(&m, CAP_VULKAN_MEMORY_MODEL);
    for (unsigned k = 0; k < nv; k++) m.ins[vars[k]].n--; /* the initializers go */
    for (unsigned k = 0; k < nf; k++) {
        /* 1.4 and later list every global variable an entry point uses in its interface */
        if (spv_version(&m) >= 0x10400)
            for (unsigned v = 0; v < nv; v++) entry_add_iface(&m, fns[k], var_ids[v]);
        if (entry_start(&m, fns[k], T, nt, vmm, st, why) < 0) {
            r = -1;
            goto done;
        }
    }
    st->vars = nv;
    if (m.err) {
        *why = "out of memory";
        r = -1;
        goto done;
    }
    *out_size = spv_write(&m, out);
    r = *out_size ? 1 : -1;
    if (r < 0) *why = "could not write the module";
done:
    free(T);
    spv_free(&m);
    return r;
}
