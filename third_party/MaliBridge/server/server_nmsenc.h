/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* No Man's Sky's runtime BC encoders unrolled, same output (server_nmsenc.c). */
int vkb_nmsenc_wanted(uint32_t vendor); /* VKBRIDGE_NMSENC, default on Arm GPUs */
/* The game's module (its own bytes) -> the proven unrolled module (malloc'd), or NULL when it is not one of NMS's encoders. */
uint32_t *vkb_nmsenc_code(unsigned dev, const uint32_t *code, size_t size, size_t *out_size);
/* C2a: VKBRIDGE_NMSENC_FUSE=1; the encoder index of the game's module when its fused twin is made (made now if needed), -1 otherwise;
 * that twin's code (kept for the process) */
int vkb_nmsenc_fuse_wanted(void);
int vkb_nmsenc_fused_index(unsigned dev, const uint32_t *code, size_t size);
const uint32_t *vkb_nmsenc_fused_code(int idx, size_t *bytes);
/* C2a: our transcoder library for an NMS encoder family ("BC7"; server_emu_bcn.c, from bc_spv.h), NULL for one without */
const uint32_t *vkb_bcn_mbtx_lib(const char *family, size_t *bytes);
