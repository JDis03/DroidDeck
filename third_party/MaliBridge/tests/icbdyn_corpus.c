/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * icbdyn_corpus: the icbdyn pass (server/spirv_icbdyn.c) on our test shaders (tests/icbdyn_spv.h) and, when ICBDYN_LOP_DIR names
 * a directory holding them, on Lies of P's tone-mapping compute shader (F0_original.spv: the Mali-G925 r49p1 never finishes it)
 * and the same module with every index from integer math (F_G4a_idx_tid_and1.spv: compiles on the device). The game's module
 * is not in the repository.
 *   float  rewritten, 1 load; no dynamic uniform-array load left; bound grew; a second pass returns 0; two passes give the same bytes
 *   int    index from integer math: 0, bytes untouched (nothing allocated)
 *   n9     array of 9: 0 ("array longer than 8")
 *   ssbo   a storage buffer: 0
 *   lop    36 loads rewritten, 0 left, idempotent;  lop_intidx: 0 (36 dynamic loads, none matched)
 * ICBDYN_OUT=<dir> writes the outputs (spirv-val, lavapipe/device runs). One line per check, "OK: ..." / "FAILED: ..." last.
 */
#include "spirv_edit.h"
#include "spirv_icbdyn.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "icbdyn_spv.h"

static int fails, checks;
static void check(int ok, const char *name, const char *what)
{
    checks++;
    if (!ok) fails++;
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", name, what);
}

static void one(const char *name, const uint32_t *code, size_t size, int want, unsigned want_loads, unsigned want_any)
{
    uint32_t *out = NULL, *out2 = NULL, *out3 = NULL;
    size_t osz = 0, osz2 = 0, osz3 = 0;
    unsigned loads = 99, l2 = 99, l3 = 99, any = 99, matched = 99;
    const char *why = NULL, *w2 = NULL;
    vkb_spv_icbdyn_count(code, size, &any, &matched);
    int r = vkb_spv_icbdyn(code, size, &out, &osz, &loads, &why);
    char t[300];
    snprintf(t, sizeof(t), "result %d (want %d), loads %u (want %u), dynamic uniform-array loads %u (want %u), matched %u%s%s", r, want, loads,
             want_loads, any, want_any, matched, why ? ", " : "", why ? why : "");
    check(r == want && loads == want_loads && any == want_any && matched == (want == 1 ? want_loads : 0), name, t);
    if (r != 1) {
        check(out == NULL, name, "nothing allocated, input untouched");
        return;
    }
    spv_mod m;
    memset(&m, 0, sizeof(m));
    int parses = spv_parse(&m, out, osz) == 0;
    unsigned a2 = 99, m2 = 99;
    vkb_spv_icbdyn_count(out, osz, &a2, &m2);
    int r2 = vkb_spv_icbdyn(out, osz, &out2, &osz2, &l2, &w2);
    int r3 = vkb_spv_icbdyn(code, size, &out3, &osz3, &l3, &w2);
    snprintf(t, sizeof(t), "parses %d, bound %u -> %u, dynamic loads left %u, second pass %d, same bytes twice %d", parses, code[3], parses ? m.header[3] : 0,
             a2, r2, r3 == 1 && osz3 == osz && !memcmp(out, out3, osz));
    check(parses && m.header[3] > code[3] && a2 == 0 && r2 == 0 && r3 == 1 && osz3 == osz && !memcmp(out, out3, osz), name, t);
    spv_free(&m);
    const char *dir = getenv("ICBDYN_OUT");
    if (dir && *dir) {
        char p[600];
        snprintf(p, sizeof(p), "%s/%s.spv", dir, name);
        FILE *f = fopen(p, "wb");
        if (f) fwrite(out, 1, osz, f), fclose(f);
    }
    free(out), free(out2), free(out3);
}

static uint32_t *read_file(const char *dir, const char *name, size_t *size)
{
    char p[600];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint32_t *b = n > 20 ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) free(b), b = NULL;
    fclose(f);
    *size = (size_t)n;
    return b;
}

int main(void)
{
    one("float", icbdyn_float, sizeof(icbdyn_float), 1, 1, 1);
    one("int", icbdyn_int, sizeof(icbdyn_int), 0, 0, 1);
    one("n9", icbdyn_n9, sizeof(icbdyn_n9), 0, 0, 1);
    one("ssbo", icbdyn_ssbo, sizeof(icbdyn_ssbo), 0, 0, 0);
    one("garbage", icbdyn_float, 12, -1, 0, 0);
    const char *dir = getenv("ICBDYN_LOP_DIR");
    if (dir && *dir) {
        size_t s1 = 0, s2 = 0;
        uint32_t *lop = read_file(dir, "F0_original.spv", &s1), *li = read_file(dir, "F_G4a_idx_tid_and1.spv", &s2);
        check(lop && li, "lop", "the Lies of P modules read from ICBDYN_LOP_DIR");
        if (lop) one("lop", lop, s1, 1, 36, 36);
        if (li) one("lop_intidx", li, s2, 0, 0, 36);
        free(lop), free(li);
    } else
        printf("SKIP lop: ICBDYN_LOP_DIR not set (the game's module is not in the repository)\n");
    if (fails) printf("FAILED: %d of %d checks\n", fails, checks);
    else printf("OK: %d checks\n", checks);
    return fails != 0;
}
