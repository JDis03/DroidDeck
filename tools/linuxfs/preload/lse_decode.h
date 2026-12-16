/* LSE (ARMv8.1 Large System Extensions) atomic instruction decoder.
 * Own implementation from the ARM Architecture Reference Manual encodings (C6.2 "Atomic memory operations",
 * CAS/CASP, SWP). Not copied from DroidDeck PR #2309, LSE-Emu, or any other project.
 *
 * Covers every LSE instruction form that a CPU without the `atomics` HWCAP would fault on (SIGILL):
 *   LD<op> / ST<op>  : ADD CLR EOR SET SMAX SMIN UMAX UMIN, sizes B/H/W/X, orderings -/A/L/AL
 *   SWP              : sizes B/H/W/X, orderings -/A/L/AL
 *   CAS              : sizes B/H/W/X, orderings -/A/L/AL
 *   CASP             : pair, 32-bit and 64-bit, orderings -/A/L/AL
 */
#ifndef LSE_DECODE_H
#define LSE_DECODE_H
#include <stdint.h>

enum lse_kind { LSE_NONE = 0, LSE_LDOP, LSE_SWP, LSE_CAS, LSE_CASP };

/* opc for LD<op>/ST<op> (bits 14:12) */
enum lse_ldop { LSE_ADD=0, LSE_CLR=1, LSE_EOR=2, LSE_SET=3, LSE_SMAX=4, LSE_SMIN=5, LSE_UMAX=6, LSE_UMIN=7 };

struct lse_op {
    enum lse_kind kind;
    int size;   /* access size in bytes: 1,2,4,8 (for CASP: 4 or 8 = per-register size) */
    int A;      /* acquire */
    int R;      /* release */
    int Rs;     /* 0..31 (status/compare/operand source) */
    int Rt;     /* 0..31 (data) */
    int Rn;     /* 0..31 (base address register; 31 = SP) */
    int opc;    /* for LSE_LDOP: enum lse_ldop */
};

/* Returns 1 and fills *out if insn is an LSE op we handle; 0 otherwise. */
int lse_decode(uint32_t insn, struct lse_op *out);

#endif
