/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * unpack_half: h = UnpackHalf2x16(v & 0xFFFF) of which only component 0 is used. Component 0 is made from v's low 16 bits alone, so the
 * mask changes nothing; h = UnpackHalf2x16(v) is the same value for every v. Why: Arm's compiler (Mali-G720 r44p1, a standalone run of
 * FSR 3.1's frame interpolation shader, 2026-12-06) gives NaN for the second of two such unpacks whenever bits 16-31 of its v are not all
 * zero (as if the mask were min(v, 0xFFFF): 0xFFFF is a half NaN); without that mask it is right. Small shaders with the pattern
 * alone come out right there, so what else it takes is not known and no startup probe can tell.
 * An unpack whose other component is used (the mask makes it 0), another mask, or a result used any other way is left as it is.
 * Pure SPIR-V, no Vulkan; nothing moves, no id is added.
 *
 * VKB_UNPACK_HALF_IMITATE (host tests): a driver that takes the mask for the value: those same unpacks read 0xFFFF (NaN). */
#ifndef VKB_SPIRV_UNPACKHALF_H
#define VKB_SPIRV_UNPACKHALF_H

#include <stddef.h>
#include <stdint.h>

enum { VKB_UNPACK_HALF_IMITATE = 1 };

/* 1: rewritten (*out malloc'd, the same size; *n unpacks), 0: nothing to change, -1: not SPIR-V */
int vkb_spv_unpack_half(const uint32_t *code, size_t size, unsigned flags, uint32_t **out, unsigned *n);

#endif
