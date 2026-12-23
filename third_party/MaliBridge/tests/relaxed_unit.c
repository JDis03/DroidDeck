/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * relaxed_unit: VKBRIDGE_STRIP_RELAXED (server_relaxed.h): every RelaxedPrecision decoration (OpDecorate / OpMemberDecorate
 * with decoration 0) leaves a module; nothing else changes. vkd3d-proton turns DXIL min16 types into 32-bit math decorated
 * RelaxedPrecision on Mali (minStorageBufferOffsetAlignment 64 > 16: no native 16-bit ops, RIVALFULL F3), and the G925
 * compiler is free to run those in fp16 (W3 stacked build lever e). Input: a glslc mediump fragment shader (7 decorations).
 * Prints "OK ..." / "FAIL ..." and writes the stripped module to argv[1] (host/relaxed_test.sh runs spirv-val on it).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server_relaxed.h"

static const uint32_t spv[] = {
#include "relaxed_frag.inc"
};

static unsigned count(const uint32_t *w, size_t n, unsigned *insts)
{
    unsigned r = 0, k = 0;
    for (size_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 9999;
        if ((op == 71 && len >= 3 && w[i + 2] == 0) || (op == 72 && len >= 4 && w[i + 3] == 0)) r++;
        k++;
        i += len;
    }
    *insts = k;
    return r;
}

int main(int argc, char **argv)
{
    size_t n = sizeof(spv) / 4;
    uint32_t *w = malloc(sizeof(spv));
    memcpy(w, spv, sizeof(spv));
    unsigned i0, i1, before = count(w, n, &i0);
    uint32_t dropped = 0;
    size_t m = vkb_relaxed_strip(w, n, &dropped);
    unsigned after = count(w, m, &i1);
    printf("before: %u RelaxedPrecision in %u instructions (%zu words); after: %u in %u instructions (%zu words), dropped %u\n", before,
           i0, n, after, i1, m, dropped);
    int ok = before == 7 && after == 0 && dropped == 7 && i1 == i0 - 7 && m < n && w[0] == 0x07230203u;
    if (argc > 1) {
        FILE *f = fopen(argv[1], "wb");
        if (f) { fwrite(w, 4, m, f); fclose(f); }
    }
    printf(ok ? "OK: every RelaxedPrecision decoration gone, the rest whole\n" : "FAIL: the module still has them or lost more\n");
    return ok ? 0 : 1;
}
