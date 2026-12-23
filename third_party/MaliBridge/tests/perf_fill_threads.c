/* perfdiag_test step 16 (11-21): LD_PRELOADed into the server, 40 threads named fill00..fill39 that each burn a little
 * CPU every second, so the server process has more distinct thread names than its own-thread table (32) before the client
 * connects - as an in-app server does with ART's threads (ER s07: 'Jit_thread_pool' booked the client's CPU).
 * Busy for the first 3 s only, then idle: a later client's thread must show under its own name, never under a filler's. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static void *fill(void *arg)
{
    char nm[16];
    snprintf(nm, sizeof nm, "fill%02d", (int)(long)arg);
    pthread_setname_np(pthread_self(), nm);
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - t0.tv_sec >= 3) { /* busy for the first 3 s (the first client fills the table), then idle */
            pause();
            continue;
        }
        struct timespec a, b;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
        do clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
        while ((b.tv_sec - a.tv_sec) * 1000000000L + (b.tv_nsec - a.tv_nsec) < 30000000L);
        usleep(400000);
    }
    return NULL;
}

__attribute__((constructor)) static void start_fill(void)
{
    for (long i = 0; i < 40; i++) {
        pthread_t t;
        if (!pthread_create(&t, NULL, fill, (void *)i)) pthread_detach(t);
    }
}
