/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * loopopaque: a loop whose exit test compares with a literal bound >= 17 gets that bound made opaque: the literal N becomes
 * OpSelect(OpIEqual(LocalInvocationIndex, 0xFFFFFFFF), N - 1, N). LocalInvocationIndex is below the workgroup size, never
 * 0xFFFFFFFF, so every invocation sees N; the compiler cannot know it.
 *
 * PowerVR's compiler (DXT 25.1, Pixel 10 Pro XL) never finishes a compute shader with a `for (i < 32)` linear-probe loop with
 * atomics and two continue paths (a GPU hash-table insert from a UE game): a literal 1, 8 or 16 compiles in 0.2-0.4 s, the
 * literal 32 runs past 15 s, the same shader with the 32 made opaque (a select on a runtime value) compiles in 0.25 s. The
 * driver apparently fully unrolls loops with a known trip count of up to 32 and chokes on the copies.
 *
 * Matched: the condition of the OpBranchConditional ending a loop header (the block with OpLoopMerge), or the block it
 * branches to at once, defined by OpULessThan / OpULessThanEqual / OpUGreaterThan / OpUGreaterThanEqual / OpSLessThan /
 * OpSLessThanEqual / OpSGreaterThan / OpSGreaterThanEqual / OpIEqual / OpINotEqual with an OpConstant 32-bit integer operand
 * whose value is >= 17 (signed: 17 .. INT_MAX). Everything else is left as it is. Computes only (the entry point is GLCompute).
 */
#ifndef VKB_SPIRV_LOOPOPAQUE_H
#define VKB_SPIRV_LOOPOPAQUE_H

#include <stddef.h>
#include <stdint.h>

#define VKB_LOOPOPAQUE_MIN 17

/* 1: rewritten (*out malloc'd, *out_size bytes, *bounds loop bounds made opaque), 0: nothing matched (nothing allocated),
 * -1: not possible (*why). Pure function of the input. */
int vkb_spv_loopopaque(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *bounds, const char **why);

/* Loop-exit tests with a literal bound >= 17 in the module (-1 when it does not parse). For tests and logs. */
int vkb_spv_loopopaque_count(const uint32_t *code, size_t size);

#endif
