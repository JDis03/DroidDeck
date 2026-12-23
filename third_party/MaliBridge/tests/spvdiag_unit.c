/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * spvdiag_unit: the terrain-split diagnostic rewrites (server/spirv_diag.c) on their own. For each case it runs the pass,
 * prints "<case> rc=<r> n=<stores or outputs>" and writes the result to <dir>/<case>.spv (the input when not rewritten), so
 * host/spvdiag_test.sh can validate and disassemble them:
 *   tesc_whole   w3tess's TCS: whole-array stores of the levels (2)
 *   tesc_elem    per-element stores through access chains, one level computed, inside a branch (6)
 *   tesc_frag    TESS_FORCE_ONE on a fragment shader: not its stage (0)
 *   fs_flat      w3tess's flat fragment shader (1 output)
 *   fs_cf        control flow, a helper function, a discard, a local, named and decorated intermediates, 2 outputs
 *   fs_depth     writes FragDepth: left alone (-2)
 *   fs_tesc      TRIVIAL_FS on a TCS: not its stage (0)
 */
#include "spirv_diag.h"

#include <stdio.h>
#include <stdlib.h>

static const uint32_t tesc_whole[] = {
#include "w3tess_tesc.inc"
};
static const uint32_t tesc_elem[] = {
#include "spvdiag_tesc_elem.inc"
};
static const uint32_t fs_flat[] = {
#include "w3tess_frag.inc"
};
static const uint32_t fs_cf[] = {
#include "spvdiag_frag_cf.inc"
};
static const uint32_t fs_depth[] = {
#include "spvdiag_frag_depth.inc"
};

static void one(const char *dir, const char *name, int fs, const uint32_t *code, size_t bytes)
{
    uint32_t *o = NULL;
    size_t nb = 0;
    int n = 0;
    int r = fs ? vkb_spv_trivial_fs(code, bytes, &o, &nb, &n) : vkb_spv_tess_force_one(code, bytes, &o, &nb, &n);
    printf("%s rc=%d n=%d\n", name, r, n);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.spv", dir, name);
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(r == 1 ? o : code, 1, r == 1 ? nb : bytes, f);
        fclose(f);
    }
    free(o);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    one(dir, "tesc_whole", 0, tesc_whole, sizeof(tesc_whole));
    one(dir, "tesc_elem", 0, tesc_elem, sizeof(tesc_elem));
    one(dir, "tesc_frag", 0, fs_flat, sizeof(fs_flat));
    one(dir, "fs_flat", 1, fs_flat, sizeof(fs_flat));
    one(dir, "fs_cf", 1, fs_cf, sizeof(fs_cf));
    one(dir, "fs_depth", 1, fs_depth, sizeof(fs_depth));
    one(dir, "fs_tesc", 1, tesc_whole, sizeof(tesc_whole));
    return 0;
}
