/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A single-pass cube-map geometry shader (one triangle in, K faces out, Layer = face) folded into a multiview vertex shader
 * (spirv_cubefold.c). The runtime side is server_cubefold.c.
 */
#ifndef VKB_SPIRV_CUBEFOLD_H
#define VKB_SPIRV_CUBEFOLD_H

#include <stddef.h>
#include <stdint.h>

typedef struct vkb_cubefold_result {
    uint32_t k;        /* faces (views): the pipeline's view mask is (1 << k) - 1 */
    uint32_t culled;   /* faces whose per-face cull was proven safe to drop */
    int uses_z;        /* a dropped cull tests z planes (exact only with depth clipping on): 1 near (z < -w), 2 far (z > w), 3 both */
    char why[200];     /* why not, when NULL is returned */
} vkb_cubefold_result;

/* The vertex shader that does what vs + gs did, one view per face (ViewIndex = Layer), malloc'd (*out_size bytes); NULL with
 * r->why when the pair is not exactly foldable. max_views: the device's maxMultiviewViewCount. */
uint32_t *vkb_cubefold_vs(const uint32_t *vs, size_t vs_size, const uint32_t *gs, size_t gs_size, uint32_t max_views, size_t *out_size,
                          vkb_cubefold_result *r);
/* 1 when a fragment shader reads neither Layer nor ViewIndex (the fold changes what Layer would read). PrimitiveId is fine: the
 * folded geometry shaders never write it, so the original value was undefined. */
int vkb_cubefold_fs_ok(const uint32_t *fs, size_t size);
/* A fragment shader that reads Layer, rewritten to read ViewIndex (the face = the view in the folded draw), malloc'd; NULL when it
 * reads ViewIndex already, Layer is not a 32-bit integer input, or the module is unreadable. */
uint32_t *vkb_cubefold_fs_layer(const uint32_t *fs, size_t size, size_t *out_size);
/* 1 when a module is a geometry shader at all (cheap: the entry point's model only). */
int vkb_cubefold_is_gs(const uint32_t *code, size_t size);

#endif
