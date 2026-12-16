/* End-to-end: on a CPU WITHOUT LSE, execute each LSE form; the SIGILL handler emulates it; compare the
 * result + memory against a reference computed with LL/SC builtins. Also a multithread stress of emulated
 * fetch_add. Built for aarch64, meant to run under qemu-system-aarch64 -cpu cortex-a53 (no LSE).
 *
 * When run on a CPU WITH LSE the ops execute natively (no SIGILL); results must still match the reference,
 * which proves the handler is inert there.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/auxv.h>

#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1 << 8)
#endif

static int fails = 0, checks = 0;
#define CHECK(cond, msg, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL " msg "\n", ##__VA_ARGS__); } } while (0)

/* Inline LSE ops (will SIGILL on a no-LSE CPU and be emulated). */
static inline uint64_t do_ldaddal64(uint64_t *p, uint64_t v) {
    uint64_t old; __asm__ volatile("ldaddal %2,%0,[%1]" : "=&r"(old) : "r"(p), "r"(v) : "memory"); return old;
}
static inline uint32_t do_swpal32(uint32_t *p, uint32_t v) {
    uint32_t old; __asm__ volatile("swpal %w2,%w0,[%1]" : "=&r"(old) : "r"(p), "r"(v) : "memory"); return old;
}
static inline uint8_t do_ldsetb(uint8_t *p, uint8_t v) {
    uint32_t old; __asm__ volatile("ldsetb %w2,%w0,[%1]" : "=&r"(old) : "r"(p), "r"((uint32_t)v) : "memory"); return (uint8_t)old;
}
/* CAS word: Rs=compare(in/out), Rt=new */
static inline uint32_t do_casal32(uint32_t *p, uint32_t cmp, uint32_t neu) {
    __asm__ volatile("casal %w0,%w2,[%1]" : "+r"(cmp) : "r"(p), "r"(neu) : "memory"); return cmp;
}
static inline uint64_t do_ldumin64(uint64_t *p, uint64_t v) {
    uint64_t old; __asm__ volatile("ldumin %2,%0,[%1]" : "=&r"(old) : "r"(p), "r"(v) : "memory"); return old;
}
static inline int64_t do_ldsmax64(int64_t *p, int64_t v) {
    int64_t old; __asm__ volatile("ldsmax %2,%0,[%1]" : "=&r"(old) : "r"(p), "r"(v) : "memory"); return old;
}

/* CASP 64-bit pair: even regs. Use a helper with explicit register allocation. */
static inline void do_caspal64(uint64_t *p, uint64_t *c0, uint64_t *c1, uint64_t n0, uint64_t n1) {
    register uint64_t x0 __asm__("x0") = *c0, x1 __asm__("x1") = *c1;
    register uint64_t x2 __asm__("x2") = n0, x3 __asm__("x3") = n1;
    register uint64_t *xp __asm__("x4") = p;
    __asm__ volatile("caspal x0,x1,x2,x3,[x4]" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(xp) : "memory");
    *c0 = x0; *c1 = x1;
}

static void single_thread_checks(void) {
    { uint64_t m = 100; uint64_t old = do_ldaddal64(&m, 23); CHECK(old == 100 && m == 123, "ldaddal old=%llu m=%llu", (unsigned long long)old, (unsigned long long)m); }
    { uint32_t m = 0xdead; uint32_t old = do_swpal32(&m, 0xbeef); CHECK(old == 0xdead && m == 0xbeef, "swpal old=%x m=%x", old, m); }
    { uint8_t m = 0x0f; uint8_t old = do_ldsetb(&m, 0xf0); CHECK(old == 0x0f && m == 0xff, "ldsetb old=%x m=%x", old, m); }
    { uint32_t m = 7; uint32_t r = do_casal32(&m, 7, 42); CHECK(r == 7 && m == 42, "casal(match) r=%u m=%u", r, m); }
    { uint32_t m = 7; uint32_t r = do_casal32(&m, 9, 42); CHECK(r == 7 && m == 7, "casal(nomatch) r=%u m=%u", r, m); }
    { uint64_t m = 50; uint64_t old = do_ldumin64(&m, 30); CHECK(old == 50 && m == 30, "ldumin old=%llu m=%llu", (unsigned long long)old, (unsigned long long)m); }
    { uint64_t m = 50; uint64_t old = do_ldumin64(&m, 80); CHECK(old == 50 && m == 50, "ldumin(keep) old=%llu m=%llu", (unsigned long long)old, (unsigned long long)m); }
    { int64_t m = -5; int64_t old = do_ldsmax64(&m, 3); CHECK(old == -5 && m == 3, "ldsmax old=%lld m=%lld", (long long)old, (long long)m); }
    { int64_t m = -5; int64_t old = do_ldsmax64(&m, -9); CHECK(old == -5 && m == -5, "ldsmax(keep) old=%lld m=%lld", (long long)old, (long long)m); }
    { uint64_t mem[2] __attribute__((aligned(16))) = {11, 22}; uint64_t c0 = 11, c1 = 22; do_caspal64(mem, &c0, &c1, 111, 222);
      CHECK(c0 == 11 && c1 == 22 && mem[0] == 111 && mem[1] == 222, "caspal(match) c=%llu,%llu m=%llu,%llu", (unsigned long long)c0,(unsigned long long)c1,(unsigned long long)mem[0],(unsigned long long)mem[1]); }
    { uint64_t mem[2] __attribute__((aligned(16))) = {11, 22}; uint64_t c0 = 11, c1 = 99; do_caspal64(mem, &c0, &c1, 111, 222);
      CHECK(c0 == 11 && c1 == 22 && mem[0] == 11 && mem[1] == 22, "caspal(nomatch) c=%llu,%llu m=%llu,%llu", (unsigned long long)c0,(unsigned long long)c1,(unsigned long long)mem[0],(unsigned long long)mem[1]); }
}

/* Multithread stress: N threads each do ITERS emulated fetch_add(1) on one word; final must equal N*ITERS. */
#define NTHREAD 8
#define ITERS   20000
static uint64_t g_counter;
static void *stress(void *a) { (void)a; for (int i = 0; i < ITERS; i++) do_ldaddal64(&g_counter, 1); return NULL; }

static void stress_check(void) {
    g_counter = 0;
    pthread_t t[NTHREAD];
    for (int i = 0; i < NTHREAD; i++) pthread_create(&t[i], NULL, stress, NULL);
    for (int i = 0; i < NTHREAD; i++) pthread_join(t[i], NULL);
    CHECK(g_counter == (uint64_t)NTHREAD * ITERS, "stress counter=%llu want=%llu", (unsigned long long)g_counter, (unsigned long long)((uint64_t)NTHREAD * ITERS));
}

int main(void) {
    unsigned long hw = getauxval(AT_HWCAP);
    printf("CPU %s LSE (HWCAP_ATOMICS %s)\n", (hw & HWCAP_ATOMICS) ? "HAS" : "lacks", (hw & HWCAP_ATOMICS) ? "set" : "clear");
    single_thread_checks();
    stress_check();
    printf("emulate: %d/%d checks ok\n", checks - fails, checks);
    return fails ? 1 : 0;
}
