/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * shapekey_unit (RE Village flicker, server/spirv_shapekey.h): the k- key of a module stays when only result ids, global declarations
 * (a capability, a constant) change, and moves when a function body or the workgroup shape does. Prints the keys of drawsig_check's
 * two compute modules ('keys k-<1> k-<2>') for host/re8flk_test.sh, then "OK: n checks" / "FAILED: ...".
 */
#include "spirv_shapekey.h"

#include <stdio.h>
#include <string.h>

/* drawsig_check's: void main() {} with local_size 1,1,1 / 2,1,1 */
static const uint32_t a[] = {0x07230203, 0x00010000, 0, 6,          0,          0x00020011, 1,          0x0003000e, 0,          1,
                             0x0005000f, 5,          4, 0x6e69616d, 0,          0x00060010, 4,          17,         1,          1,
                             1,          0x00020013, 2, 0x00030021, 3,          2,          0x00050036, 2,          4,          0,
                             3,          0x000200f8, 5, 0x000100fd, 0x00010038};
static const uint32_t b[] = {0x07230203, 0x00010000, 0, 6,          0,          0x00020011, 1,          0x0003000e, 0,          1,
                             0x0005000f, 5,          4, 0x6e69616d, 0,          0x00060010, 4,          17,         2,          1,
                             1,          0x00020013, 2, 0x00030021, 3,          2,          0x00050036, 2,          4,          0,
                             3,          0x000200f8, 5, 0x000100fd, 0x00010038};
/* a with every id moved up by 10 (bound 16), an extra OpCapability Float16 (9) and an extra OpTypeInt 32 0 (id 20): what another
 * GPU's feature set or code generator's numbering changes outside the function */
static const uint32_t a_ids[] = {0x07230203, 0x00010000, 0, 21,         0,          0x00020011, 1,          0x00020011, 9,
                                 0x0003000e, 0,          1, 0x0005000f, 5,          14,         0x6e69616d, 0,          0x00060010,
                                 14,         17,         1, 1,          1,          0x00040015, 20,         32,         0,
                                 0x00020013, 12,         0x00030021, 13, 12,        0x00050036, 12,         14,         0,
                                 13,         0x000200f8, 15, 0x000100fd, 0x00010038};
/* a with one more instruction in the body (OpNop before OpReturn) */
static const uint32_t a_body[] = {0x07230203, 0x00010000, 0, 6,          0,          0x00020011, 1,          0x0003000e, 0,          1,
                                  0x0005000f, 5,          4, 0x6e69616d, 0,          0x00060010, 4,          17,         1,          1,
                                  1,          0x00020013, 2, 0x00030021, 3,          2,          0x00050036, 2,          4,          0,
                                  3,          0x000200f8, 5, 0x00010000, 0x000100fd, 0x00010038};

static int fails, checks;
static void check(int ok, const char *what)
{
    checks++;
    if (!ok) fails++, printf("  FAIL %s\n", what);
    else printf("  ok   %s\n", what);
}

int main(void)
{
    uint64_t ka = vkb_spv_shape_key(a, sizeof(a)), kb = vkb_spv_shape_key(b, sizeof(b));
    uint64_t ki = vkb_spv_shape_key(a_ids, sizeof(a_ids)), kbody = vkb_spv_shape_key(a_body, sizeof(a_body));
    check(ka && kb && ki && kbody, "every module keyed (not 0)");
    check(memcmp(a, a_ids, sizeof(a)) != 0 && ka == ki, "ids moved + a capability + a type added: same key");
    check(ka != kb, "workgroup 1,1,1 vs 2,1,1: different keys");
    check(ka != kbody, "one more instruction in the body: different key");
    uint32_t bad[8] = {0x07230203, 0x00010000, 0, 6, 0, 0x00050036, 2, 4};
    check(vkb_spv_shape_key(bad, sizeof(bad)) == 0, "a cut instruction: 0 (not keyed)");
    check(vkb_spv_shape_key(a, 16) == 0, "shorter than a header: 0");
    printf("keys k-%016llx k-%016llx\n", (unsigned long long)ka, (unsigned long long)kb);
    if (fails) printf("FAILED: %d of %d checks\n", fails, checks);
    else printf("OK: %d checks\n", checks);
    return fails != 0;
}
