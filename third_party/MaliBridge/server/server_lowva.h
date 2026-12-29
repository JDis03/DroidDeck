/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * VKBRIDGE_RE8VA=count|guard (a diagnosis probe, off by default; spirv_lowva.h): the device's counters of
 * writes through raw device addresses below VKBRIDGE_RE8VA_LIMIT (default 0x100000), one per module, in a
 * 4 KiB host-visible buffer of the server's own with a device address; a line every VKBRIDGE_RE8VA_PERIOD_S
 * (default 10) seconds while they change, the totals at the device's end.
 */
#ifndef VKB_SERVER_LOWVA_H
#define VKB_SERVER_LOWVA_H

#include <stddef.h>
#include <stdint.h>

struct vkb_srv_table;
struct vkb_lowva;

/* NULL when VKBRIDGE_RE8VA is not set (or 0/off). Says so on the log when on. */
struct vkb_lowva *vkb_lowva_create(struct vkb_srv_table *t);
/* The module's code with the test (malloc'd, *out_size bytes), or NULL when it has no raw-address writes or
 * the rewrite is not possible (said once). app_hash names the module in the lines. */
uint32_t *vkb_lowva_rewrite(struct vkb_lowva *l, const uint32_t *code, size_t size, uint64_t app_hash, size_t *out_size);
/* Before the device goes: the thread stopped, the totals line, the buffer freed. */
void vkb_lowva_destroy(struct vkb_lowva *l);

#endif
