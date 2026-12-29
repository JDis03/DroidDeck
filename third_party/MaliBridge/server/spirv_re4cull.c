/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * re4cull: the two SPIR-V edits of VKBRIDGE_RE4_CULL_ALL (DIAG; see spirv_re4cull.h). Pure functions of the code.
 */
#include "spirv_re4cull.h"

#include <stdlib.h>
#include <string.h>

enum {
    OP_ENTRY_POINT = 15,
    OP_EXECUTION_MODE = 16,
    OP_TYPE_INT = 21,
    OP_CONSTANT = 43,
    OP_BITWISE_AND = 199,
    EM_EARLY_FRAGMENT_TESTS = 9,
    MODEL_FRAGMENT = 4,
    MODEL_GLCOMPUTE = 5,
};

static int header_ok(const uint32_t *c, size_t n)
{
    return n >= 5 && c[0] == 0x07230203u;
}

static int model_of(const uint32_t *c, size_t n)
{
    int model = -1, entries = 0;
    for (size_t i = 5; i < n;) {
        uint32_t wc = c[i] >> 16, op = c[i] & 0xffff;
        if (!wc || i + wc > n) return -2;
        if (op == OP_ENTRY_POINT && wc >= 3) model = (int)c[i + 1], entries++;
        i += wc;
    }
    return entries == 1 ? model : -3;
}

uint32_t *vkb_re4cull_rewrite(const uint32_t *code, size_t size, int mode, size_t *out_size, const char **why)
{
    const char *dummy;
    if (!why) why = &dummy;
    *why = NULL;
    if (!code || size % 4) return *why = "not SPIR-V", NULL;
    size_t n = size / 4;
    if (!header_ok(code, n)) return *why = "not SPIR-V", NULL;
    int model = model_of(code, n);
    if (model == -2) return *why = "malformed", NULL;
    if (model == -3) return *why = "not one entry point", NULL;

    if (mode == VKB_RE4CULL_KEEP_ALL) {
        if (model != MODEL_GLCOMPUTE) return *why = "not a compute shader", NULL;
        uint32_t bound = code[3];
        unsigned char *is32 = calloc(bound ? bound : 1, 1), *one = calloc(bound ? bound : 1, 1);
        if (!is32 || !one) return free(is32), free(one), *why = "no memory", NULL;
        size_t at = 0;
        unsigned cand = 0, done = 0;
        for (size_t i = 5; i < n;) {
            uint32_t wc = code[i] >> 16, op = code[i] & 0xffff;
            if (op == OP_TYPE_INT && wc == 4 && code[i + 1] < bound && code[i + 2] == 32) is32[code[i + 1]] = 1;
            if (op == OP_CONSTANT && wc == 4 && code[i + 1] < bound && code[i + 2] < bound && is32[code[i + 1]] && code[i + 3] == 1)
                one[code[i + 2]] = 1;
            if (op == OP_BITWISE_AND && wc == 5 && code[i + 1] < bound && is32[code[i + 1]] && code[i + 3] < bound && code[i + 4] < bound) {
                int a1 = one[code[i + 3]], b1 = one[code[i + 4]];
                if (a1 && b1) done++;
                else if (a1 || b1) cand++, at = i;
            }
            i += wc;
        }
        int a_is_one = cand ? one[code[at + 3]] : 0;
        free(is32), free(one);
        if (cand == 0) return *why = done ? "already" : "no OpBitwiseAnd with the constant 1", NULL;
        if (cand > 1 || done) return *why = "more than one OpBitwiseAnd with the constant 1", NULL;
        uint32_t *out = malloc(size);
        if (!out) return *why = "no memory", NULL;
        memcpy(out, code, size);
        /* x & 1 -> 1 & 1: the operand that is not the constant becomes the constant */
        if (a_is_one) out[at + 4] = out[at + 3];
        else out[at + 3] = out[at + 4];
        *out_size = size;
        return out;
    }

    if (mode == VKB_RE4CULL_NO_EARLY) {
        if (model != MODEL_FRAGMENT) return *why = "not a fragment shader", NULL;
        size_t at = 0;
        unsigned found = 0;
        for (size_t i = 5; i < n;) {
            uint32_t wc = code[i] >> 16, op = code[i] & 0xffff;
            if (op == OP_EXECUTION_MODE && wc == 3 && code[i + 2] == EM_EARLY_FRAGMENT_TESTS) found++, at = i;
            i += wc;
        }
        if (!found) return *why = "already", NULL;
        if (found > 1) return *why = "EarlyFragmentTests twice", NULL;
        uint32_t *out = malloc(size);
        if (!out) return *why = "no memory", NULL;
        memcpy(out, code, at * 4);
        memcpy(out + at, code + at + 3, (n - at - 3) * 4);
        *out_size = size - 12;
        return out;
    }
    return *why = "mode", NULL;
}
