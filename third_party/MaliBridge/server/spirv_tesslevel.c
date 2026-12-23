/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * tesslevel (spirv_tesslevel.h): a TCS's read-back of its tess level outputs reads a private copy.
 */
#include "spirv_tesslevel.h"

#include "spirv_edit.h"

#include <stdlib.h>
#include <string.h>

enum { BI_TESS_LEVEL_OUTER = 11, BI_TESS_LEVEL_INNER = 12 };
enum { OP_MEMBER_DECORATE = 72, OP_FUNCTION_CALL = 57, OP_COPY_MEMORY = 63, OP_COPY_MEMORY_SIZED = 64, OP_PTR_ACCESS_CHAIN = 67,
       OP_IN_BOUNDS_PTR_ACCESS_CHAIN = 70, OP_COPY_OBJECT = 83, OP_CONVERT_PTR_TO_U = 117, OP_BITCAST = 124, OP_SELECT = 169,
       OP_ATOMIC_FIRST = 227, OP_ATOMIC_LAST = 242, OP_PHI = 245, OP_RETURN_VALUE = 254, OP_PTR_EQUAL = 401, OP_PTR_DIFF = 403 };

/* an instruction that could take a pointer to a tess level other than as a chain's base / a load's or store's pointer */
static int pointer_user(uint16_t op)
{
    return op == OP_FUNCTION_CALL || op == OP_COPY_MEMORY || op == OP_COPY_MEMORY_SIZED || op == OP_PTR_ACCESS_CHAIN ||
           op == OP_IN_BOUNDS_PTR_ACCESS_CHAIN || op == OP_COPY_OBJECT || op == OP_CONVERT_PTR_TO_U || op == OP_BITCAST ||
           op == OP_SELECT || (op >= OP_ATOMIC_FIRST && op <= OP_ATOMIC_LAST) || op == OP_PHI || op == OP_RETURN_VALUE ||
           (op >= OP_PTR_EQUAL && op <= OP_PTR_DIFF);
}

typedef struct {
    spv_mod m;
    uint32_t bound;
    uint8_t *role;   /* 1: a tess level output variable, 2: an access chain into one */
    unsigned loads;
    const char *why;
} tl_scan;

static int id_ok(const tl_scan *s, uint32_t id) { return id && id < s->bound; }

/* The module's tess level variables and the chains into them; 1 when some are loaded, 0 none, -1 not possible */
static int scan(tl_scan *s)
{
    spv_mod *m = &s->m;
    if (spv_execution_model(m) != SpvExecutionModelTessellationControl) return 0;
    s->bound = m->header[3];
    s->role = calloc(s->bound ? s->bound : 1, 1);
    if (!s->role) return s->why = "out of memory", -1;
    int have = 0;
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == OP_MEMBER_DECORATE && in->n >= 5 && in->w[2] == SpvDecorationBuiltIn &&
            (in->w[3] == BI_TESS_LEVEL_OUTER || in->w[3] == BI_TESS_LEVEL_INNER))
            return s->why = "a tess level in a block", -1;
        if (in->op != SpvOpDecorate || in->n < 4 || in->w[1] != SpvDecorationBuiltIn) continue;
        if (in->w[2] != BI_TESS_LEVEL_OUTER && in->w[2] != BI_TESS_LEVEL_INNER) continue;
        int d = spv_find_def(m, in->w[0]);
        if (d < 0 || m->ins[d].op != SpvOpVariable || m->ins[d].n < 4 || m->ins[d].w[2] != SpvStorageClassOutput)
            return s->why = "a tess level that is not an output variable", -1;
        if (!id_ok(s, in->w[0])) return s->why = "an id past the bound", -1;
        s->role[in->w[0]] = 1;
        have = 1;
    }
    if (!have) return 0;
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 4 && id_ok(s, in->w[2]) && s->role[in->w[2]]) {
            if (!id_ok(s, in->w[1])) return s->why = "an id past the bound", -1;
            s->role[in->w[1]] = 2;
            continue;
        }
        if (in->op == SpvOpLoad && in->n >= 4 && id_ok(s, in->w[2]) && s->role[in->w[2]]) {
            s->loads++;
            continue;
        }
        if (in->op == SpvOpStore && in->n >= 3) {
            if (id_ok(s, in->w[1]) && s->role[in->w[1]]) return s->why = "a pointer to a tess level stored", -1;
            continue;
        }
        if (!pointer_user(in->op)) continue;
        for (uint16_t k = 0; k + 1 < in->n; k++)
            if (id_ok(s, in->w[k]) && s->role[in->w[k]]) return s->why = "a pointer to a tess level used other than by a load or store", -1;
    }
    return s->loads ? 1 : 0;
}

int vkb_spv_tesslevel_reads(const uint32_t *code, size_t size)
{
    tl_scan s;
    memset(&s, 0, sizeof(s));
    if (spv_parse(&s.m, code, size) < 0) {
        spv_free(&s.m);
        return 0;
    }
    int r = scan(&s);
    free(s.role);
    spv_free(&s.m);
    return r == 1;
}

/* the pointee of a pointer type, 0 when the id is not one */
static uint32_t pointee(const spv_mod *m, uint32_t ptr_type)
{
    int d = spv_find_def(m, ptr_type);
    return d >= 0 && m->ins[d].op == SpvOpTypePointer && m->ins[d].n >= 4 ? m->ins[d].w[2] : 0;
}

int vkb_spv_tesslevel(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *loads, const char **why)
{
    *out = NULL;
    *out_size = 0;
    if (loads) *loads = 0;
    if (why) *why = NULL;
    tl_scan s;
    memset(&s, 0, sizeof(s));
    if (spv_parse(&s.m, code, size) < 0) {
        spv_free(&s.m);
        if (why) *why = "not parsable";
        return -1;
    }
    int r = scan(&s);
    spv_mod *m = &s.m;
    uint32_t *shadow = NULL, *priv_of = NULL;
    if (r != 1) goto done;
    r = -1;
    /* shadow[id]: the private twin of a tess level variable or chain; priv_of[output pointer type]: its Private pointer type */
    shadow = calloc(s.bound, sizeof(*shadow));
    priv_of = calloc(s.bound, sizeof(*priv_of));
    if (!shadow || !priv_of) {
        s.why = "out of memory";
        goto done;
    }
    /* the Private pointer types first (globals), then the variables: no index in the functions moves after this */
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        uint32_t t = 0;
        if (in->op == SpvOpVariable && in->n >= 4 && id_ok(&s, in->w[1]) && s.role[in->w[1]] == 1) t = in->w[0];
        if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 4 && id_ok(&s, in->w[1]) && s.role[in->w[1]] == 2)
            t = in->w[0];
        if (!t) continue;
        if (!id_ok(&s, t)) {
            s.why = "an id past the bound";
            goto done;
        }
        if (priv_of[t]) continue;
        uint32_t pt = pointee(m, t);
        if (!pt) {
            s.why = "a chain whose type is not a pointer";
            goto done;
        }
        priv_of[t] = UINT32_MAX; /* asked for */
    }
    for (uint32_t t = 1; t < s.bound; t++)
        if (priv_of[t] == UINT32_MAX) priv_of[t] = spv_type_pointer(m, SpvStorageClassPrivate, pointee(m, t));
    for (uint32_t v = 1; v < s.bound; v++) {
        if (s.role[v] != 1) continue;
        int d = spv_find_def(m, v);
        uint32_t id = spv_new_id(m), ops[3] = {priv_of[m->ins[d].w[0]], id, SpvStorageClassPrivate};
        spv_insert(m, spv_types_end(m), SpvOpVariable, ops, 3);
        shadow[v] = id;
        /* SPIR-V 1.4 on: every global a function uses is in the entry point's interface */
        if (spv_version(m) >= 0x10400) spv_add_interface(m, id);
    }
    for (uint32_t i = spv_types_end(m); i < m->count && !m->err; i++) {
        spv_inst *in = &m->ins[i];
        if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 4 && id_ok(&s, in->w[1]) && s.role[in->w[1]] == 2) {
            uint32_t base = in->w[2];
            if (!id_ok(&s, base) || !shadow[base]) {
                s.why = "a chain before its base";
                goto done;
            }
            uint16_t nops = (uint16_t)(in->n - 1);
            uint32_t *ops = malloc((size_t)nops * 4);
            if (!ops) {
                s.why = "out of memory";
                goto done;
            }
            memcpy(ops, in->w, (size_t)nops * 4);
            uint32_t id = spv_new_id(m);
            ops[0] = priv_of[in->w[0]];
            ops[1] = id;
            ops[2] = shadow[base];
            shadow[in->w[1]] = id;
            spv_insert(m, i + 1, in->op, ops, nops);
            free(ops);
            i++;
            continue;
        }
        if (in->op == SpvOpStore && in->n >= 3 && id_ok(&s, in->w[0]) && s.role[in->w[0]]) {
            uint32_t ops[2] = {shadow[in->w[0]], in->w[1]};
            if (!ops[0]) {
                s.why = "a store before its chain";
                goto done;
            }
            spv_insert(m, i + 1, SpvOpStore, ops, 2);
            i++;
            continue;
        }
        if (in->op == SpvOpLoad && in->n >= 4 && id_ok(&s, in->w[2]) && s.role[in->w[2]]) {
            if (!shadow[in->w[2]]) {
                s.why = "a load before its chain";
                goto done;
            }
            in->w[2] = shadow[in->w[2]];
            in->n = 4; /* memory operands (availability, visibility) are not for Private storage */
            if (loads) (*loads)++;
        }
    }
    if (m->err) {
        s.why = "out of memory";
        goto done;
    }
    *out_size = spv_write(m, out);
    r = *out_size ? 1 : -1;
    if (r < 0) s.why = "out of memory";
done:
    if (r < 0 && why) *why = s.why ? s.why : "not possible";
    if (r < 0 && loads) *loads = 0;
    free(shadow);
    free(priv_of);
    free(s.role);
    spv_free(m);
    return r;
}
