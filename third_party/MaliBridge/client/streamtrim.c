/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The stream buffer of a command buffer (cmdbuf.c) after a recording was sent or dropped.
 *
 * Before: a buffer was given back only above 8 MiB, so a command buffer that recorded a load screen's 4 MiB kept it for
 * the whole session (DXVK and vkd3d-proton keep 20-60 command buffers: tens of MB of idle heap in the game process).
 * Now each buffer remembers the biggest stream of its last 2 windows of 32 recordings. When the buffer is over twice
 * that (and over 64 KiB) it is given back and the next recording grows a right-sized one (1.25 x the recent biggest,
 * a power of two). The hysteresis is the 64 recordings: a workload whose frames swing less than 2x, or that has its
 * big frame at least once per 64 recordings of the buffer, never trims (tests/streamtrim_unit.c). Only a few integers
 * are touched per recording, no lock: the buffer belongs to one command buffer, which Vulkan makes single-threaded.
 * VKBRIDGE_STREAM_TRIM=0 (the game's environment, read once) keeps the old rule: given back only above 8 MiB.
 */
#define _GNU_SOURCE
#include "vkb_client.h"

#include <stdlib.h>
#include <string.h>

#define WINDOW 32u
#define FLOOR (64u << 10)
#define IMMEDIATE (8u << 20)

static int trim_on(void)
{
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_STREAM_TRIM");
        v = !(e && !strcmp(e, "0"));
        __atomic_store_n(&on, v, __ATOMIC_RELAXED);
    }
    return v;
}

size_t vkb_stream_recycle(vkb_enc *e, vkb_stream_stat *st)
{
    size_t cap = e->cap;
    if (cap > IMMEDIATE) {
        vkb_enc_free(e);
        vkb_enc_init(e);
        st->n = 0;
        st->peak_cur = st->peak_prev = 0;
        return cap;
    }
    size_t len = e->len;
    vkb_enc_reset(e);
    if (!trim_on()) return 0;
    if (len > st->peak_cur) st->peak_cur = len;
    if (++st->n < WINDOW) return 0;
    size_t recent = st->peak_cur > st->peak_prev ? st->peak_cur : st->peak_prev;
    st->peak_prev = st->peak_cur;
    st->peak_cur = 0;
    st->n = 0;
    if (cap <= FLOOR || cap <= 2 * recent) return 0;
    size_t want = FLOOR / 4; /* 16 KiB at least */
    while (want < recent + recent / 4) want *= 2;
    if (want >= cap) return 0;
    uint8_t *nb = malloc(want);
    if (!nb) return 0; /* keep the big one */
    free(e->buf);
    e->buf = nb;
    e->cap = want;
    return cap - want;
}
