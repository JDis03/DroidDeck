/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * The 'k-' key of a SPIR-V module (RE Village flicker): a hash of the module's SHAPE that a
 * per-shader list can name on every GPU. The 'h-' hash (vkb_spv_app_hash) is the whole code's: the same vkd3d-proton (DD-Proton
 * 11-11.10) handed the Mali-G720 and the Mali-G925 RE Village modules with disjoint h- sets (run-D2), so a
 * list of h- names is one GPU's (and one vkd3d build's). The key takes only what does not move with result-id numbering or with
 * what the module declares up front:
 *   - every instruction inside a function (OpFunction .. OpFunctionEnd): its opcode and word count, and OpExtInst's instruction
 *     number; no ids, so a type, constant or capability added in the global section changes nothing;
 *   - each LocalSize execution mode's three literals (the workgroup shape);
 *   - the count of functions.
 * Global declarations (capabilities, extensions, decorations, names, types, constants, variables) are skipped. What it can not
 * hide: a code generator choosing other instructions in a function body for another GPU's features (fp16 native vs not, ...);
 * whether the G720 and G925 keys of one RE8 shader match is a device question (the 'dispatch hashes' lines print h-(k-) pairs).
 * Two different shaders of the same shape share a key: a list entry then covers both (more barriers, never fewer). */
#ifndef SPIRV_SHAPEKEY_H
#define SPIRV_SHAPEKEY_H

#include <stddef.h>
#include <stdint.h>

static inline uint64_t vkb_spv_shape_mix(uint64_t h, uint32_t v)
{
    for (int i = 0; i < 4; i++) h = (h ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    return h;
}

/* 0 for code that is not SPIR-V (too short, wrong magic, a broken instruction length) */
static inline uint64_t vkb_spv_shape_key(const uint32_t *code, size_t size)
{
    if (!code || size < 20 || code[0] != 0x07230203u) return 0;
    size_t n = size / 4, i = 5;
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t funcs = 0;
    int in_fn = 0;
    while (i < n) {
        uint32_t op = code[i] & 0xffffu, wc = code[i] >> 16;
        if (!wc || i + wc > n) return 0;
        if (op == 54) in_fn = 1, funcs++; /* OpFunction */
        if (in_fn) {
            h = vkb_spv_shape_mix(h, op | wc << 16);
            if (op == 12 && wc >= 5) h = vkb_spv_shape_mix(h, code[i + 4]); /* OpExtInst: the instruction number */
        } else if ((op == 16 || op == 331) && wc >= 6 && code[i + 2] == 17) { /* OpExecutionMode(Id) LocalSize x y z */
            h = vkb_spv_shape_mix(h, 0x4c534b00u);
            h = vkb_spv_shape_mix(h, code[i + 3]);
            h = vkb_spv_shape_mix(h, code[i + 4]);
            h = vkb_spv_shape_mix(h, code[i + 5]);
        }
        if (op == 56) in_fn = 0; /* OpFunctionEnd */
        i += wc;
    }
    h = vkb_spv_shape_mix(h, funcs);
    return h ? h : 1;
}

#endif
