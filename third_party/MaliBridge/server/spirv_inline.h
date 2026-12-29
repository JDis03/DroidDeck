/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * inline: a function that takes a descriptor (sampler, image, sampled image, or an array of them: a pointer to UniformConstant) as a
 * parameter is inlined at every call, and the function is dropped.
 *
 * Huawei's BiSheng compiler (Maleoon 910, libbishenggpucompiler_v200.so) crashes (SIGSEGV, address 0x4) building a compute pipeline in
 * which a descriptor loaded through a dynamically indexed access chain (s_samplers[layerIdx]) is passed into a function: gamescope's
 * composite.h (sampleLayer(s_samplers[layerIdx], ...), perform_1dlut(..., s_shaperLut[plane_eotf])) takes blit, blur, rcas, rgb_to_nv12 down
 * with it; three of them poison the device. Found and bisected on the driver by XiaoyuZhou000 (MaliBridge issue #95: with a constant index
 * the same call compiles; inlined by spirv-opt it compiles). This is our own pass: the callee's blocks are cloned between the call's block
 * (split at the call) and its tail; variables move to the caller's first block (an initializer becomes a store where the variable was);
 * a callee with several returns is wrapped in a one-pass loop (the returns break to the tail, the values meet in an OpPhi). The result is
 * the same code the driver gets for the call-free shader; the result is spirv-val clean and draws the same (host picture test).
 * Left as they are (-1): modules with an instruction this pass does not know, calls from a block that is a loop header, a callee with
 * several returns and loops (a break out of two loops), OpSwitch in a callee.
 */
#ifndef VKB_SPIRV_INLINE_H
#define VKB_SPIRV_INLINE_H

#include <stddef.h>
#include <stdint.h>

/* 1: rewritten (*out malloc'd, *out_size bytes, *calls inlined, *funcs dropped), 0: nothing to do, -1: not possible (*why). */
int vkb_spv_inline(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *calls, unsigned *funcs, const char **why);

/* The same pass with every function a call reaches inlined (not only those that take a descriptor): the compile-timeout fallback
 * FB_INLINE (server_guard.c). Mali-G925 r49p1 never finishes The Witcher 3's water fragment shader (b59a0222, 57 KB, 63 calls of 3
 * helpers) and builds it inlined in 0.15 s (compile_probe on the device, 12-10). */
int vkb_spv_inline_all(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *calls, unsigned *funcs, const char **why);

#endif
