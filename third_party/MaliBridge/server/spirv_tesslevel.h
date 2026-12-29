/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * tesslevel: a tessellation control shader that reads its own tess level outputs (TessLevelOuter / TessLevelInner) back
 * reads a private copy instead. Each store to a tess level output is also made to the copy (the output keeps every
 * store it had); each load from one is made from the copy. Same values: what a load reads is what the same invocation
 * stored there before (the shaders this is for write and read the levels in one invocation, the patch-constant one).
 *
 * Mali's compiler (G720 r44p1, the Tab S10+) faults compiling such a tessellation pipeline: signal 11 at address 0,
 * libGLES_mali.so+0x20ff820, in vkCreateGraphicsPipelines with stages VS+TCS+TES (no fragment stage needed). Both D3D
 * translators make the read-back: vkd3d-proton clamps the hull shader's tess factors (load, NClamp 0..64, store) and
 * DXVK clamps them to the shader's max tess factor (load, NMax 0, NMin max, store). Bright Memory: Infinite (DX12 and DX11)
 * and Dark Souls III's pre-cached pipelines hit it on every run on the S10+; DX12 games end ("out of video memory"),
 * DX11 ones lose the draws. A G925 r49p1 compiles the same pipelines.
 *
 * Taken: Output variables decorated BuiltIn TessLevelOuter / TessLevelInner, used only as the base of access chains,
 * the pointer of loads and stores (and in the entry point and its names). Anything else (a copy, a function argument,
 * a block member tess level) leaves the module as it is (-1, *why).
 */
#ifndef VKB_SPIRV_TESSLEVEL_H
#define VKB_SPIRV_TESSLEVEL_H

#include <stddef.h>
#include <stdint.h>

/* 1: rewritten (*out malloc'd, *out_size bytes, *loads redirected), 0: nothing to do (not a TCS, or no tess level
 * read back), -1: not possible (*why). */
int vkb_spv_tesslevel(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *loads, const char **why);

/* 1 when the module is a TCS that loads a tess level output (the shape the rewrite takes; host tests' imitation) */
int vkb_spv_tesslevel_reads(const uint32_t *code, size_t size);

#endif
