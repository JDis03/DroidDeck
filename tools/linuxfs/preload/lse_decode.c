/* See lse_decode.h. Own implementation from the ARM ARM instruction encodings. */
#include "lse_decode.h"

static inline unsigned bits(uint32_t x, int hi, int lo) {
    return (x >> lo) & ((1u << (hi - lo + 1)) - 1u);
}

int lse_decode(uint32_t insn, struct lse_op *o) {
    unsigned size2 = bits(insn, 31, 30);

    /* --- Atomic memory operations: LD<op>/ST<op> and SWP ---
     * size(2) 1 1 1 0 0 0 A R 1 Rs(5) o3(1) opc(3) 0 0 Rn(5) Rt(5)
     * bits[29:24]=111000, bit21=1, bits[11:10]=00 */
    if (bits(insn, 29, 24) == 0x38 /*111000b*/ && bits(insn, 21, 21) == 1 && bits(insn, 11, 10) == 0) {
        unsigned A = bits(insn, 23, 23), R = bits(insn, 22, 22);
        unsigned Rs = bits(insn, 20, 16), o3 = bits(insn, 15, 15), opc = bits(insn, 14, 12);
        unsigned Rn = bits(insn, 9, 5), Rt = bits(insn, 4, 0);
        o->size = 1 << size2; o->A = (int)A; o->R = (int)R;
        o->Rs = (int)Rs; o->Rt = (int)Rt; o->Rn = (int)Rn;
        if (o3 == 0 && opc <= 7) {            /* LD<op>/ST<op> */
            o->kind = LSE_LDOP; o->opc = (int)opc; return 1;
        }
        if (o3 == 1 && opc == 0) {            /* SWP */
            o->kind = LSE_SWP; o->opc = 0; return 1;
        }
        return 0;
    }

    /* --- CAS/CASB/CASH (compare and swap, single) ---
     * size(2) 0 0 1 0 0 0 1 L 1 Rs(5) o0(1) 1 1 1 1 1 Rn(5) Rt(5)
     * bits[29:23]=0010001, bit21=1, bits[14:10]=11111 */
    if (bits(insn, 29, 23) == 0x11 /*0010001b*/ && bits(insn, 21, 21) == 1 && bits(insn, 14, 10) == 0x1f) {
        /* For CAS/CASP the acquire bit is bit22 and the release bit is bit15 (verified against the
         * assembler's output for casa/casl/casal and their CASP forms). */
        unsigned acq = bits(insn, 22, 22), rel = bits(insn, 15, 15), Rs = bits(insn, 20, 16);
        unsigned Rn = bits(insn, 9, 5), Rt = bits(insn, 4, 0);
        o->kind = LSE_CAS; o->size = 1 << size2;
        o->A = (int)acq; o->R = (int)rel;
        o->Rs = (int)Rs; o->Rt = (int)Rt; o->Rn = (int)Rn; o->opc = 0;
        return 1;
    }

    /* --- CASP (compare and swap pair) ---
     * 0 sz(1) 0 0 1 0 0 0 0 L 1 Rs(5) o0(1) 1 1 1 1 1 Rn(5) Rt(5)
     * bit31=0, bits[29:23]=0010000, bit21=1, bits[14:10]=11111 */
    if (bits(insn, 31, 31) == 0 && bits(insn, 29, 23) == 0x10 /*0010000b*/ &&
        bits(insn, 21, 21) == 1 && bits(insn, 14, 10) == 0x1f) {
        unsigned sz = bits(insn, 30, 30);
        unsigned acq = bits(insn, 22, 22), rel = bits(insn, 15, 15), Rs = bits(insn, 20, 16);
        unsigned Rn = bits(insn, 9, 5), Rt = bits(insn, 4, 0);
        /* Rs and Rt must be even for a legal CASP. */
        if ((Rs & 1) || (Rt & 1)) return 0;
        o->kind = LSE_CASP; o->size = sz ? 8 : 4;
        o->A = (int)acq; o->R = (int)rel;
        o->Rs = (int)Rs; o->Rt = (int)Rt; o->Rn = (int)Rn; o->opc = 0;
        return 1;
    }

    return 0;
}
