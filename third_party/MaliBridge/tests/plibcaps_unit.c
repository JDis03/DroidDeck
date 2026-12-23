/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * plibcaps_unit: the shared extension list (common/vkb_caps.c, used by the out-of-process client AND the
 * in-process layer) must not carry the VK_KHR_pipeline_library stub. The stub is the client's alone
 * (client/emu.c): its refusal of library pipelines lives in the server (server_plib.c), which the layer
 * does not run, so the layer advertising the stub would be half a fix.
 * Prints "OK: ..." / "FAILED: ..." last.
 */
#include "vkb_caps.h"
#include "vkb_wire.h"

#include <stdio.h>
#include <string.h>

/* what common/vkb_caps.c calls outside itself (the logger) */
void vkb_log(int level, const char *fmt, ...) { (void)level; (void)fmt; }
int vkb_log_level(void) { return 0; }
void *vkb_arena_alloc(vkb_arena *a, size_t n) { (void)a; (void)n; return 0; }

static int has(const VkExtensionProperties *l, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(l[i].extensionName, name)) return 1;
    return 0;
}

int main(void)
{
    int fails = 0;
    vkb_pd_caps caps;
    memset(&caps, 0, sizeof(caps));
    uint32_t n = 0;
    const VkExtensionProperties *e = vkb_caps_emu_extensions(&caps, &n);
    int a = has(e, n, "VK_KHR_pipeline_library");
    printf("%s the shared emulated list has no pipeline library stub\n", a ? "FAIL" : "ok  ");
    fails += a;
    VkExtensionProperties list[64];
    memset(list, 0, sizeof(list));
    uint32_t c = vkb_caps_append_device_extensions(&caps, list, 0, 64);
    int b = has(list, c, "VK_KHR_pipeline_library");
    printf("%s the layer's list (append to an empty driver list) has no stub\n", b ? "FAIL" : "ok  ");
    fails += b;
    VkExtensionProperties own[64];
    memset(own, 0, sizeof(own));
    snprintf(own[0].extensionName, sizeof(own[0].extensionName), "VK_KHR_pipeline_library");
    own[0].specVersion = 1;
    c = vkb_caps_append_device_extensions(&caps, own, 1, 64);
    int d = 0;
    for (uint32_t i = 0; i < c; i++) d += !strcmp(own[i].extensionName, "VK_KHR_pipeline_library");
    printf("%s a driver's own entry is kept once\n", d == 1 ? "ok  " : "FAIL");
    fails += d != 1;
    printf("%s: %d failed\n", fails ? "FAILED" : "OK", fails);
    return fails != 0;
}
