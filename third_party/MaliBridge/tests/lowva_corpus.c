/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * lowva_corpus: the re8va pass (spirv_lowva.c) over SPIR-V files, for host/re8va_test.sh's spirv-val step.
 *   lowva_corpus <out dir> <file.spv>...
 * Per file and mode (count, guard): the pass's result, its stats, <out dir>/<name>.<mode>.spv when rewritten; the
 * same input twice must give the same bytes ("deterministic"), and the pass over its own output in count mode
 * must test the same writes again (the counter's own atomic is through a raw address too: one more per write).
 * Prints one line per file and mode, "OK: N file(s)" last (or "FAIL: ...").
 */
#include "spirv_lowva.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t *load(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *b = n > 0 ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) free(b), b = NULL;
    fclose(f);
    *size = (size_t)n;
    return b;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        printf("FAIL: usage: lowva_corpus <out dir> <file.spv>...\n");
        return 1;
    }
    int bad = 0, files = 0;
    for (int i = 2; i < argc; i++) {
        size_t size;
        uint32_t *code = load(argv[i], &size);
        if (!code) {
            printf("FAIL: %s not read\n", argv[i]);
            return 1;
        }
        files++;
        const char *base = strrchr(argv[i], '/');
        base = base ? base + 1 : argv[i];
        unsigned writes = vkb_spv_lowva_writes(code, size);
        for (int guard = 0; guard < 2; guard++) {
            uint32_t *out = NULL, *out2 = NULL;
            size_t os = 0, os2 = 0;
            vkb_lowva_stats st, st2;
            const char *why = NULL, *why2 = NULL;
            int r = vkb_spv_lowva(code, size, 0x10000ull, 0x100000ull, guard, 1, &out, &os, &st, &why);
            int r2 = vkb_spv_lowva(code, size, 0x10000ull, 0x100000ull, guard, 1, &out2, &os2, &st2, &why2);
            int det = r == r2 && os == os2 && (!out || !memcmp(out, out2, os));
            printf("%s %s: %d writes, result %d%s%s, %u store(s) %u atomic(s) %u copy(ies) %u left, %s\n", base, guard ? "guard" : "count",
                   writes, r, why ? " " : "", why ? why : "", st.stores, st.atomics, st.copies, st.left,
                   det ? "deterministic" : "NOT deterministic");
            if (!det) bad++;
            if (r == 1) {
                char path[1024];
                snprintf(path, sizeof(path), "%s/%s.%s.spv", argv[1], base, guard ? "guard" : "count");
                FILE *f = fopen(path, "wb");
                if (!f || fwrite(out, 1, os, f) != os) bad++;
                if (f) fclose(f);
                unsigned again = vkb_spv_lowva_writes(out, os);
                if (again != writes + st.stores + st.atomics + st.copies) {
                    printf("  FAIL: the output has %u raw-address writes, %u expected\n", again, writes + st.stores + st.atomics + st.copies);
                    bad++;
                }
            }
            free(out);
            free(out2);
        }
        free(code);
    }
    if (bad) printf("FAIL: %d problem(s) in %d file(s)\n", bad, files);
    else printf("OK: %d file(s)\n", files);
    return bad != 0;
}
