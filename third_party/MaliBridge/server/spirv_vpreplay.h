/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * vpreplay (GitHub #72, MK-51): the module half of drawing a vertex shader's ViewportIndex one viewport at a time
 * (server_vpreplay.c replays the draw once per viewport K with slot K's viewport and scissor as slot 0).
 *
 * Variant K of the last pre-rasterization stage (a vertex or tessellation evaluation shader):
 *   - its ViewportIndex output becomes a Private variable (initialised to 0; the BuiltIn decoration taken off; taken out of
 *     the entry point's interface below SPIR-V 1.4), so the driver sees no ViewportIndex at all and draws in viewport 0;
 *   - before each OpReturn of the entry point's function, where the value stored is not K, gl_Position.w becomes -1: with
 *     w < 0 no point satisfies -w <= x <= w, so a primitive whose vertices all hold another index is clipped whole. The API
 *     wants one index per primitive (a primitive whose vertices disagree is undefined), so every primitive is drawn whole
 *     in exactly one replay, its own;
 *   - the capabilities only ViewportIndex needed (MultiViewport, ShaderViewportIndex, and ShaderViewportIndexLayerEXT where
 *     no Layer output is left) are dropped: on a driver without multiViewport the variant asks for nothing it lacks.
 * Variant K of a fragment shader that reads ViewportIndex: the input becomes a Private variable holding K.
 * A geometry shader is not handled (-1): its index is per EmitVertex and Mali drivers refuse such pipelines anyway.
 *
 * The output is a pure function of (code, model, entry, K): new ids from the old bound, in order, so the driver's and the
 * bridge's pipeline caches see the same module every launch. Pure SPIR-V, no Vulkan.
 */
#ifndef VKB_SPIRV_VPREPLAY_H
#define VKB_SPIRV_VPREPLAY_H

#include <stddef.h>
#include <stdint.h>

typedef struct vkb_vpr_info {
    int viewport_index; /* the entry point has a ViewportIndex output (vertex/tess/geometry) or input (fragment) */
    int in_block;       /* ... as a block member (not handled) */
    int position;       /* a gl_Position output (pre-rasterization stages) */
    int xfb;            /* ExecutionMode Xfb */
    int layer;          /* a Layer output */
} vkb_vpr_info;

/* A quick look at the raw words (no parse, no allocation): 1 when the module decorates anything BuiltIn ViewportIndex (a
 * variable or a block member), 0 when it cannot have one - every other module is left without a parse. */
int vkb_spv_vpr_maybe(const uint32_t *code, size_t size);

/* What the pass would see: 0 with *info filled, -1 when the module or the entry point is not there (*why). */
int vkb_spv_vpr_info(const uint32_t *code, size_t size, uint32_t model, const char *entry, vkb_vpr_info *info, const char **why);

/* 1: variant K written (*out malloc'd, *out_size bytes); 0: nothing to do (no ViewportIndex in this stage); -1: not possible
 * (*why): a geometry shader, ViewportIndex in a block or not a 32-bit integer, used other than by loads and stores, no
 * gl_Position vec4, no OpReturn. */
int vkb_spv_vpr_variant(const uint32_t *code, size_t size, uint32_t model, const char *entry, uint32_t k, uint32_t **out, size_t *out_size,
                        const char **why);

#endif
