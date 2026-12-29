/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Image views on the fast-create path (VKBRIDGE_FAST_VIEWS=1 in the guest; off by default).
 * A view was a plain synchronous request: the thread wrote the process's whole async queue on its own socket first and the server
 * replayed it before reading the view. The 12-10 log mining (2,481 thread lines, current builds): 1.12 ms a view on the client,
 * 0.13 ms on the server - and the views sit on frame threads in play (W3 DX11 on a Mali-G925 tablet: the render thread 0.6-0.8 s of
 * every 10 s; RE4 on a G720 tablet, CPU-bound: dxvk-cs 1.2 s). An image create on the fast-create path pays 0.10 ms outside the server.
 * So with the switch a view goes as a fast create does (VKB_F_FAST_CREATE: the queue to the flusher's connection, the view alone); the
 * server runs it ahead of the queue only when its image's memory bind has already run there (server_fastview.c: Mali puts the image's
 * GPU address into the view when it is made, so a view before its bind would point at nothing), else it waits for the queue as before.
 */
#include "vkb_client.h"
#include "gen/vkb_client_gen.h"

#include <stdlib.h>
#include <string.h>

static int fast_views_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_FAST_VIEWS");
        v = e && !strcmp(e, "1");
        if (v) vkb_log_info_always("fast views: on: image views go as fast creates, ahead of queued work where their image's bind has run "
                                   "(VKBRIDGE_FAST_VIEWS=1; off by default)");
    }
    return v;
}

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkCreateImageView(VkDevice device, const VkImageViewCreateInfo *pCreateInfo,
                                                       const VkAllocationCallbacks *pAllocator, VkImageView *pView)
{
    if (fast_views_on()) vkb_call_fast_next(VKB_F_FAST_CREATE);
    return vkb_wire_vkCreateImageView(device, pCreateInfo, pAllocator, pView);
}
