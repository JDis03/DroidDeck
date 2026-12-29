/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The sync mirror's clock (client/syncmirror.c sm_now): nanoseconds on a monotonic clock, only ever compared with other
 * values from it. On arm64 it reads the generic timer's virtual counter (the source CLOCK_MONOTONIC is built from)
 * directly: an app that spin-polls vkGetEventStatus / vkGetFenceStatus calls it on every poll, and clock_gettime goes
 * through the vDSO and, in a game, the session's clock wrapper. VKBRIDGE_SM_CLOCK=gettime keeps clock_gettime (for a
 * SoC whose kernel traps counter reads from user space: still correct there, only slower). Other CPUs: clock_gettime.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline uint64_t sm_clock_gettime_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#if defined(__aarch64__)
/* ns per counter tick in 32.32 fixed point; 1 = use clock_gettime (switch, or no counter frequency); 0 = not decided yet. */
static uint64_t sm_clock_mult;

static inline uint64_t sm_clock_decide(void)
{
    uint64_t m = 1;
    const char *e = getenv("VKBRIDGE_SM_CLOCK");
    if (!(e && !strcmp(e, "gettime"))) {
        uint64_t frq;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
        if (frq) m = (uint64_t)(((unsigned __int128)1000000000ull << 32) / frq);
        if (m < 2) m = 1;
    }
    __atomic_store_n(&sm_clock_mult, m, __ATOMIC_RELAXED);
    return m;
}

static inline uint64_t sm_clock_now(void)
{
    uint64_t m = __atomic_load_n(&sm_clock_mult, __ATOMIC_RELAXED);
    if (!m) m = sm_clock_decide();
    if (m == 1) return sm_clock_gettime_ns();
    uint64_t t;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
    return (uint64_t)(((unsigned __int128)t * m) >> 32);
}

/* "counter" or "clock_gettime": which one sm_clock_now uses (decides it if not yet). */
static inline const char *sm_clock_source(void)
{
    uint64_t m = __atomic_load_n(&sm_clock_mult, __ATOMIC_RELAXED);
    if (!m) m = sm_clock_decide();
    return m == 1 ? "clock_gettime" : "counter";
}
#else
static inline uint64_t sm_clock_now(void) { return sm_clock_gettime_ns(); }
static inline const char *sm_clock_source(void) { return "clock_gettime"; }
#endif
