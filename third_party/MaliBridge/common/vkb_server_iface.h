/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What the generated server handlers need from the server: the per-call context.
 */
#ifndef VKB_SERVER_IFACE_H
#define VKB_SERVER_IFACE_H

#include "vkb_wire.h"
#include "vkb_crashctx.h"

struct vkb_srv_table;
struct vkb_srv_conn;

struct vkb_srv_call {
    vkb_dec d;                     /* request */
    vkb_enc r;                     /* reply payload */
    vkb_dispatch *dt;              /* dispatch for the table named in the request */
    struct vkb_srv_table *table;   /* NULL for global commands */
    struct vkb_srv_conn *conn;
    uint32_t status;               /* reply status (VKB_ST_*) */
    int close_after[VKB_MAX_FDS];  /* server fds to close once the reply is sent */
    int nclose;
    int in_stream;                 /* replaying a command buffer stream */
};

void vkb_srv_bad_message(struct vkb_srv_call *c);
void vkb_srv_missing(struct vkb_srv_call *c, const char *name);
/* Physical-device commands of device extensions ("A|B": any of them): the driver is asked only
 * when the device has one; else the call is refused as missing, logged once (DroidDeck#165). */
int vkb_srv_pd_has_ext(struct vkb_srv_call *c, VkPhysicalDevice pd, const char *list);
/* server_instance.c: VKBRIDGE_TEST_FOREIGN_QUEUE_DEVICE (host tests only): a device that is not the call table's (fqdev_test) */
VkDevice vkb_srv_test_foreign_device(VkDevice device);
/* server_conn.c: 1 when device is the call table's device; else one line and 0 (vkGetDeviceQueue/2 answer no queue) */
int vkb_srv_call_device_ok(struct vkb_srv_call *c, VkDevice device, const char *name);
void vkb_srv_unsupported(struct vkb_srv_call *c, const char *name, const char *list);
void vkb_srv_close_after_send(struct vkb_srv_call *c, int fd);
/* VKBRIDGE_FAST_CREATE (server/server_conn.c): the create handlers' order decision before the driver, and vkCreateImage's reply tail */
void vkb_srv_fast_create_pre(struct vkb_srv_call *c, const VkImageCreateInfo *ici, const VkBufferCreateInfo *bci);
void vkb_srv_fast_view_pre(struct vkb_srv_call *c, const VkImageViewCreateInfo *ci); /* VKBRIDGE_FAST_VIEWS (server_conn.c) */
void vkb_srv_fast_create_reply(struct vkb_srv_call *c, VkDevice device, VkResult r, const VkImage *image, const VkImageCreateInfo *ci);
void vkb_srv_fast_create_reply_buffer(struct vkb_srv_call *c, VkDevice device, VkResult r, const VkBuffer *buffer);

#endif
