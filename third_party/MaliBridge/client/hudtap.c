/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * HUD tap, client side (frame warp v2 route B, dev only; server_hudtap.c). vkd3d's mb_hud_tap names its slot images
 * 'mbhud:S|F:<k>:<layout>:<w>:<h>:<vkformat>' and labels each tap 'mbhud:tap:<k>:<serial>' after its copies. Debug-utils calls stay
 * local no-ops, except these two, and only when the server said it takes them (vkb_server_pd_info.hud_tap; an older server: 0,
 * nothing is sent): a name -> vkbHudSlot at once; a label -> remembered on the command buffer, and vkbHudTap goes right after the
 * vkQueueSubmit that carries the buffer (on the same connection, so after the submit).
 */
#include "vkb_client.h"
#include "gen/vkb_client_gen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_on;

void vkb_hudtap_server(uint32_t on)
{
    if (on && !g_on) VKB_INFO("hud tap: the server takes it (frame warp v2 route B, dev); vkd3d's slot names and tap labels are sent");
    g_on = on;
}

int vkb_hudtap_on(void)
{
    return g_on != 0;
}

void vkb_hudtap_name(VkDevice device, const VkDebugUtilsObjectNameInfoEXT *n)
{
    char role;
    unsigned k, layout, w, h, fmt;
    if (!g_on || !n || n->objectType != VK_OBJECT_TYPE_IMAGE || !n->pObjectName || strncmp(n->pObjectName, "mbhud:", 6)) return;
    if (sscanf(n->pObjectName, "mbhud:%c:%u:%u:%u:%u:%u", &role, &k, &layout, &w, &h, &fmt) != 6 || (role != 'S' && role != 'F')) return;
    vkb_call c;
    vkb_call_begin(&c, VKB_CMD_vkbHudSlot, vkb_table_of((const void *)device));
    vkb_enc_u64(&c.e, vkb_remote((const void *)device));
    vkb_enc_u64(&c.e, n->objectHandle);
    vkb_enc_u32(&c.e, role == 'F');
    vkb_enc_u32(&c.e, k);
    vkb_enc_u32(&c.e, layout);
    vkb_enc_u32(&c.e, fmt);
    vkb_enc_u32(&c.e, w);
    vkb_enc_u32(&c.e, h);
    vkb_call_exec_async(&c);
}

void vkb_hudtap_label(VkCommandBuffer commandBuffer, const VkDebugUtilsLabelEXT *l)
{
    unsigned k;
    unsigned long long serial;
    if (!g_on || !l || !l->pLabelName || strncmp(l->pLabelName, "mbhud:tap:", 10)) return;
    if (sscanf(l->pLabelName, "mbhud:tap:%u:%llu", &k, &serial) != 2) return;
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    cb->hud_k = k, cb->hud_serial = serial, cb->hud_tap = 1;
}

static void tap_send(VkQueue queue, VkCommandBuffer commandBuffer)
{
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    if (!cb || !cb->hud_tap) return;
    vkb_queue *q = (vkb_queue *)queue;
    vkb_call c;
    vkb_call_begin(&c, VKB_CMD_vkbHudTap, vkb_table_of((const void *)q->device));
    vkb_enc_u64(&c.e, vkb_remote((const void *)q->device));
    vkb_enc_u64(&c.e, vkb_remote((const void *)queue));
    vkb_enc_u32(&c.e, q->family);
    vkb_enc_u32(&c.e, cb->hud_k);
    vkb_enc_u64(&c.e, cb->hud_serial);
    vkb_call_exec_async(&c);
}

void vkb_hudtap_submit(VkQueue queue, uint32_t n, const VkSubmitInfo *s)
{
    if (!g_on) return;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t k = 0; k < s[i].commandBufferCount; k++) tap_send(queue, s[i].pCommandBuffers[k]);
}

void vkb_hudtap_submit2(VkQueue queue, uint32_t n, const VkSubmitInfo2 *s)
{
    if (!g_on) return;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t k = 0; k < s[i].commandBufferInfoCount; k++) tap_send(queue, s[i].pCommandBufferInfos[k].commandBuffer);
}
