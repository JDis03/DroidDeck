/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VKB_SERVER_PERCALL_H
#define VKB_SERVER_PERCALL_H

#include "vkb_server.h"

/* Per-call tracking that has a reader only on some devices (server_percall.c). Each id is one shadow
 * the server keeps while commands or descriptor calls go by. */
enum {
    PC_CB_RECORDS,     /* emulation cmdstate: per command buffer records (pool, level, begin flags, the emulations' scratch) */
    PC_CB_COMPUTE,     /* ... the app's compute pipeline, sets, push constants and push templates (read by the BC decoder only) */
    PC_CB_GFX,         /* ... the graphics pipeline bind (read by the vertex attribute divisor emulation only) */
    PC_NULLDESC_HINTS, /* null descriptors: descriptor set -> layout map and the pipelines' shape hints (read by null writes only) */
    PC_COUNT
};

/* Once per device, at vkCreateDevice, before any layer is installed: decides which shadows have a
 * reader from the emulation flags (VKB_EMU_*) and whether the app enabled nullDescriptor. */
void vkb_percall_device_init(vkb_srv_table *t, uint32_t emu, int app_null_descriptor);
void vkb_percall_device_destroy(vkb_srv_table *t);

/* Is the shadow `id` kept on this device? (Everything is kept when VKBRIDGE_PERCALL_GATING=0.) */
int vkb_percall_need(const vkb_srv_table *t, int id);

/* 1 when the shadows are gated by readers on this device (VKBRIDGE_PERCALL_GATING on) */
int vkb_percall_gating_on(const vkb_srv_table *t);

/* Called by the reader of a gated shadow when it finds the shadow off: counts, logs the first few,
 * and aborts under VKBRIDGE_PERCALL_STRICT=1 (host tests). */
void vkb_percall_read_off(const vkb_srv_table *t, int id, const char *where);

/* VkPhysicalDeviceRobustness2Features::nullDescriptor in a vkCreateDevice pNext chain */
int vkb_percall_app_null_descriptor(const void *pnext);

/* Total reads of gated-off shadows so far (tests, the report) */
uint64_t vkb_percall_violations(void);

#endif
