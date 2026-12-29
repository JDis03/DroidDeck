/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

/* C2a (server_c2a.c): NMS's BC7 encoder draws write native ASTC 4x4 blocks; marked targets copy straight into the backing. */
enum { C2A_TWINS, C2A_TWIN_SKIP, C2A_BIND_Q0, C2A_BIND_Q1, C2A_COPY_DIRECT, C2A_COPY_REGIONS, C2A_QUALITY_OTHER, C2A_COPY_SKIPPED,
       C2A_FALLBACK, C2A_OTHER_BINDS, C2A_OTHER_DRAWS, C2A_MIXED, C2A_ENC_SEEN, C2A_COUNT };
struct vkb_srv_table;
void vkb_c2a_device_init(struct vkb_srv_table *t);
void vkb_c2a_device_destroy(struct vkb_srv_table *t);
void vkb_c2a_device_quiesce(struct vkb_srv_table *t); /* the background twin thread stopped (first in a device's teardown) */
/* what a copy of that rectangle of the level reads: 0 / 1 native ASTC blocks a twin drew at that quality, -1 BC blocks only,
 * -2 texels of both (or not known) */
int vkb_c2a_marked_rect(VkImage img, uint32_t mip, int32_t x, int32_t y, uint32_t w, uint32_t h);
int vkb_c2a_any_marked(VkImage img);
void vkb_c2a_off(const char *why);              /* fused picks off for the process (logged once) */
int vkb_c2a_is_off(void);
void vkb_c2a_count(int what);
uint64_t vkb_c2a_count_get(int what);
void vkb_c2a_line(int end);
/* server_emu_bcn.c: the BC quality level_quality's rule gives a level of 4w x 4h texels (-1: no BC state) */
int vkb_emu_bcn_area_quality(uint32_t w, uint32_t h);
