/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * A set of 64-bit handles for server_viewguard.c (the driver's live image views): open addressing, linear probing, power-of-two
 * size, tombstones for deletes, grown at 1/2 load (live + tombstones). The caller locks. Self-contained so it is benchmarked alone
 * (tests/viewguard_set_bench.c).
 */
#ifndef VIEWGUARD_SET_H
#define VIEWGUARD_SET_H

#include <stdint.h>
#include <stdlib.h>

#define VG_EMPTY 0ull
#define VG_TOMB 1ull /* never a handle: driver handles are pointers or non-zero aligned values; 1 is never one */

typedef struct {
    uint64_t *slot;
    size_t cap, live, used; /* used = live + tombstones */
} vg_set;

static inline size_t vg_hash(uint64_t h, size_t cap)
{
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return (size_t)h & (cap - 1);
}

static int vg_set_grow(vg_set *s)
{
    size_t ncap = s->cap ? (s->live * 4 >= s->cap ? s->cap * 2 : s->cap) : 1024;
    uint64_t *n = calloc(ncap, sizeof(*n));
    if (!n) return 0;
    for (size_t i = 0; i < s->cap; i++) {
        uint64_t v = s->slot[i];
        if (v == VG_EMPTY || v == VG_TOMB) continue;
        size_t k = vg_hash(v, ncap);
        while (n[k] != VG_EMPTY) k = (k + 1) & (ncap - 1);
        n[k] = v;
    }
    free(s->slot);
    s->slot = n, s->cap = ncap, s->used = s->live;
    return 1;
}

/* 1 added (or already there), 0 out of memory */
static inline int vg_set_add(vg_set *s, uint64_t v)
{
    if (v <= VG_TOMB) return 1;
    if ((s->used + 1) * 2 > s->cap && !vg_set_grow(s)) return 0;
    size_t k = vg_hash(v, s->cap), tomb = (size_t)-1;
    for (;; k = (k + 1) & (s->cap - 1)) {
        uint64_t c = s->slot[k];
        if (c == v) return 1;
        if (c == VG_TOMB && tomb == (size_t)-1) tomb = k;
        if (c == VG_EMPTY) break;
    }
    if (tomb != (size_t)-1) s->slot[tomb] = v;
    else s->slot[k] = v, s->used++;
    s->live++;
    return 1;
}

static inline int vg_set_has(const vg_set *s, uint64_t v)
{
    if (!s->cap || v <= VG_TOMB) return 0;
    for (size_t k = vg_hash(v, s->cap);; k = (k + 1) & (s->cap - 1)) {
        uint64_t c = s->slot[k];
        if (c == v) return 1;
        if (c == VG_EMPTY) return 0;
    }
}

static inline void vg_set_del(vg_set *s, uint64_t v)
{
    if (!s->cap || v <= VG_TOMB) return;
    for (size_t k = vg_hash(v, s->cap);; k = (k + 1) & (s->cap - 1)) {
        uint64_t c = s->slot[k];
        if (c == VG_EMPTY) return;
        if (c == v) {
            s->slot[k] = VG_TOMB;
            s->live--;
            return;
        }
    }
}

static inline void vg_set_free(vg_set *s)
{
    free(s->slot);
    s->slot = NULL, s->cap = s->live = s->used = 0;
}

#endif
