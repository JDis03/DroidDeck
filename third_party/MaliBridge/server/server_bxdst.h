/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * server_bxdst.c: the bridge's own catch-all barriers given their exact destination, and a log-only barrier census.
 * See the .c for the measurement behind it (a1bench dst-bits, 12-08).
 */
#ifndef VKB_SERVER_BXDST_H
#define VKB_SERVER_BXDST_H

#include <stdint.h>
#include <vulkan/vulkan.h>

struct vkb_srv_table;

/* census classes of a barrier's destination stages (as vkd3d's mb_barrier_exact census) */
enum { VKB_BX_C_ALL, VKB_BX_C_INPUT, VKB_BX_C_TRANSFER, VKB_BX_C_FREE, VKB_BX_C_COUNT };
/* our own barrier sites */
enum { VKB_BX_S_FBLOOP, VKB_BX_S_PV3D, VKB_BX_S_BCSINK, VKB_BX_S_DISPBAR, VKB_BX_S_WCC, VKB_BX_S_COUNT };

/* at vkCreateDevice, before the layers install (ci: what reaches the driver) */
void vkb_bx_device_init(struct vkb_srv_table *t, const VkDeviceCreateInfo *ci);
void vkb_bx_device_registered(struct vkb_srv_table *t); /* after vkb_table_register: its id known */
void vkb_bx_device_destroy(struct vkb_srv_table *t);
/* the destination our sites use in place of ALL_COMMANDS (ALL_COMMANDS itself when the switch is off or t unknown) */
VkPipelineStageFlags vkb_bx_dst(const struct vkb_srv_table *t);
int vkb_bx_census_on(uint32_t id);
int vkb_bx_class1(VkPipelineStageFlags dst);
int vkb_bx_class2(const VkDependencyInfo *di);
/* census counts (nothing when the census is off for id) */
void vkb_bx_app1(uint32_t id, VkPipelineStageFlags dst);
void vkb_bx_app1s(uint32_t id, VkPipelineStageFlags src, VkPipelineStageFlags dst); /* + the source (test seam =src) */
void vkb_bx_app2(uint32_t id, const VkDependencyInfo *di);
void vkb_bx_ours(uint32_t id, int site, VkPipelineStageFlags dst);

#endif
