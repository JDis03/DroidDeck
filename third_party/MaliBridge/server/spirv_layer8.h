/* SPDX-License-Identifier: GPL-3.0-or-later
 * layer8's shader edits (spirv_layer8.c, used by server_layer8.c) */
#ifndef VKB_SPIRV_LAYER8_H
#define VKB_SPIRV_LAYER8_H

#include <stddef.h>
#include <stdint.h>

enum { VKB_L8_NONE = 0, VKB_L8_WRITES = 1, VKB_L8_READS = 2, VKB_L8_REFUSED = 3 };
/* what a module does with Layer */
int vkb_spirv_layer8_kind(const uint32_t *code, size_t bytes);
/* the module for the part of layers base..base+7 (malloc'd; NULL with *why when refused) */
uint32_t *vkb_spirv_layer8(const uint32_t *code, size_t bytes, uint32_t base, size_t *out_bytes, const char **why);

#endif
