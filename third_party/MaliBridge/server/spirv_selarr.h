/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * selarr: small arrays read with a run-time index, rewritten so they live in registers; the same value for every in-range index.
 *  - a Function array written element by element at constant indices (each once, in one block every read comes after) or a Private
 *    array never written (a constant initializer): each 'AccessChain var idx ; OpLoad' becomes a chain of OpIEqual/OpSelect over the
 *    stored values (idx == k ? e_k : ...). An index past the end (undefined in the original) gets the last element.
 *    Why: Arm's compiler keeps such arrays on the per-thread stack; The Witcher 3's terrain fragment shaders (vkd3d-proton) index
 *    uint[4] x2, float[4], float[7] and float[8] that way in a 4-pass loop: malioc G925 load/store cycles 170 -> 108.
 *  - derivneg: dPdx(-x) where dPdx(x) is in the same block becomes -dPdx(x), a second dPdx(x) a copy of the first (any of the six
 *    derivative ops). (-a)-(-b) = -(a-b) for every a, b but the sign of a zero; so only a derivative whose value reaches nothing but the
 *    Grad operands of image samples (through FMul and CompositeConstruct) is touched: LOD is made from squares. Fewer values live across
 *    W3's loop: load/store 108 -> 80. In place (same size), no id added.
 * Pure SPIR-V, no Vulkan. Ids added for the selects and any missing index constant (placed before the first function). */
#ifndef VKB_SPIRV_SELARR_H
#define VKB_SPIRV_SELARR_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    unsigned arrays, loads, selects, consts; /* arrays rewritten, run-time-index loads replaced, selects made, constants added */
    unsigned neg, dup;                       /* derivneg: negated, copied */
} vkb_selarr_stats;

/* which parts run. Measured on the tablets' own compilers (W3's terrain FS, 1024x1024, 2026-12-07): derivneg alone -5 % (Mali-G925 r49p1)
 * and -8.6 % (G720 r44p1); the array selects +57 % on the G925 (its constant-table loads are cheaper than 28 selects) though malioc
 * (r56p1) shows them cutting load/store 170 -> 108. So the bridge asks for DERIV only; ARRAYS stays for tests and other compilers. */
enum { VKB_SELARR_ARRAYS = 1, VKB_SELARR_DERIV = 2 };

/* 1: rewritten (*out malloc'd, *out_size bytes), 0: nothing to change, -1: not SPIR-V / not handled */
int vkb_spv_selarr(const uint32_t *code, size_t size, unsigned parts, uint32_t **out, size_t *out_size, vkb_selarr_stats *st);

#endif
