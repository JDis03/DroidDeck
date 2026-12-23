/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * remat_corpus: the remat pass (server/spirv_remat.c) on four modules (tests/remat_modules.inc):
 *   loopexit   a sampler and an image loaded in a loop's body, used by OpSampledImage in the break path: rewritten, 2 uses
 *              (the image and the sampler) get their own chain + load in the using block;
 *   sh2min     Silent Hill 2's crashing compute shader reduced by spirv-reduce (Mali G720 r44p1: signal 11 in
 *              vkCreateComputePipelines; the S10+): rewritten, 1 use;
 *   sameblock  load and use in one block: left as it is (0);
 *   beforeloop loaded before the loop: left as it is (0).
 * A rewritten module: every OpSampledImage's loaded image and sampler come from an OpLoad in its own block whose pointer is an
 * OpAccessChain in that block, the id bound grew, and the module parses. REMAT_OUT=<dir> writes the outputs (spirv-val,
 * device probe). One line per check, "OK: ..." / "FAILED: ..." last.
 */
#include "spirv_edit.h"
#include "spirv_remat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "remat_modules.inc"

static int fails, checks;
static void check(int ok, const char *name, const char *what)
{
    checks++;
    if (!ok) fails++;
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", name, what);
}

/* every OpSampledImage's operands loaded in its block through an access chain made in that block */
static int local_loads(const spv_mod *m)
{
    uint32_t block = 0;
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpLabel) block = i;
        if (in->op != 86 /* OpSampledImage */) continue;
        for (int k = 2; k <= 3; k++) {
            int d = spv_find_def(m, in->w[k]);
            if (d >= 0 && m->ins[d].op != SpvOpLoad) continue; /* not a loaded descriptor (sh2min's image is an OpUndef) */
            if (d < 0 || (uint32_t)d < block) return 0;
            int c = spv_find_def(m, m->ins[d].w[2]);
            if (c < 0 || (m->ins[c].op != SpvOpAccessChain && m->ins[c].op != SpvOpInBoundsAccessChain) || (uint32_t)c < block) return 0;
        }
    }
    return 1;
}

static void one(const char *name, const uint32_t *code, size_t size, int want, unsigned want_uses)
{
    uint32_t *out = NULL;
    size_t osz = 0;
    unsigned uses = 99;
    const char *why = NULL;
    int r = vkb_spv_remat(code, size, &out, &osz, &uses, &why);
    char t[200];
    snprintf(t, sizeof(t), "result %d (want %d), uses %u (want %u)%s%s", r, want, uses, want_uses, why ? ", " : "", why ? why : "");
    check(r == want && uses == want_uses, name, t);
    if (r != 1) return;
    spv_mod m;
    memset(&m, 0, sizeof(m));
    int p = spv_parse(&m, out, osz);
    check(p == 0 && m.header[3] > code[3], name, "the output parses, its id bound grew");
    check(p == 0 && local_loads(&m), name, "every OpSampledImage's image and sampler loaded through a chain in its own block");
    spv_free(&m);
    const char *dir = getenv("REMAT_OUT");
    if (dir && *dir) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s.spv", dir, name);
        FILE *f = fopen(path, "wb");
        if (f) fwrite(out, 1, osz, f), fclose(f);
    }
    free(out);
}

#define ONE(n, want, uses) one(#n, remat_##n, sizeof(remat_##n), want, uses)
int main(void)
{
    ONE(loopexit, 1, 2);
    ONE(sh2min, 1, 1);
    ONE(sameblock, 0, 0);
    ONE(beforeloop, 0, 0);
    if (fails) printf("FAILED: %d of %d checks\n", fails, checks);
    else printf("OK: %d checks\n", checks);
    return fails ? 1 : 0;
}
