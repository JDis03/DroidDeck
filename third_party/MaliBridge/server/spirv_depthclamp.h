/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Depth clamp in the shader (VKB_EMU_DEPTH_CLAMP, server_emu_depthclamp.c): on a driver without
 * depthClamp the last pre-rasterization stage clamps the clip-space depth itself,
 *     gl_Position.z = max(min(z, w), 0)
 * so z_ndc = z / w lands in [0, 1] and the near and far planes clip nothing: geometry past them is
 * flattened onto them and drawn, as with VkPipelineRasterizationStateCreateInfo::depthClampEnable.
 * A vertex behind the eye (w <= 0) gets z = 0 (-w below); the x/y planes clip it anyway. With
 * VK_EXT_depth_clip_control's negativeOneToOne (OpenGL's depth range: Zink) the range is [-w, w]:
 *     gl_Position.z = max(min(z, w), -w).
 *
 * The sites (as the viewport flip's, spirv_flip.c):
 *   vertex, tessellation evaluation   before each OpReturn of the entry point's function: the final
 *                                     gl_Position is loaded, z clamped, stored back;
 *   geometry                          before each OpEmitVertex / OpEmitStreamVertex (any function),
 *                                     and the app's value stored back after it.
 * gl_Position may be a loose output or a gl_PerVertex block member.
 *
 * Exact for every vertex; between vertices the clamped depth is interpolated, where the hardware
 * clamps per fragment: a triangle that crosses a plane gets a straight depth ramp instead of a
 * ramp cut flat at the plane (orthographic shadow casters and skies are whole triangles past a
 * plane, and come out the same).
 *
 * The output is a pure function of (code, model, entry): new ids from the old bound, in order, so
 * the driver's pipeline cache sees the same module every launch.
 */
#ifndef VKB_SPIRV_DEPTHCLAMP_H
#define VKB_SPIRV_DEPTHCLAMP_H

#include <stddef.h>
#include <stdint.h>

/* 1: rewritten (*out malloc'd, *out_size bytes; *sites the returns / emits); 0: no gl_Position
 * output (nothing to clamp); -1: not possible (*why). */
int vkb_spv_depth_clamp(const uint32_t *code, size_t size, uint32_t model, const char *entry, int neg_one, uint32_t **out,
                        size_t *out_size, unsigned *sites, const char **why);

#endif
