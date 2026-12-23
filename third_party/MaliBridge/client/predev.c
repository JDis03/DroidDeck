/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What an app asked about the GPU before it made a device (or never made one).
 *
 * An app that probes the physical device and then leaves without vkCreateDevice - Steam's helper
 * processes, a launcher, a game that decided the GPU is not good enough - leaves nothing in the
 * logs to say which question it was refused on. This keeps, per process and until the first
 * vkCreateDevice, counters of the physical-device queries (enumerate, features, properties, queue
 * families, formats, image formats, external properties), the last one, and the first one the
 * driver refused (an image format query that failed, a format with no features at all). A process
 * that made queries and exits without creating a device writes one line at exit:
 *   predev: exited before vkCreateDevice after N queries (...); last: <call>; first refusal: <call>
 * (always on: a few counters, nothing per frame, and nothing at all once a device exists).
 * VKBRIDGE_PREDEV_TRACE=1 also writes a line per query before the device: the sTypes of a features
 * or properties chain, the queue families, every refused or empty format query (the first and every
 * 25th), the external-handle queries. The queries are answered here in the client (cached or not),
 * so the hooks are in client/physdev.c and client/icd.c, before the cache.
 */
#define _GNU_SOURCE
#include "vkb_client.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { Q_ENUM, Q_FEATURES, Q_PROPS, Q_QUEUES, Q_FORMAT, Q_IMAGE, Q_EXTERNAL, Q_OTHER, Q_KINDS };
static const char *const kind_name[Q_KINDS] = {"enumerate", "features", "properties", "queue families", "format", "image format", "external", "other"};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int attempted;          /* vkCreateDevice was reached: nothing more is kept */
static int registered;
static unsigned total, count[Q_KINDS], refused_image, empty_format;
static char last[160], first_refusal[200];
static int trace_v = -1;

static int trace_on(void)
{
    if (trace_v < 0) {
        const char *v = getenv("VKBRIDGE_PREDEV_TRACE");
        trace_v = v && *v && strcmp(v, "0");
    }
    return trace_v;
}

static void at_exit(void)
{
    pthread_mutex_lock(&lock);
    int tell = !attempted && total;
    if (tell) {
        char parts[256] = "";
        size_t l = 0;
        for (int k = 0; k < Q_KINDS; k++) {
            if (!count[k]) continue;
            /* each piece only while room is left: snprintf returns the length it wanted, so l can pass the end */
            l += (size_t)snprintf(parts + l, sizeof(parts) - l, "%s%s %u", l ? ", " : "", kind_name[k], count[k]);
            if (l < sizeof(parts) && k == Q_FORMAT && empty_format)
                l += (size_t)snprintf(parts + l, sizeof(parts) - l, " (%u with no features)", empty_format);
            if (l < sizeof(parts) && k == Q_IMAGE && refused_image)
                l += (size_t)snprintf(parts + l, sizeof(parts) - l, " (%u refused)", refused_image);
            if (l >= sizeof(parts)) {
                l = sizeof(parts) - 1;
                break;
            }
        }
        vkb_log_info_always("predev: exited before vkCreateDevice after %u queries (%s); last: %s%s%s", total, parts, last,
                            first_refusal[0] ? "; first refusal: " : "", first_refusal);
    }
    attempted = 1; /* said once */
    pthread_mutex_unlock(&lock);
}

/* Counts a query of a kind (the lock is held); the last-query text is the call and its detail. */
static void note_locked(int kind, const char *call, const char *detail)
{
    if (!registered) {
        registered = 1;
        atexit(at_exit);
    }
    total++;
    count[kind]++;
    snprintf(last, sizeof(last), "%s%s%s", call, detail && *detail ? " " : "", detail ? detail : "");
}

static void emit(const char *what)
{
    if (trace_on()) vkb_log_info_always("predev: #%u %s", total, what);
}

void vkb_predev_query(int kind, const char *call, const char *fmt, ...)
{
    if (!vkb_predev_active()) return;
    char detail[160] = "";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof(detail), fmt, ap);
        va_end(ap);
    }
    pthread_mutex_lock(&lock);
    if (!attempted) {
        note_locked(kind, call, detail);
        char line[220];
        snprintf(line, sizeof(line), "%s%s%s", call, detail[0] ? " " : "", detail);
        emit(line);
    }
    pthread_mutex_unlock(&lock);
}

/* A query the driver refused or answered with nothing: counted; the first one is kept for the exit
 * line; with the trace on the first and every 25th is written. */
void vkb_predev_refused(int image, const char *call, const char *fmt, ...)
{
    if (!vkb_predev_active()) return;
    char detail[200] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&lock);
    if (!attempted) {
        unsigned *n = image ? &refused_image : &empty_format;
        (*n)++;
        if (!first_refusal[0]) snprintf(first_refusal, sizeof(first_refusal), "%s %s", call, detail);
        if (trace_on() && (*n == 1 || *n % 25 == 0)) vkb_log_info_always("predev: #%u %s %s refused (%u so far)", total, call, detail, *n);
    }
    pthread_mutex_unlock(&lock);
}

/* The sTypes of a pNext chain, as "sTypes 1000059000 1000196000 ..." (at most 16). */
void vkb_predev_chain(char *out, size_t cap, const void *pNext)
{
    size_t l = (size_t)snprintf(out, cap, "pNext sTypes");
    unsigned n = 0;
    for (const VkBaseInStructure *b = pNext; b && l + 16 < cap; b = b->pNext, n++) {
        if (n == 16) {
            snprintf(out + l, cap - l, " ...");
            break;
        }
        l += (size_t)snprintf(out + l, cap - l, " %u", (unsigned)b->sType);
    }
    if (!n) snprintf(out, cap, "no pNext");
}

int vkb_predev_active(void)
{
    return !__atomic_load_n(&attempted, __ATOMIC_ACQUIRE);
}

void vkb_predev_device(void)
{
    pthread_mutex_lock(&lock);
    if (!attempted && total) {
        char line[64];
        snprintf(line, sizeof(line), "vkCreateDevice reached after %u queries", total);
        emit(line);
    }
    __atomic_store_n(&attempted, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&lock);
}
