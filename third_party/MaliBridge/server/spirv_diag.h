/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Diagnostic SPIR-V rewrites (spirv_diag.c): test switches of the hang layer, they change the picture.
 * Both return 1 with *out (malloc'd, *out_bytes) when rewritten, 0 when the module is not of their stage or has nothing to
 * rewrite, -2 when it is but cannot be rewritten (a store kind not handled; a fragment shader writing depth / sample mask /
 * stencil), -1 on a parse or memory failure.
 */
#ifndef VKB_SPIRV_DIAG_H
#define VKB_SPIRV_DIAG_H

#include <stddef.h>
#include <stdint.h>

/* tessellation control: TessLevelOuter/Inner stores become min(level, 1); *stores = stores rewritten */
int vkb_spv_tess_force_one(const uint32_t *code, size_t bytes, uint32_t **out, size_t *out_bytes, int *stores);
/* fragment: the entry point's body becomes constant stores to its Location outputs; *outputs = outputs written */
int vkb_spv_trivial_fs(const uint32_t *code, size_t bytes, uint32_t **out, size_t *out_bytes, int *outputs);

#endif
