/* On a CPU without LSE: an app that blocks every signal (sigfillset + sigprocmask / pthread_sigmask / a handler's
 * sa_mask) must still get its LSE ops emulated. Without the libddsession mask fix the kernel kills the process with
 * SIGILL (a synchronous fault with SIGILL blocked cannot be delivered). Prints OK or dies. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <pthread.h>
static inline uint64_t add(uint64_t *p, uint64_t v) { uint64_t o; __asm__ volatile("ldaddal %2,%0,[%1]" : "=&r"(o) : "r"(p), "r"(v) : "memory"); return o; }
static uint64_t g = 5;
static void h(int s) { (void)s; add(&g, 1); }
int main(void) {
    sigset_t all; sigfillset(&all);
    sigprocmask(SIG_SETMASK, &all, NULL);
    add(&g, 10);
    pthread_sigmask(SIG_SETMASK, &all, NULL);
    add(&g, 100);
    struct sigaction sa = {0}; sa.sa_handler = h; sigfillset(&sa.sa_mask); sigaction(SIGUSR1, &sa, NULL);
    sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL);
    raise(SIGUSR1);
    printf("OK g=%llu (want 116)\n", (unsigned long long)g);
    return g == 116 ? 0 : 1;
}
