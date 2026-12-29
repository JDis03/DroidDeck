/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * icbdyn: a load from a small array in a uniform block whose index comes from a float-to-int conversion is made into
 * constant-index loads of every element at the function's start and a chain of selects on the index.
 *
 * Mali's compiler (G925 r49p1, mt6991, a Mali-G925 tablet) never finishes compiling such a shader: Lies of P's tone-mapping compute
 * shaders (vkd3d-proton: `idx = cvt_f32_i32(x)` = a saturating OpConvertFToS, then icb[idx], icb[idx+1], icb[idx+2] from the
 * immediate constant buffer icb_buf { vec4 m[6] }) spin > 300 s on one thread, optimised or not. Bisected on the device
 * (six batches): one such load is enough; clamps or barriers on the index do not help; the
 * same access with an index from integer math compiles; with the loads replaced by six constant-index loads and an OpSelect
 * chain the full module compiles in 95 ms with the same output.
 *
 * Matched: OpLoad of an OpAccessChain / OpInBoundsAccessChain whose base is a Uniform variable of a Block-decorated struct,
 * whose indices are constants except ONE that selects an element of an OpTypeArray of N <= 8 elements, whose index is reached
 * backwards (depth <= 16, through bitcasts, integer adds/subs/muls, bit ops, selects, phis, copies, integer conversions and
 * function calls) from an OpConvertFToS / OpConvertFToU, and whose result is only loaded. Everything else is left as it is:
 * storage buffers, BufferBlock (writable) blocks, runtime arrays, two dynamic indices, an index from integer math, N > 8.
 * In range the result is the same value; an index out of range (undefined before) gives the last element.
 */
#ifndef VKB_SPIRV_ICBDYN_H
#define VKB_SPIRV_ICBDYN_H

#include <stddef.h>
#include <stdint.h>

#define VKB_ICBDYN_NMAX 8

/* 1: rewritten (*out malloc'd, *out_size bytes, *loads rewritten), 0: nothing matched (*why: what was left, or NULL),
 * -1: not possible (*why). Pure function of the input. */
int vkb_spv_icbdyn(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *loads, const char **why);

/* Loads from a Uniform-block array with a non-constant index: all of them (*any) and the matched ones (*matched). -1 when the
 * module does not parse. For tests and logs. */
int vkb_spv_icbdyn_count(const uint32_t *code, size_t size, unsigned *any, unsigned *matched);

#endif
