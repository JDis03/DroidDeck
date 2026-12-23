/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 * VKBRIDGE_STRIP_RELAXED: RelaxedPrecision decorations dropped from a module (server_relaxed.c). Header-only for its unit test. */
#ifndef VKB_SERVER_RELAXED_H
#define VKB_SERVER_RELAXED_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Removes every OpDecorate %id RelaxedPrecision (opcode 71, decoration 0) and OpMemberDecorate %type n RelaxedPrecision (72) from
 * [w] in place; returns the new word count (the header's bound stays: ids are not renumbered). *dropped = how many. A module
 * that does not parse is left as it is (0 dropped, same count). */
static inline size_t vkb_relaxed_strip(uint32_t *w, size_t words, uint32_t *dropped)
{
    *dropped = 0;
    if (!w || words < 5 || w[0] != 0x07230203u) return words;
    for (size_t i = 5; i < words;) { /* parse first: a broken module is never touched */
        uint32_t len = w[i] >> 16;
        if (!len || i + len > words) return words;
        i += len;
    }
    size_t o = 5;
    for (size_t i = 5; i < words;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        int relaxed = (op == 71 && len == 3 && w[i + 2] == 0) || (op == 72 && len == 4 && w[i + 3] == 0);
        if (relaxed) {
            (*dropped)++;
        } else {
            if (o != i) memmove(&w[o], &w[i], (size_t)len * 4);
            o += len;
        }
        i += len;
    }
    return o;
}
#endif
