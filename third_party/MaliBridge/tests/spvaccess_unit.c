/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * spvaccess_unit (RE Village flicker, server/spirv_access.h): hangdisp_check's compute shader (tests/hangdisp.comp) reads a readonly storage
 * buffer array at set 1 binding 2 and only stores to set 0 binding 0: (1,2) = read, (0,0) = written, nothing else. Extra arguments:
 * SPIR-V files to print (a module per line: 'set.binding=R|W|RW|-'). Prints "OK: n checks" / "FAILED: ...".
 */
#include "spirv_access.h"

#include <stdio.h>

static const uint32_t hang[] = {
#include "hangdisp_comp.inc"
};

static int fails, checks;
static void check(int ok, const char *what)
{
    checks++;
    if (!ok) fails++;
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static void show(const char *name, const uint32_t *w, size_t size)
{
    uint32_t p[16];
    uint8_t a[16];
    uint32_t n = vkb_spv_binding_access(w, size, p, a, 16);
    printf("%s:", name);
    for (uint32_t i = 0; i < n; i++)
        printf(" %u.%u=%s", p[i] >> 16, p[i] & 0xffff, a[i] == 3 ? "RW" : a[i] == 2 ? "W" : a[i] == 1 ? "R" : "-");
    printf("\n");
}

int main(int argc, char **argv)
{
    uint32_t p[16];
    uint8_t a[16];
    uint32_t n = vkb_spv_binding_access(hang, sizeof(hang), p, a, 16);
    int r12 = -1, w00 = -1;
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == (1u << 16 | 2)) r12 = a[i];
        if (p[i] == 0) w00 = a[i];
    }
    check(n == 2, "hangdisp: 2 declared pairs");
    check(r12 == 1, "hangdisp: set 1 binding 2 read only");
    check(w00 == 2, "hangdisp: set 0 binding 0 written only");
    uint32_t bad[6] = {0x07230203, 0x00010000, 0, 0, 0, 0};
    check(vkb_spv_binding_access(bad, sizeof(bad), p, a, 16) == 0, "bound 0: none");
    show("hangdisp", hang, sizeof(hang));
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        static uint32_t buf[1 << 20];
        size_t sz = f ? fread(buf, 1, sizeof(buf), f) : 0;
        if (f) fclose(f);
        show(argv[i], buf, sz);
    }
    if (fails) printf("FAILED: %d of %d checks\n", fails, checks);
    else printf("OK: %d checks\n", checks);
    return fails != 0;
}
