/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A compute module's workgroup size set to x * y * z: its OpExecutionMode LocalSize and, where there is one, its
 * WorkgroupSize-decorated constant (which overrides LocalSize). Used for the BC converters on PowerVR (server_emu_bcn.c
 * pvr_wide): their 8x8 workgroups are half of the driver's 128-wide subgroup. Pure SPIR-V; nothing else changes.
 */
#ifndef VKB_SPIRV_LSIZE_H
#define VKB_SPIRV_LSIZE_H

#include <stddef.h>
#include <stdint.h>

/* 1: rewritten (*out malloc'd, *out_size bytes), 0: already that size (nothing allocated), -1: not possible (*why says
 * why: not one GLCompute entry point, LocalSizeId or a specialized size, not parsable). why may be NULL. */
int vkb_spv_local_size(const uint32_t *code, size_t size, uint32_t x, uint32_t y, uint32_t z, uint32_t **out, size_t *out_size,
                       const char **why);

#endif
