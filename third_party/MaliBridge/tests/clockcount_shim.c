/* SPDX-License-Identifier: GPL-3.0-or-later
 * clockcount_shim.so (LD_PRELOAD into the host server, host/runseq_test.sh): counts clock_gettime(CLOCK_MONOTONIC_COARSE) calls
 * made by connection threads while they run, and writes the total to $CLOCKCOUNT_OUT at exit. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>

static unsigned long coarse;
static int (*real_cg)(clockid_t, struct timespec *);

int clock_gettime(clockid_t id, struct timespec *ts)
{
    if (!real_cg) real_cg = (int (*)(clockid_t, struct timespec *))dlsym(RTLD_NEXT, "clock_gettime");
    if (id == CLOCK_MONOTONIC_COARSE) __atomic_fetch_add(&coarse, 1, __ATOMIC_RELAXED);
    return real_cg(id, ts);
}

static void dump(void)
{
    const char *o = getenv("CLOCKCOUNT_OUT");
    FILE *f = o ? fopen(o, "w") : NULL;
    if (f) {
        fprintf(f, "%lu\n", __atomic_load_n(&coarse, __ATOMIC_RELAXED));
        fclose(f);
    }
}

static void *writer(void *a)
{
    (void)a;
    for (;;) {
        struct timespec ts = {0, 50000000L};
        nanosleep(&ts, NULL);
        dump();
    }
    return NULL;
}

/* the server ends on SIGTERM (no atexit): the count is written every 50 ms */
__attribute__((constructor)) static void init(void)
{
    pthread_t t;
    pthread_create(&t, NULL, writer, NULL);
    atexit(dump);
}
