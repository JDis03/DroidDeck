/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * unwritten_rt (MK-53): which colour Locations a fragment shader writes (server_errata_unwrit.c). Pure functions on SPIR-V words.
 */
#ifndef VKB_SPIRV_UNWRIT_H
#define VKB_SPIRV_UNWRIT_H

#include <stddef.h>
#include <stdint.h>

#define VKB_SPV_OUT_ALL 0xffffffffu

/* The Locations covered by the module's Output variables (bit i: Location i; an array covers its length), BuiltIn outputs left
 * out. Every Output variable of the module counts, whatever entry point lists it (more bits = fewer changes). VKB_SPV_OUT_ALL
 * when an output's Locations cannot be told (no Location and no BuiltIn, a struct, an array of unknown length, too many outputs,
 * a word count that runs past the end). *frag: 1 when the module has a Fragment entry point. A raw scan, no allocation. */
uint32_t vkb_spv_out_locations(const uint32_t *code, size_t bytes, int *frag);

/* The imitation's rewrite (host): the module with one vec4 float Output more at each Location in `locs`, stored 0.0 at the start
 * of its Fragment entry point = a driver that writes 0 to attachments the shader has no output for. Returns 1 with *out
 * (malloc'd) and *out_bytes, 0 when locs is 0, -1 when the module cannot take it (not one Fragment entry point, a parse error). */
int vkb_spv_add_zero_outputs(const uint32_t *code, size_t bytes, uint32_t locs, uint32_t **out, size_t *out_bytes);

#endif
