/* libddsession part: emulate Valve's inline LSE atomics with LL/SC so the ARM64 Steam client runs on
 * ARMv8.0 CPUs (no `atomics` HWCAP). Own implementation; idea credit: DroidDeck PR #2309 (traps + emulates LSE).
 *
 * Preloaded into the guest Steam processes via libddsession (tools/components/build-arm64-preloads.sh globs
 * the preload sources). Zero effect on LSE-capable CPUs: the constructor checks HWCAP_ATOMICS and installs nothing there.
 *
 * Robustness: the Steam client/CEF crash handler also installs a SIGILL handler, which would displace ours.
 * ntsync.c (the libc `sigaction` interposer in this same lib) routes SIGILL to lse_set_app_sigill() while the
 * emulation is active, so our handler stays primary and the app's handler is remembered for non-LSE faults.
 *
 * No silent fallback: an illegal instruction we cannot emulate is logged once (pc+encoding) and forwarded to the
 * app's SIGILL handler if it set one, else the default action kills the process - exactly as an unhandled SIGILL.
 */
#if defined(__aarch64__)
#define _GNU_SOURCE
#include <signal.h>
#include <ucontext.h>
#include <sys/auxv.h>
#include <unistd.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <fcntl.h>
#include <time.h>
#include <sys/syscall.h>
#include <dlfcn.h>
#include "lse_decode.h"

#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1 << 8)
#endif

int lse_emulate(const struct lse_op *o, uint64_t *gpr, uint64_t sp);

static volatile int g_active;                 /* emulation installed on this (no-atomics) CPU */
static struct sigaction g_app_sigill;         /* SIGILL handler the app asked for (chained for non-LSE faults) */
static volatile int g_have_app;

/* Steam's client redirects its own stderr after start-up (the first run showed the trap lines of the main client stop
 * ~30 s in while its web helper's lines kept coming), so everything this library says is also appended to a file the
 * redirect cannot touch: $LSE_EMU_LOG or /tmp/lse-shim.log (opened in the constructor, fd kept >= 200). */
static volatile int g_logfd = -1;
static void wstr(const char *s) { size_t n = strlen(s); (void)!write(2, s, n); if (g_logfd >= 0) (void)!write(g_logfd, s, n); }
static void wdec(uint64_t v) { char b[24]; int i = 23; b[i] = 0; do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v); wstr(b + i); }
static void whex(uint64_t v) {
    char b[19]; b[0]='0'; b[1]='x';
    for (int i=0;i<16;i++){ int d=(v>>((15-i)*4))&0xf; b[2+i]=d<10?('0'+d):('a'+d-10);} b[18]=0; wstr(b);
}

/* Trap statistics (async-signal-safe: plain counters + one lock-free table of distinct pcs). A line goes to stderr
 * (= the session log) when the count reaches 1, 10, 100, ... and at a normal exit, so the order of magnitude and the
 * number of distinct sites are in the log even when the process is killed later. Counters are per process (a forked
 * child starts with its parent's counts; the line carries the pid). */
#define SITE_BITS 16
#define SITE_MASK ((1u << SITE_BITS) - 1)
static uint64_t g_sites[1u << SITE_BITS];
static volatile uint64_t g_traps, g_nsites, g_kind[5], g_first_ns;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void note_site(uint64_t pc) {
    uint64_t h = ((pc >> 2) * 0x9E3779B97F4A7C15ull) >> (64 - SITE_BITS);
    for (unsigned n = 0; n <= SITE_MASK; n++) {
        uint64_t cur = __atomic_load_n(&g_sites[h], __ATOMIC_RELAXED);
        if (cur == pc) return;
        if (cur == 0) {
            uint64_t exp = 0;
            if (__atomic_compare_exchange_n(&g_sites[h], &exp, pc, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { __atomic_fetch_add(&g_nsites, 1, __ATOMIC_RELAXED); return; }
            if (exp == pc) return;
        }
        h = (h + 1) & SITE_MASK;
    }
}
static void stats_line(const char *why) {
    char comm[32] = "?";
    int fd = open("/proc/self/comm", O_RDONLY);
    if (fd >= 0) { ssize_t n = read(fd, comm, sizeof comm - 1); close(fd); if (n > 0) { comm[n] = 0; if (comm[n - 1] == '\n') comm[n - 1] = 0; } else strcpy(comm, "?"); }
    wstr("== liblse_shim: "); wstr(why); wstr(" pid="); wdec((uint64_t)getpid()); wstr(" comm="); wstr(comm);
    wstr(" traps="); wdec(g_traps); wstr(" sites="); wdec(g_nsites);
    wstr(" ldop="); wdec(g_kind[LSE_LDOP]); wstr(" swp="); wdec(g_kind[LSE_SWP]);
    wstr(" cas="); wdec(g_kind[LSE_CAS]); wstr(" casp="); wdec(g_kind[LSE_CASP]);
    wstr(" ms_since_first="); wdec(g_first_ns ? (now_ns() - g_first_ns) / 1000000ull : 0); wstr("\n");
}
static void count_trap(const struct lse_op *op, uint64_t pc) {
    uint64_t n = __atomic_add_fetch(&g_traps, 1, __ATOMIC_RELAXED);
    if (n == 1) g_first_ns = now_ns();
    __atomic_fetch_add(&g_kind[(unsigned)op->kind < 5 ? op->kind : 0], 1, __ATOMIC_RELAXED);
    note_site(pc);
    uint64_t t = 1; while (t < n && t <= 100000000000ull) t *= 10;
    if (t == n) stats_line("traps");
}
__attribute__((destructor)) static void lse_atomics_fini(void) { if (g_active && g_traps) stats_line("exit"); }

/* A synchronous fault while its signal is BLOCKED cannot reach any handler: the kernel resets the disposition to the
 * default and kills the process with SIGILL, with no line from us. App code that blocks everything (sigfillset +
 * sigprocmask / a handler's sa_mask) would turn every later emulated LSE op into that. While the emulation is active
 * the three libc entry points below never let SIGILL into a mask the app builds (raw syscalls are not covered). */
static volatile uint64_t g_mask_fix;
static void note_mask_fix(const char *who) {
    uint64_t n = __atomic_add_fetch(&g_mask_fix, 1, __ATOMIC_RELAXED);
    if (n <= 5) { wstr("== liblse_shim: kept SIGILL out of a signal mask built by the app ("); wstr(who); wstr(") #"); wdec(n); wstr("\n"); }
}
void lse_fix_sigaction_mask(struct sigaction *act) { if (g_active && sigismember(&act->sa_mask, SIGILL) == 1) { sigdelset(&act->sa_mask, SIGILL); note_mask_fix("sa_mask"); } }
static int fix_set(sigset_t *c, const sigset_t *set, int how, const char *who) {
    if (!g_active || !set || how == SIG_UNBLOCK || sigismember(set, SIGILL) != 1) return 0;
    *c = *set; sigdelset(c, SIGILL); note_mask_fix(who); return 1;
}
int pthread_sigmask(int how, const sigset_t *set, sigset_t *old) {
    static int (*real)(int, const sigset_t *, sigset_t *);
    if (!real) real = (int (*)(int, const sigset_t *, sigset_t *))dlsym(RTLD_NEXT, "pthread_sigmask");
    sigset_t c; if (fix_set(&c, set, how, "pthread_sigmask")) set = &c;
    return real(how, set, old);
}
int sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    static int (*real)(int, const sigset_t *, sigset_t *);
    if (!real) real = (int (*)(int, const sigset_t *, sigset_t *))dlsym(RTLD_NEXT, "sigprocmask");
    sigset_t c; if (fix_set(&c, set, how, "sigprocmask")) set = &c;
    return real(how, set, old);
}

static void handler(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = (ucontext_t *)uc_;
    uint64_t *gpr = (uint64_t *)uc->uc_mcontext.regs;
    uint64_t pc = uc->uc_mcontext.pc;
    uint32_t insn = *(uint32_t *)(uintptr_t)pc;

    struct lse_op op;
    if (lse_decode(insn, &op) && lse_emulate(&op, gpr, uc->uc_mcontext.sp) == 0) {
        uc->uc_mcontext.pc = pc + 4;
        count_trap(&op, pc);
        return;
    }
    /* Not an LSE op we can do. Report once, then hand off to the app's handler or the default action. */
    static volatile int logged;
    if (!logged) {
        logged = 1; wstr("== liblse_shim: unhandled SIGILL tid="); wdec((uint64_t)syscall(SYS_gettid)); wstr(" pc="); whex(pc); wstr(" insn="); whex(insn);
        Dl_info di; if (dladdr((void *)(uintptr_t)pc, &di) && di.dli_fname) { wstr(" lib="); wstr(di.dli_fname); wstr(" off="); whex(pc - (uint64_t)(uintptr_t)di.dli_fbase); }
        wstr("\n"); stats_line("at-unhandled");
    }
    if (g_have_app) {
        if (g_app_sigill.sa_flags & SA_SIGINFO) { if (g_app_sigill.sa_sigaction) { g_app_sigill.sa_sigaction(sig, si, uc_); return; } }
        else if (g_app_sigill.sa_handler != SIG_DFL && g_app_sigill.sa_handler != SIG_IGN) { g_app_sigill.sa_handler(sig); return; }
    }
    /* default: restore SIG_DFL and let the re-executed instruction terminate the process. */
    /* g_active must drop first: while it is set the sigaction() interposer (ntsync.c) only records the request and
     * leaves our handler installed, which would re-run this same instruction forever (found in the qemu rerun). */
    g_active = 0;
    struct sigaction dfl; memset(&dfl, 0, sizeof dfl); dfl.sa_handler = SIG_DFL;
    sigaction(SIGILL, &dfl, NULL);
}

/* Called by ntsync.c's sigaction() interposer for SIGILL while emulation is active: record the app's handler and
 * report the previous one, WITHOUT changing the kernel disposition (ours stays primary). Returns 0. */
int lse_active(void) { return g_active; }
int lse_set_app_sigill(const struct sigaction *act, struct sigaction *old) {
    if (old) { if (g_have_app) *old = g_app_sigill; else { memset(old, 0, sizeof *old); old->sa_handler = SIG_DFL; } }
    if (act) {
        g_app_sigill = *act; g_have_app = 1;
        static volatile uint64_t calls; uint64_t n = __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
        if (n <= 6) { wstr("== liblse_shim: app sigaction(SIGILL) #"); wdec(n); wstr(" handler="); whex((uint64_t)(uintptr_t)act->sa_handler); wstr(" flags="); whex((uint64_t)act->sa_flags); wstr(" pid="); wdec((uint64_t)getpid()); wstr("\n"); }
    }
    return 0;
}

/* Self-check: run a few representative LSE ops through the full trap->emulate path. The ops are written as raw
 * instruction words (.inst) with pinned registers so this file assembles at the preloads' baseline -march
 * (armv8-a) while still emitting real LSE instructions that fault and are emulated. Returns 1 if all are correct,
 * so the app only drops its "CPU too old" stop when the emulation actually works on this CPU. */
static int self_check(void) {
    /* ldaddal x2,x0,[x1]: Rs=x2 operand, Rn=x1 addr, Rt=x0 old-out. 0xf8e20020 */
    { uint64_t m = 100; register uint64_t s __asm__("x2") = 23, a __asm__("x1") = (uint64_t)&m, t __asm__("x0");
      __asm__ volatile(".inst 0xf8e20020" : "=r"(t) : "r"(s), "r"(a) : "memory"); if (t != 100 || m != 123) return 0; }
    /* casal w2,w0,[x1]: Rs=w2 compare(in/out), Rt=w0 new, Rn=x1 addr. 0x88e2fc20 */
    { uint32_t m = 7; register uint64_t c __asm__("x2") = 7, n __asm__("x0") = 42, a __asm__("x1") = (uint64_t)&m;
      __asm__ volatile(".inst 0x88e2fc20" : "+r"(c) : "r"(n), "r"(a) : "memory"); if ((uint32_t)c != 7 || m != 42) return 0; }
    /* swpal w2,w0,[x1]: Rs=w2 new, Rt=w0 old-out, Rn=x1 addr. 0xb8e28020 */
    { uint32_t m = 0xaa; register uint64_t s __asm__("x2") = 0x55, a __asm__("x1") = (uint64_t)&m, t __asm__("x0");
      __asm__ volatile(".inst 0xb8e28020" : "=r"(t) : "r"(s), "r"(a) : "memory"); if ((uint32_t)t != 0xaa || m != 0x55) return 0; }
    return 1;
}

int lse_self_check_ok(void) { return g_active && self_check(); }

/* Priority 101: install the SIGILL handler before any other preload constructor might run an atomic. */
__attribute__((constructor(101)))
static void lse_atomics_init(void) {
    if (g_active) return;
    if (getauxval(AT_HWCAP) & HWCAP_ATOMICS) return;   /* CPU has LSE: do nothing at all. */
    { const char *lp = getenv("LSE_EMU_LOG"); if (!lp || !*lp) lp = "/tmp/lse-shim.log";
      int fd = open(lp, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
      if (fd >= 0) { int hi = fcntl(fd, F_DUPFD_CLOEXEC, 200); if (hi >= 0) { close(fd); fd = hi; } g_logfd = fd; } }
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGILL, &sa, NULL) == 0) {
        g_active = 1;
        int ok = self_check();
        wstr(ok ? "== liblse_shim: LSE atomics emulation active (CPU lacks atomics; self-check ok)\n"
                : "== liblse_shim: LSE atomics emulation active but self-check FAILED\n");
        /* Record the result for the app's gate (SteamArmCpu): drop the failure marker on pass, create it on
         * fail. Only when the loader points us at the app's files dir (LSE_EMU_MARKER_DIR); otherwise a no-op. */
        const char *dir = getenv("LSE_EMU_MARKER_DIR");
        if (dir && *dir) {
            char path[4096];
            int n = snprintf(path, sizeof path, "%s/atomics-emulation-failed", dir);
            if (n > 0 && (size_t)n < sizeof path) {
                if (ok) { unlink(path); }
                else { int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644); if (fd >= 0) close(fd); }
            }
        }
    }
}
#endif /* __aarch64__ */
