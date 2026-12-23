/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * tesslevel_corpus: the tesslevel pass (server/spirv_tesslevel.c) on five modules (tests/tesslevel_modules.inc):
 *   vkd3d    a TCS in vkd3d-proton's shape (SPIR-V 1.6, Vulkan memory model): patch_main stores the tess levels through
 *            access chains, then loads, clamps (NClamp 0..64) and stores them: rewritten, 4 loads made from the copy;
 *   dxvk     a TCS in DXVK's shape as SPIR-V 1.0: whole-array stores, then 4 clamped read-backs and one whole-array load:
 *            rewritten, 5 loads; the entry point's interface unchanged (Private globals join it only from SPIR-V 1.4);
 *   copy     a tess level pointer copied (OpCopyObject) before its load: left as it is (-1);
 *   noread   The Witcher 3's TCS shape (w3tess_tesc.spvasm: stores, no read-back): left as it is (0);
 *   vertex   the vkd3d module with its entry point's execution model made Vertex: not a TCS, left as it is (0).
 * A rewritten module parses, its bound grew, no load reads a tess level output any more (vkb_spv_tesslevel_reads 0),
 * it stores to the tess level outputs as often as before and as often again to the copy.
 * Arguments: SPIR-V files (saved failed-*.spv from a device) are put through the pass too, one line each (not checks).
 * TESSLEVEL_OUT=<dir> writes the outputs (spirv-val, device probe). One line per check, "OK: ..." / "FAILED: ..." last.
 */
#include "spirv_edit.h"
#include "spirv_tesslevel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tesslevel_modules.inc"

static int fails, checks;
static void check(int ok, const char *name, const char *what)
{
    checks++;
    if (!ok) fails++;
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", name, what);
}

/* stores whose pointer is (a chain into) a variable of this storage class decorated BuiltIn TessLevelOuter/Inner, or
 * (priv) a Private variable; *iface: the entry point's interface length */
static unsigned count_stores(const spv_mod *m, int priv, unsigned *iface)
{
    uint32_t bound = m->header[3];
    unsigned char *mark = calloc(bound, 1);
    unsigned n = 0;
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpEntryPoint && iface) {
            /* model, id, name (literal string), then the interface */
            uint32_t k = 2;
            while (k < (uint32_t)in->n - 1 && memchr(&in->w[k], 0, 4) == NULL) k++;
            *iface = (unsigned)(in->n - 1) - (k + 1);
        }
        if (!priv && in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn && (in->w[2] == 11 || in->w[2] == 12))
            mark[in->w[0]] = 1;
        if (priv && in->op == SpvOpVariable && in->n >= 4 && in->w[2] == SpvStorageClassPrivate) mark[in->w[1]] = 1;
        if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 4 && in->w[2] < bound && mark[in->w[2]])
            mark[in->w[1]] = 1;
        if (in->op == SpvOpStore && in->w[0] < bound && mark[in->w[0]]) n++;
    }
    free(mark);
    return n;
}

static void save(const char *name, const uint32_t *out, size_t osz)
{
    const char *dir = getenv("TESSLEVEL_OUT");
    if (!dir || !*dir) return;
    char path[512];
    const char *base = strrchr(name, '/');
    snprintf(path, sizeof(path), "%s/%s%s", dir, base ? base + 1 : name, strstr(name, ".spv") ? "" : ".spv");
    FILE *f = fopen(path, "wb");
    if (f) fwrite(out, 1, osz, f), fclose(f);
}

static void one(const char *name, const uint32_t *code, size_t size, int want, unsigned want_loads, int iface_grows)
{
    uint32_t *out = NULL;
    size_t osz = 0;
    unsigned loads = 99;
    const char *why = NULL;
    int r = vkb_spv_tesslevel(code, size, &out, &osz, &loads, &why);
    char t[200];
    snprintf(t, sizeof(t), "result %d (want %d), loads %u (want %u)%s%s", r, want, loads, want_loads, why ? ", " : "", why ? why : "");
    check(r == want && loads == want_loads, name, t);
    check(vkb_spv_tesslevel_reads(code, size) == (want == 1), name, want == 1 ? "the input reads its tess levels back" : "reads-back test agrees");
    if (r != 1) return;
    spv_mod a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    int pa = spv_parse(&a, code, size), pb = spv_parse(&b, out, osz);
    check(pb == 0 && b.header[3] > a.header[3], name, "the output parses, its id bound grew");
    check(!vkb_spv_tesslevel_reads(out, osz), name, "no load reads a tess level output any more");
    unsigned ia = 0, ib = 0, sa = count_stores(&a, 0, &ia), sb = count_stores(&b, 0, &ib), sp = count_stores(&b, 1, NULL);
    snprintf(t, sizeof(t), "tess level stores %u -> %u, to the copy %u; interface %u -> %u", sa, sb, sp, ia, ib);
    check(pa == 0 && sa == sb && sp == sa && ib == ia + (iface_grows ? 2u : 0u), name, t);
    spv_free(&a);
    spv_free(&b);
    save(name, out, osz);
    free(out);
}

#define ONE(n, want, loads, grows) one(#n, tl_##n, sizeof(tl_##n), want, loads, grows)
int main(int argc, char **argv)
{
    ONE(vkd3d, 1, 4, 1);
    ONE(dxvk, 1, 5, 0);
    ONE(copy, -1, 0, 0);
    ONE(noread, 0, 0, 0);
    /* the vkd3d module as a vertex shader (the execution model word of its OpEntryPoint): not a TCS, left (0) */
    {
        uint32_t *vs = malloc(sizeof(tl_vkd3d));
        memcpy(vs, tl_vkd3d, sizeof(tl_vkd3d));
        for (size_t i = 5; i < sizeof(tl_vkd3d) / 4; i += vs[i] >> 16)
            if ((vs[i] & 0xffff) == SpvOpEntryPoint) vs[i + 1] = SpvExecutionModelVertex;
        uint32_t *out = NULL;
        size_t osz = 0;
        unsigned loads = 0;
        const char *why = NULL;
        int r = vkb_spv_tesslevel(vs, sizeof(tl_vkd3d), &out, &osz, &loads, &why);
        check(r == 0 && !out, "vertex", "not a TCS: left as it is (0)");
        free(vs);
    }
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        rewind(f);
        uint32_t *code = malloc(n > 0 ? (size_t)n : 4);
        size_t got = fread(code, 1, (size_t)n, f);
        fclose(f);
        uint32_t *out = NULL;
        size_t osz = 0;
        unsigned loads = 0;
        const char *why = NULL;
        int r = vkb_spv_tesslevel(code, got, &out, &osz, &loads, &why);
        printf("file %s: result %d, loads %u%s%s%s\n", argv[i], r, loads, why ? " (" : "", why ? why : "", why ? ")" : "");
        if (r == 1) {
            if (vkb_spv_tesslevel_reads(out, osz)) printf("file %s: STILL READS BACK\n", argv[i]);
            save(argv[i], out, osz);
        }
        free(out);
        free(code);
    }
    if (fails) printf("FAILED: %d of %d checks\n", fails, checks);
    else printf("OK: %d checks\n", checks);
    return fails ? 1 : 0;
}
