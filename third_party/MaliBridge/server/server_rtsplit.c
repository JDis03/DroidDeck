/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Where a synchronous request's time goes on the server (command buffer allocation / BC streaming diagnostic, read-only): per command, per process,
 * every VKBRIDGE_RT_SPLIT seconds (default 10, 0 off) one "round trip split" line with the commands that took the most:
 *   order  the request was received -> its turn (the wait for the process's queued asynchronous requests, order_wait) ms mean / longest
 *   hand   the handler (our code + the driver's call) ms mean / longest
 *   reply  the handler ended -> the reply written to the socket ms mean / longest
 *   ahead  asynchronous requests the process had queued ahead of it when it was received (barrier - watermark), mean / longest
 * Beside the client's own "waits over" line (send -> reply read, per thread and command): client wait - (order + hand + reply) = the
 * wire both ways and the client thread's wake. Cost: four clock reads and some relaxed atomic adds per synchronous request.
 * G720 tablet, RE8 arrival: vkCreateImageView 2.4-3.2 ms a call on the client, handler 0.004 ms, driver 0.03-0.045 ms.
 */
#include "vkb_server.h"
#include "gen/vkb_gen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { uint64_t n, ord, ord_max, hand, hand_max, rep, rep_max, ahead, ahead_max; } rts_acc;
typedef struct vkb_rts {
    rts_acc a[VKB_CMD_COUNT];
    uint64_t last_ns, lines;
} vkb_rts;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int vkb_rts_period(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_RT_SPLIT");
        v = e ? atoi(e) : 10;
        if (v < 0) v = 0;
        VKB_INFO("switch VKBRIDGE_RT_SPLIT=%d (%s)", v, e ? "set" : "default");
    }
    return v;
}

static void raise_max(uint64_t *m, uint64_t v)
{
    for (uint64_t o = __atomic_load_n(m, __ATOMIC_RELAXED); v > o && !__atomic_compare_exchange_n(m, &o, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);) {}
}

static int cmp_rows(const void *x, const void *y)
{
    const rts_acc *a = *(rts_acc *const *)x, *b = *(rts_acc *const *)y;
    uint64_t ta = a->ord + a->hand + a->rep, tb = b->ord + b->hand + b->rep;
    return ta < tb ? 1 : ta > tb ? -1 : 0;
}

static void report(vkb_srv_proc *p, vkb_rts *r, uint64_t period_ns)
{
    rts_acc snap[VKB_CMD_COUNT];
    rts_acc *rows[VKB_CMD_COUNT];
    int nr = 0;
    for (uint32_t c = 0; c < VKB_CMD_COUNT; c++) {
        rts_acc *a = &r->a[c], *s = &snap[c];
        s->n = __atomic_exchange_n(&a->n, 0, __ATOMIC_RELAXED);
        s->ord = __atomic_exchange_n(&a->ord, 0, __ATOMIC_RELAXED);
        s->ord_max = __atomic_exchange_n(&a->ord_max, 0, __ATOMIC_RELAXED);
        s->hand = __atomic_exchange_n(&a->hand, 0, __ATOMIC_RELAXED);
        s->hand_max = __atomic_exchange_n(&a->hand_max, 0, __ATOMIC_RELAXED);
        s->rep = __atomic_exchange_n(&a->rep, 0, __ATOMIC_RELAXED);
        s->rep_max = __atomic_exchange_n(&a->rep_max, 0, __ATOMIC_RELAXED);
        s->ahead = __atomic_exchange_n(&a->ahead, 0, __ATOMIC_RELAXED);
        s->ahead_max = __atomic_exchange_n(&a->ahead_max, 0, __ATOMIC_RELAXED);
        if (s->n) rows[nr++] = s;
    }
    if (!nr) return;
    qsort(rows, (size_t)nr, sizeof(*rows), cmp_rows);
    char line[1800];
    size_t len = 0;
    int shown = 0;
    for (int i = 0; i < nr && shown < 7; i++) {
        rts_acc *s = rows[i];
        uint32_t c = (uint32_t)(s - snap);
        /* the busiest few by server time, and the creates / allocates this diagnostic was made for */
        int focus = c == VKB_CMD_vkAllocateCommandBuffers || c == VKB_CMD_vkCreateImageView || c == VKB_CMD_vkCreateImage ||
                    c == VKB_CMD_vkAllocateMemory;
        if (!focus && (shown >= 4 || s->n < 20)) continue;
        double n = (double)s->n;
        len += (size_t)snprintf(line + len, sizeof(line) - len,
                                "%s%s %llu: order %.3f/%.2f hand %.3f/%.2f reply %.3f/%.2f ms, ahead %.1f/%llu", shown ? "; " : "",
                                vkb_cmd_names[c], (unsigned long long)s->n, s->ord / 1e6 / n, s->ord_max / 1e6, s->hand / 1e6 / n,
                                s->hand_max / 1e6, s->rep / 1e6 / n, s->rep_max / 1e6, s->ahead / n, (unsigned long long)s->ahead_max);
        shown++;
        if (len > sizeof(line) - 200) break;
    }
    if (shown) VKB_INFO("round trip split: pid=%d comm=%s last %.1f s (mean/longest): %s", p->pid, p->comm, period_ns / 1e9, line);
}

/* one finished synchronous request: ahead = the process's asynchronous requests queued ahead of it when it was received */
void vkb_rts_note(vkb_srv_proc *p, uint32_t cmd, uint64_t order_ns, uint64_t hand_ns, uint64_t reply_ns, uint64_t ahead)
{
    if (!p || cmd >= VKB_CMD_COUNT) return;
    vkb_rts *r = __atomic_load_n(&p->rts, __ATOMIC_ACQUIRE);
    if (!r) {
        vkb_rts *n = calloc(1, sizeof(*n));
        if (!n) return;
        n->last_ns = now_ns();
        vkb_rts *none = NULL;
        if (!__atomic_compare_exchange_n(&p->rts, &none, n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) free(n), n = none;
        r = n;
    }
    rts_acc *a = &r->a[cmd];
    __atomic_add_fetch(&a->n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&a->ord, order_ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&a->hand, hand_ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&a->rep, reply_ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&a->ahead, ahead, __ATOMIC_RELAXED);
    raise_max(&a->ord_max, order_ns);
    raise_max(&a->hand_max, hand_ns);
    raise_max(&a->rep_max, reply_ns);
    raise_max(&a->ahead_max, ahead);
    uint64_t now = now_ns(), last = __atomic_load_n(&r->last_ns, __ATOMIC_RELAXED), per = (uint64_t)vkb_rts_period() * 1000000000ull;
    if (now - last >= per && __atomic_compare_exchange_n(&r->last_ns, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) &&
        __atomic_add_fetch(&r->lines, 1, __ATOMIC_RELAXED) <= 600)
        report(p, r, now - last);
}

void vkb_rts_free(vkb_srv_proc *p)
{
    if (p->rts && p->rts->lines < 600) report(p, p->rts, now_ns() - p->rts->last_ns); /* the last, partial period */
    free(p->rts);
    p->rts = NULL;
}
