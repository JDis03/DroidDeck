/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * inline_corpus: the descriptor-parameter inlining pass (server/spirv_inline.c) on tests/inline/*.spv (issue #95, Huawei's BiSheng compiler).
 *   inline_corpus <desc_fn.spv> <no_desc_fn.spv> [outdir]
 *   desc_fn      functions taking a sampler2D (one with a loop and a local, one calling another, one with three returns, calls in a selection
 *                header, in a loop body): rewritten; no OpFunctionCall to a function with a descriptor parameter is left, those functions are
 *                gone, every other function stays; the id bound grew; the module parses; the result is deterministic and a second pass has
 *                nothing to do (0);
 *   no_desc_fn   a function without a descriptor parameter: 0, nothing changed.
 * outdir/desc_fn.inl.spv is written for spirv-val and the picture test (host/inline_test.sh). One line per check, "OK: ..." / "FAILED: ..." last.
 */
#include "spirv_edit.h"
#include "spirv_inline.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
static void check(int ok, const char *name, const char *what)
{
    checks++;
    if (!ok) fails++;
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", name, what);
}

static uint32_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *b = malloc((size_t)sz);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

/* functions taking a pointer-to-UniformConstant parameter, and calls to such */
static void census(const spv_mod *m, unsigned *funcs_desc, unsigned *calls_desc, unsigned *funcs)
{
    *funcs_desc = *calls_desc = *funcs = 0;
    uint32_t ids[64];
    unsigned n = 0;
    for (uint32_t i = 0; i < m->count; i++) {
        if (m->ins[i].op != SpvOpFunction) continue;
        (*funcs)++;
        for (uint32_t j = i + 1; j < m->count && m->ins[j].op == SpvOpFunctionParameter; j++) {
            int d = spv_find_def(m, m->ins[j].w[0]);
            if (d >= 0 && m->ins[d].op == SpvOpTypePointer && m->ins[d].w[1] == 0) {
                (*funcs_desc)++;
                if (n < 64) ids[n++] = m->ins[i].w[1];
                break;
            }
        }
    }
    for (uint32_t i = 0; i < m->count; i++)
        if (m->ins[i].op == 57)
            for (unsigned k = 0; k < n; k++)
                if (m->ins[i].w[2] == ids[k]) (*calls_desc)++;
}

int main(int argc, char **argv)
{
    if (argc < 3) { printf("FAILED: usage\n"); return 1; }
    size_t sz = 0, sz2 = 0;
    uint32_t *a = slurp(argv[1], &sz), *b = slurp(argv[2], &sz2);
    if (!a || !b) { printf("FAILED: cannot read the modules\n"); return 1; }

    spv_mod m;
    spv_parse(&m, a, sz);
    unsigned fd0, cd0, f0;
    census(&m, &fd0, &cd0, &f0);
    spv_free(&m);
    char t[200];
    snprintf(t, sizeof(t), "the module has %u functions, %u of them take a descriptor, %u calls to those", f0, fd0, cd0);
    check(fd0 >= 4 && cd0 >= 6, "desc_fn", t);

    uint32_t *out = NULL, *out2 = NULL;
    size_t osz = 0, osz2 = 0;
    unsigned calls = 0, funcs = 0, c2 = 0, fn2 = 0;
    const char *why = NULL;
    int r = vkb_spv_inline(a, sz, &out, &osz, &calls, &funcs, &why);
    snprintf(t, sizeof(t), "result %d (want 1), %u call(s) inlined, %u function(s) dropped%s%s", r, calls, funcs, why ? ", " : "", why ? why : "");
    check(r == 1 && calls >= cd0 && funcs == fd0, "desc_fn", t);
    if (r == 1) {
        spv_parse(&m, out, osz);
        unsigned fd, cd, f;
        census(&m, &fd, &cd, &f);
        snprintf(t, sizeof(t), "left: %u function(s) with a descriptor parameter, %u call(s) to them, %u function(s) in all (was %u)", fd, cd, f, f0);
        check(fd == 0 && cd == 0 && f == f0 - fd0, "desc_fn", t);
        check(m.header[3] > a[3], "desc_fn", "the id bound grew");
        uint32_t ent = 0;
        for (uint32_t i = 0; i < m.count; i++) if (m.ins[i].op == SpvOpFunctionParameter) ent++;
        check(ent == 0, "desc_fn", "no function takes a parameter at all (the others had none)");
        spv_free(&m);
        int r2 = vkb_spv_inline(out, osz, &out2, &osz2, &c2, &fn2, &why);
        check(r2 == 0 && !out2, "desc_fn", "a second pass has nothing to do");
        uint32_t *o3 = NULL;
        size_t s3 = 0;
        unsigned c3, f3;
        vkb_spv_inline(a, sz, &o3, &s3, &c3, &f3, &why);
        check(o3 && s3 == osz && !memcmp(o3, out, osz), "desc_fn", "deterministic: the same pass twice gives the same bytes");
        free(o3);
        if (argc > 3) {
            char path[512];
            snprintf(path, sizeof(path), "%s/desc_fn.inl.spv", argv[3]);
            FILE *f = fopen(path, "wb");
            if (f) fwrite(out, 1, osz, f), fclose(f);
        }
    }
    uint32_t *o4 = NULL;
    size_t s4 = 0;
    unsigned c4, f4;
    int r4 = vkb_spv_inline(b, sz2, &o4, &s4, &c4, &f4, &why);
    check(r4 == 0 && !o4, "no_desc_fn", "a module whose functions take no descriptor: 0, untouched");
    free(out), free(out2), free(a), free(b);
    if (fails) { printf("FAILED: %d of %d checks\n", fails, checks); return 1; }
    printf("OK: %d checks\n", checks);
    return 0;
}
