/* Decoder unit test: assert lse_decode() matches the assembler's ground truth for every LSE form.
 * Ground truth (lseforms.csv) is produced by the NDK assembler, so this is a red-then-green check:
 * with the decode tables empty it fails; with lse_decode.c it passes. Runs on the x86 host (pure logic).
 *
 * Also a negative set: common non-LSE instructions must decode as NONE. */
#include "../lse_decode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *kindname(enum lse_kind k) {
    switch (k) { case LSE_NONE: return "NONE"; case LSE_LDOP: return "LDOP";
        case LSE_SWP: return "SWP"; case LSE_CAS: return "CAS"; case LSE_CASP: return "CASP"; }
    return "?";
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s lseforms.csv\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "r");
    if (!f) { perror("open"); return 2; }
    char line[512];
    if (!fgets(line, sizeof line, f)) return 2;   /* header */
    int total = 0, fail = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned word; char kind[16]; int size, A, R, Rs, Rt, Rn, opc;
        if (sscanf(line, "0x%x,%15[^,],%d,%d,%d,%d,%d,%d,%d", &word, kind, &size, &A, &R, &Rs, &Rt, &Rn, &opc) != 9)
            continue;
        total++;
        struct lse_op o; memset(&o, 0, sizeof o);
        int ok = lse_decode((uint32_t)word, &o);
        const char *asmp = strchr(line, ','); /* not used for print; keep line */
        (void)asmp;
        if (!ok) { fail++; printf("FAIL 0x%08x not decoded (want %s)\n", word, kind); continue; }
        int bad = 0;
        if (strcmp(kindname(o.kind), kind) != 0) bad = 1;
        if (o.size != size || o.A != A || o.R != R || o.Rs != Rs || o.Rt != Rt || o.Rn != Rn) bad = 1;
        if (o.kind == LSE_LDOP && o.opc != opc) bad = 1;
        if (bad) {
            fail++;
            printf("FAIL 0x%08x got {%s sz%d A%d R%d Rs%d Rt%d Rn%d opc%d} want {%s sz%d A%d R%d Rs%d Rt%d Rn%d opc%d}\n",
                   word, kindname(o.kind), o.size, o.A, o.R, o.Rs, o.Rt, o.Rn, o.opc,
                   kind, size, A, R, Rs, Rt, Rn, opc);
        }
    }
    fclose(f);

    /* Negative set: these must NOT decode as LSE. */
    uint32_t neg[] = {
        0xd503201f, /* nop */
        0xb9000041, /* str w1,[x2] */
        0xf9400020, /* ldr x0,[x1] */
        0x8b020020, /* add x0,x1,x2 */
        0xc85f7c41, /* ldxr x1,[x2] */
        0xc80afc41, /* stxr w10,x1,[x2] */
        0x885f7c41, /* ldxr w1,[x2] */
        0xd2800000, /* mov x0,#0 */
    };
    int negtotal = (int)(sizeof neg / sizeof neg[0]), negfail = 0;
    for (int i = 0; i < negtotal; i++) {
        struct lse_op o;
        if (lse_decode(neg[i], &o)) { negfail++; printf("FAIL negative 0x%08x decoded as %s\n", neg[i], kindname(o.kind)); }
    }

    printf("decode: %d/%d forms ok, negatives %d/%d ok\n", total - fail, total, negtotal - negfail, negtotal);
    return (fail || negfail) ? 1 : 0;
}
