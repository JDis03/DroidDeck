/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * RE Village flicker (server_chainprobe.c, modes 7/13/14): a module's declared (set, binding) pairs (OpDecorate DescriptorSet / Binding on one
 * variable) and what its code does through each: a read (OpLoad through a buffer variable, an image fetch/read/gather/sample/query,
 * atomics) or a write (OpStore, OpImageWrite, atomics). Pointers and loaded image handles are followed back to their variable through
 * access chains, copies, bitcasts, sampled images and texel pointers (one pass: SPIR-V defines an id before its uses outside phis).
 * Returns the pairs found (at most max): pairs[i] = set << 16 | binding, accs[i] = 1 read | 2 written (0: declared, not used).
 * Malformed code: 0 (the caller then does not narrow anything). Run 1 on a Mali-G925 tablet: RE8's c265 reads set 2 binding 0 (a uniform
 * texel buffer) and writes set 4 binding 0 (R32ui storage texel buffer, NonReadable); its set 1 binding 1 storage buffer is NonWritable. */
#ifndef SPIRV_ACCESS_H
#define SPIRV_ACCESS_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline uint32_t vkb_spv_binding_access(const uint32_t *w, size_t size, uint32_t *pairs, uint8_t *accs, uint32_t max)
{
    uint32_t got = 0;
    if (!w || size < 20 || w[0] != 0x07230203u) return 0;
    size_t n = size / 4;
    uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return 0;
    uint32_t *root = calloc(bound, sizeof(uint32_t)); /* id -> the variable it comes from (0: none) */
    uint8_t *sc_buf = calloc(bound, 1);                 /* variables: 1 buffer-like (a load reads data), 2 handle (image/sampler) */
    uint32_t *set = calloc(bound, sizeof(uint32_t)), *bnd = calloc(bound, sizeof(uint32_t));
    uint8_t *acc = calloc(bound, 1);
    if (!root || !sc_buf || !set || !bnd || !acc) goto out;
    memset(set, 0xff, bound * sizeof(uint32_t)), memset(bnd, 0xff, bound * sizeof(uint32_t));
#define ID_OK(x) ((x) < bound)
#define MARK(id, f) do { uint32_t r_ = ID_OK(id) ? root[id] : 0; if (r_ && ID_OK(r_)) acc[r_] |= (f); } while (0)
    for (size_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) goto out;
        const uint32_t *q = w + i;
        switch (op) {
        case 71: /* OpDecorate */
            if (wc >= 4 && ID_OK(q[1]) && q[2] == 34) set[q[1]] = q[3];
            if (wc >= 4 && ID_OK(q[1]) && q[2] == 33) bnd[q[1]] = q[3];
            break;
        case 59: /* OpVariable result-type result storage-class */
            if (wc >= 4 && ID_OK(q[2])) root[q[2]] = q[2], sc_buf[q[2]] = q[3] == 0 ? 2 : 1;
            break;
        case 65: case 66: case 67: case 70: /* access chains: result q[2], base q[3] */
        case 83: case 124: /* OpCopyObject, OpBitcast: result q[2], operand q[3] */
            if (wc >= 4 && ID_OK(q[2]) && ID_OK(q[3])) root[q[2]] = root[q[3]];
            break;
        case 61: /* OpLoad result q[2] pointer q[3] */
            if (wc >= 4 && ID_OK(q[2]) && ID_OK(q[3]) && root[q[3]]) {
                uint32_t r_ = root[q[3]];
                if (ID_OK(r_) && sc_buf[r_] == 2) root[q[2]] = r_; /* an image handle: its use decides */
                else MARK(q[3], 1);
            }
            break;
        case 62: /* OpStore pointer q[1] */
            if (wc >= 3) MARK(q[1], 2);
            break;
        case 60: /* OpImageTexelPointer result q[2] image q[3] */
            if (wc >= 4 && ID_OK(q[2]) && ID_OK(q[3])) root[q[2]] = root[q[3]];
            break;
        case 99: /* OpImageWrite image q[1] */
            if (wc >= 4) MARK(q[1], 2);
            break;
        case 95: case 98: case 96: case 97: case 87: case 88: case 89: case 90: case 91: case 92: case 93: case 94: case 100: case 101:
        case 102: case 103: case 104: case 105: case 106: case 107: case 108: case 109:
            /* image fetch/read/gather/sample/query: the image operand is q[3] (a sampled image's root is its image or sampler) */
            if (wc >= 4) MARK(q[3], 1);
            break;
        case 86: /* OpSampledImage result q[2] image q[3] */
            if (wc >= 5 && ID_OK(q[2]) && ID_OK(q[3])) root[q[2]] = root[q[3]];
            break;
        case 228: /* OpAtomicStore pointer q[1] */
            if (wc >= 2) MARK(q[1], 2);
            break;
        default:
            if (op >= 227 && op <= 242 && wc >= 4) MARK(q[3], 3); /* atomics: pointer q[3], read + write */
            break;
        }
        i += wc;
    }
#undef MARK
#undef ID_OK
    for (uint32_t v = 1; v < bound && got < max; v++) {
        if (root[v] != v || set[v] == UINT32_MAX || bnd[v] == UINT32_MAX) continue;
        uint32_t pr = set[v] << 16 | (bnd[v] & 0xffff), j = 0;
        while (j < got && pairs[j] != pr) j++;
        if (j == got) pairs[got] = pr, accs[got] = 0, got++;
        accs[j] |= acc[v];
    }
out:
    free(root), free(sc_buf), free(set), free(bnd), free(acc);
    return got;
}

#endif
