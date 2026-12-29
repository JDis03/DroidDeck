/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The exact-output rewrite of an NMS encoder module (nmsenc_xform.cpp): 0 and *out (malloc'd) on success, -1 with err filled. */
int vkb_nmsenc_transform(const uint32_t *code, size_t bytes, uint32_t **out, size_t *out_bytes, char *err, size_t errn);
/* C2a: the rewritten encoder (vkb_nmsenc_transform's output) with its one store to the location-0 output passed through an imported
 * 'mb_tx' (the BC block in, the native block out; out_words 4 = uvec4, 2 = uvec2), linked with our library (lib: a Linkage module
 * exporting mb_tx, server/bc_spv.h) by SPIRV-Tools' linker, validated; NO optimizer after the link (it inlines and promotes our
 * half: malioc load/store 2420 -> 4410 on Mali-G720). 0 and *out (malloc'd), or -1 with err filled. */
int vkb_nmsenc_fuse(const uint32_t *enc, size_t enc_bytes, const uint32_t *lib, size_t lib_bytes, unsigned out_words, uint32_t **out,
                    size_t *out_bytes, char *err, size_t errn);
/* C2a: that fused module with BC_QUALITY (spec id 0) frozen to q (spirv-opt --set-spec-const-default-value 0:q --freeze-spec-const,
 * the form host/nmsenc_test.sh runs; a driver may refuse or crash on the free one: RADV did) */
int vkb_nmsenc_freeze(const uint32_t *code, size_t bytes, uint32_t q, uint32_t **out, size_t *out_bytes, char *err, size_t errn);
#ifdef __cplusplus
}
#endif
