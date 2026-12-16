/* Emulate one decoded LSE op with an LL/SC (LDXR/STXR) loop, reading/writing the trapped register context.
 * aarch64 only. Own implementation. The LL/SC loop is exactly the sequence a pre-ARMv8.1 compiler emits, so on a
 * CPU without LSE (where no thread can issue a real LSE op) it is atomic against plain stores and other LL/SC
 * sequences via the exclusive monitor. Acquire/release ordering of the original op is reproduced with the
 * LDAXR/STLXR variants.
 *
 * Only built for __aarch64__. On other hosts this file compiles to nothing (the decoder is tested there instead).
 */
#include "lse_decode.h"

#if defined(__aarch64__)
#include <stdint.h>

/* Read/write a general register from a saved context array of 31 x-registers (x0..x30).
 * The handler passes gpr = &uc->uc_mcontext.regs[0]. XZR (reg 31) reads as 0 and discards writes. */
static inline uint64_t getx(const uint64_t *gpr, int r) { return (r == 31) ? 0 : gpr[r]; }
static inline void setx(uint64_t *gpr, int r, uint64_t v) { if (r != 31) gpr[r] = v; }

/* Sign/zero helpers for sub-word compare in CAS and for min/max ops. */
static inline uint64_t zext(uint64_t v, int size) {
    switch (size) { case 1: return v & 0xffull; case 2: return v & 0xffffull;
        case 4: return v & 0xffffffffull; default: return v; }
}
static inline int64_t sext(uint64_t v, int size) {
    switch (size) { case 1: return (int64_t)(int8_t)v; case 2: return (int64_t)(int16_t)v;
        case 4: return (int64_t)(int32_t)v; default: return (int64_t)v; }
}

/* --- size-specific LL/SC exclusive load/store, with the four ordering variants ---
 * acq selects LDAXR* (acquire), rel selects STLXR* (release). Returns STXR status (0 = success). */
static inline uint64_t ldxr(const void *p, int size, int acq) {
    uint64_t v;
    switch (size) {
    case 1: if (acq) __asm__ volatile("ldaxrb %w0,[%1]":"=r"(v):"r"(p):"memory");
                 else __asm__ volatile("ldxrb  %w0,[%1]":"=r"(v):"r"(p):"memory"); break;
    case 2: if (acq) __asm__ volatile("ldaxrh %w0,[%1]":"=r"(v):"r"(p):"memory");
                 else __asm__ volatile("ldxrh  %w0,[%1]":"=r"(v):"r"(p):"memory"); break;
    case 4: { uint32_t w; if (acq) __asm__ volatile("ldaxr %w0,[%1]":"=r"(w):"r"(p):"memory");
                             else __asm__ volatile("ldxr  %w0,[%1]":"=r"(w):"r"(p):"memory"); v = w; } break;
    default: if (acq) __asm__ volatile("ldaxr %0,[%1]":"=r"(v):"r"(p):"memory");
                  else __asm__ volatile("ldxr  %0,[%1]":"=r"(v):"r"(p):"memory"); break;
    }
    return v;
}
static inline uint32_t stxr(void *p, uint64_t v, int size, int rel) {
    uint32_t s;
    switch (size) {
    case 1: if (rel) __asm__ volatile("stlxrb %w0,%w2,[%1]":"=&r"(s):"r"(p),"r"((uint32_t)v):"memory");
                 else __asm__ volatile("stxrb  %w0,%w2,[%1]":"=&r"(s):"r"(p),"r"((uint32_t)v):"memory"); break;
    case 2: if (rel) __asm__ volatile("stlxrh %w0,%w2,[%1]":"=&r"(s):"r"(p),"r"((uint32_t)v):"memory");
                 else __asm__ volatile("stxrh  %w0,%w2,[%1]":"=&r"(s):"r"(p),"r"((uint32_t)v):"memory"); break;
    case 4: if (rel) __asm__ volatile("stlxr %w0,%w2,[%1]":"=&r"(s):"r"(p),"r"((uint32_t)v):"memory");
                 else __asm__ volatile("stxr  %w0,%w2,[%1]":"=&r"(s):"r"(p),"r"((uint32_t)v):"memory"); break;
    default: if (rel) __asm__ volatile("stlxr %w0,%2,[%1]":"=&r"(s):"r"(p),"r"(v):"memory");
                  else __asm__ volatile("stxr  %w0,%2,[%1]":"=&r"(s):"r"(p),"r"(v):"memory"); break;
    }
    return s;
}
static inline void clrex(void) { __asm__ volatile("clrex" ::: "memory"); }

/* Compute the RMW new value for LD<op>/ST<op>. old and operand are zero-extended to `size`. */
static uint64_t ldop_compute(int opc, uint64_t old, uint64_t operand, int size) {
    switch (opc) {
    case LSE_ADD:  return old + operand;
    case LSE_CLR:  return old & ~operand;
    case LSE_EOR:  return old ^ operand;
    case LSE_SET:  return old | operand;
    case LSE_SMAX: return (sext(old, size) > sext(operand, size)) ? old : operand;
    case LSE_SMIN: return (sext(old, size) < sext(operand, size)) ? old : operand;
    case LSE_UMAX: return (zext(old, size) > zext(operand, size)) ? old : operand;
    case LSE_UMIN: return (zext(old, size) < zext(operand, size)) ? old : operand;
    default:       return old;
    }
}

/* Emulate op `o`. gpr points at the 31 saved x-registers (x0..x30); sp is the saved stack pointer
 * (used when Rn==31, which encodes SP in these instructions, not XZR). Returns 0 on success. */
int lse_emulate(const struct lse_op *o, uint64_t *gpr, uint64_t sp) {
    void *addr = (void *)(uintptr_t)((o->Rn == 31) ? sp : getx(gpr, o->Rn));
    int sz = o->size;

    if (o->kind == LSE_LDOP || o->kind == LSE_SWP) {
        uint64_t operand = getx(gpr, o->Rs);
        uint64_t old, neu;
        do {
            old = ldxr(addr, sz, o->A);
            neu = (o->kind == LSE_SWP) ? operand : ldop_compute(o->opc, old, operand, sz);
        } while (stxr(addr, neu, sz, o->R));
        /* Rt receives the old value, zero-extended to the register width (W for size<=4, X for 8). */
        setx(gpr, o->Rt, zext(old, sz));
        return 0;
    }

    if (o->kind == LSE_CAS) {
        uint64_t cmp = zext(getx(gpr, o->Rs), sz);
        uint64_t neu = getx(gpr, o->Rt);
        uint64_t old;
        for (;;) {
            old = ldxr(addr, sz, o->A);
            if (zext(old, sz) != cmp) { clrex(); break; }     /* mismatch: no store */
            if (!stxr(addr, neu, sz, o->R)) break;            /* stored */
            /* STXR failed (contention): retry the whole compare */
        }
        setx(gpr, o->Rs, zext(old, sz));                      /* Rs gets the old value */
        return 0;
    }

    if (o->kind == LSE_CASP) {
        /* Pair: Rs/Rs+1 = compare (low,high), Rt/Rt+1 = new (low,high), one contiguous 2*sz block at addr.
         * Use LDXP/STXP. sz is 4 (32-bit pair) or 8 (64-bit pair). */
        uint64_t cmp0 = getx(gpr, o->Rs), cmp1 = getx(gpr, o->Rs + 1);
        uint64_t new0 = getx(gpr, o->Rt), new1 = getx(gpr, o->Rt + 1);
        uint64_t old0, old1; uint32_t st;
        if (sz == 8) {
            for (;;) {
                if (o->A) __asm__ volatile("ldaxp %0,%1,[%2]":"=&r"(old0),"=&r"(old1):"r"(addr):"memory");
                else      __asm__ volatile("ldxp  %0,%1,[%2]":"=&r"(old0),"=&r"(old1):"r"(addr):"memory");
                if (old0 != cmp0 || old1 != cmp1) { clrex(); break; }
                if (o->R) __asm__ volatile("stlxp %w0,%1,%2,[%3]":"=&r"(st):"r"(new0),"r"(new1),"r"(addr):"memory");
                else      __asm__ volatile("stxp  %w0,%1,%2,[%3]":"=&r"(st):"r"(new0),"r"(new1),"r"(addr):"memory");
                if (!st) break;
            }
            setx(gpr, o->Rs, old0); setx(gpr, o->Rs + 1, old1);
        } else { /* 32-bit pair */
            uint32_t o0, o1, c0 = (uint32_t)cmp0, c1 = (uint32_t)cmp1, n0 = (uint32_t)new0, n1 = (uint32_t)new1;
            for (;;) {
                if (o->A) __asm__ volatile("ldaxp %w0,%w1,[%2]":"=&r"(o0),"=&r"(o1):"r"(addr):"memory");
                else      __asm__ volatile("ldxp  %w0,%w1,[%2]":"=&r"(o0),"=&r"(o1):"r"(addr):"memory");
                if (o0 != c0 || o1 != c1) { clrex(); break; }
                if (o->R) __asm__ volatile("stlxp %w0,%w1,%w2,[%3]":"=&r"(st):"r"(n0),"r"(n1),"r"(addr):"memory");
                else      __asm__ volatile("stxp  %w0,%w1,%w2,[%3]":"=&r"(st):"r"(n0),"r"(n1),"r"(addr):"memory");
                if (!st) break;
            }
            setx(gpr, o->Rs, o0); setx(gpr, o->Rs + 1, o1);
        }
        return 0;
    }

    return -1;
}

#endif /* __aarch64__ */
