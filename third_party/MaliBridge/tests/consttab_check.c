/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * consttab_check [<dir>]: PV-10's pass (server/spirv_consttab.c) over every module of server/bc_spv.h, and its red test.
 *  - every converter module is either rewritten or untouched, never an error; a rewritten one is rewritten again to
 *    nothing (idempotent); with <dir>, each rewritten module is written there (<name>.spv) for spirv-val;
 *  - the red test, host form: tests/consttab_probe4.comp (the Pixel probe whose const table read wrong from entry 124
 *    under robust buffer access, PowerVR DXT-48-1536) has exactly one Function array stored from a constant before the
 *    pass and none after, one more Private variable, and the access into it retyped to a Private pointer.
 * The list of modules comes from bc_spv.h at build time (consttab_mods.inc, host/Makefile). Exit 0 when all hold.
 */
#include "../server/bc_spv.h"
#include "../server/spirv_consttab.h"
#include "consttab_mods.inc"
#include "consttab_probe4.inc"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Variables of a storage class whose pointee is an array (Function: 7, Private: 6), and of those Function ones, how many
 * are constant tables: stored from an OpConstantComposite and never written through an element (accumulators such as
 * BC7's 'vec3 sum[3]' start from a constant and are then written: they are not tables and stay) */
static void count_vars(const uint32_t *w, size_t words, unsigned *func_arr, unsigned *func_const, unsigned *priv)
{
    static uint32_t ptr_arr[1 << 16]; /* pointer type id -> 1 when it points at an array */
    static uint8_t is_arr[1 << 16], is_cc[1 << 16], fvar[1 << 16], written[1 << 16];
    static uint32_t chain_root[1 << 16];
    memset(ptr_arr, 0, sizeof(ptr_arr)), memset(is_arr, 0, sizeof(is_arr)), memset(is_cc, 0, sizeof(is_cc)), memset(fvar, 0, sizeof(fvar));
    memset(written, 0, sizeof(written)), memset(chain_root, 0, sizeof(chain_root));
    *func_arr = *func_const = *priv = 0;
    for (size_t i = 5; i < words;) {
        uint32_t op = w[i] & 0xffff, n = w[i] >> 16;
        if (!n) break;
        if (op == 28 && w[i + 1] < (1 << 16)) is_arr[w[i + 1]] = 1;                                         /* OpTypeArray */
        if (op == 44 && w[i + 2] < (1 << 16)) is_cc[w[i + 2]] = 1;                                          /* OpConstantComposite */
        if (op == 32 && w[i + 1] < (1 << 16) && w[i + 3] < (1 << 16)) ptr_arr[w[i + 1]] = is_arr[w[i + 3]]; /* OpTypePointer */
        if (op == 59 && w[i + 1] < (1 << 16) && ptr_arr[w[i + 1]]) {                                        /* OpVariable */
            if (w[i + 3] == 7 && w[i + 2] < (1 << 16)) (*func_arr)++, fvar[w[i + 2]] = 1;
            if (w[i + 3] == 6) (*priv)++;
        }
        if ((op == 65 || op == 66) && w[i + 2] < (1 << 16) && w[i + 3] < (1 << 16)) { /* OpAccessChain into a Function array */
            uint32_t r = fvar[w[i + 3]] ? w[i + 3] : chain_root[w[i + 3]];
            if (r) chain_root[w[i + 2]] = r;
        }
        if (op == 62 && w[i + 1] < (1 << 16) && w[i + 2] < (1 << 16)) { /* OpStore */
            if (fvar[w[i + 1]] && is_cc[w[i + 2]]) fvar[w[i + 1]] = 2;
            else if (fvar[w[i + 1]]) written[w[i + 1]] = 1;
            if (chain_root[w[i + 1]]) written[chain_root[w[i + 1]]] = 1;
        }
        i += n;
    }
    for (uint32_t id = 0; id < (1 << 16); id++)
        if (fvar[id] == 2 && !written[id]) (*func_const)++;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : NULL;
    int bad = 0;
    unsigned rewritten = 0, untouched = 0, vars = 0;
    for (size_t i = 0; i < sizeof(consttab_mods) / sizeof(consttab_mods[0]); i++) {
        uint32_t *o, *o2;
        size_t os, os2;
        vkb_consttab_stats st, st2;
        const char *why = NULL;
        int r = vkb_spv_consttab(consttab_mods[i].code, consttab_mods[i].size, &o, &os, &st, &why);
        if (r < 0) {
            printf("FAIL %s: %s\n", consttab_mods[i].name, why ? why : "?");
            bad++;
            continue;
        }
        if (r == 0) {
            untouched++;
            continue;
        }
        rewritten++, vars += st.vars;
        if (vkb_spv_consttab(o, os, &o2, &os2, &st2, &why) != 0) {
            printf("FAIL %s: a second pass changed it again (not idempotent)\n", consttab_mods[i].name);
            bad++;
        }
        unsigned fa, fc, pv;
        count_vars(o, os / 4, &fa, &fc, &pv);
        if (fc) {
            printf("FAIL %s: %u constant-stored Function array(s) left after the pass\n", consttab_mods[i].name, fc);
            bad++;
        }
        if (dir) {
            char p[512];
            snprintf(p, sizeof(p), "%s/%s.spv", dir, consttab_mods[i].name);
            FILE *f = fopen(p, "wb");
            if (!f || fwrite(o, 1, os, f) != os) {
                printf("FAIL cannot write %s\n", p);
                bad++;
            }
            if (f) fclose(f);
        }
        free(o);
    }
    printf("converters: %u rewritten (%u tables to Private), %u untouched, of %zu modules\n", rewritten, vars, untouched,
           sizeof(consttab_mods) / sizeof(consttab_mods[0]));
    if (!rewritten) {
        printf("FAIL no converter module had a table to move (the BC6H ones must)\n");
        bad++;
    }
    /* red test, host form */
    unsigned fa0, fc0, pv0, fa1, fc1, pv1;
    count_vars(consttab_probe4, sizeof(consttab_probe4) / 4, &fa0, &fc0, &pv0);
    uint32_t *o;
    size_t os;
    vkb_consttab_stats st;
    const char *why = NULL;
    int r = vkb_spv_consttab(consttab_probe4, sizeof(consttab_probe4), &o, &os, &st, &why);
    if (r > 0) count_vars(o, os / 4, &fa1, &fc1, &pv1);
    else fa1 = fc1 = pv1 = 0;
    printf("probe4: before %u const-stored Function array(s), %u Private; after %u, %u (%u access chain(s) retyped)\n", fc0, pv0, fc1, pv1, st.chains);
    if (r <= 0 || fc0 != 1 || fc1 != 0 || pv1 != pv0 + 1 || st.chains != 1) {
        printf("FAIL probe4: the const control was not moved to Private\n");
        bad++;
    }
    if (r > 0 && dir) {
        char p[512];
        snprintf(p, sizeof(p), "%s/consttab_probe4.spv", dir);
        FILE *f = fopen(p, "wb");
        if (f) fwrite(o, 1, os, f), fclose(f);
    }
    if (r > 0) free(o);
    printf("%s\n", bad ? "FAILED" : "OK");
    return bad ? 1 : 0;
}
