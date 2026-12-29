/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * primid: one PrimitiveId input per entry point. A module whose entry point lists two Input variables decorated BuiltIn
 * PrimitiveId (zink's provoking-vertex emulation geometry shader: 'VARYING_SLOT_PRIMITIVE_ID' (int) and 'gl_PrimitiveIdIn'
 * (uint)) is not valid SPIR-V (VUID-StandaloneSpirv-OpEntryPoint-09658). Arm's driver and lavapipe build it; Huawei's
 * Maleoon 920 driver refuses the pipeline (VK_ERROR_OUT_OF_HOST_MEMORY, -1), so Steam's browser draws nothing there
 * (GitHub #68 and a help thread, 0.5.6 and 0.5.7: the same VS+GS+FS triple fails every ~10 s).
 * The second and later ones are dropped: every load of one is a load of the first, bitcast when the two types differ
 * (int and uint: the same bits). Taken: such variables used only as a load's pointer (and in the entry point, names and
 * decorations); anything else leaves the module as it is (-1, *why).
 */
#ifndef VKB_SPIRV_PRIMID_H
#define VKB_SPIRV_PRIMID_H

#include <stddef.h>
#include <stdint.h>

/* 1: rewritten (*out malloc'd, *out_size bytes, *dropped variables removed), 0: nothing to do, -1: not possible (*why). */
int vkb_spv_primid(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *dropped, const char **why);

/* The number of Input variables decorated BuiltIn PrimitiveId that the module's first entry point lists (tests). */
int vkb_spv_primid_inputs(const uint32_t *code, size_t size);

#endif
