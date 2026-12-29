/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * See spirv_unpackhalf.h.
 */
#include "spirv_unpackhalf.h"

#include <stdlib.h>
#include <string.h>

enum { IMPORT = 11, EXTINST = 12, TYPEINT = 21, CONSTANT = 43, FUNCTION = 54, EXTRACT = 81, AND = 199, UNPACKHALF = 62 };

int vkb_spv_unpack_half(const uint32_t *w, size_t size, unsigned flags, uint32_t **out, unsigned *n_)
{
    size_t n = size / 4, func = 0, i, k;
    *out = NULL, *n_ = 0;
    if (!w || n < 5 || (size & 3) || w[0] != 0x07230203u) return -1;
    uint32_t bound = w[3], glsl = 0, u32 = 0, s32 = 0, hits = 0, *o = NULL;
    if (!bound || bound >= 1u << 22) return -1;
    uint32_t *at = calloc(bound, sizeof(*at)); /* ids of the constants, masks and unpacks: where they are made */
    uint8_t *no = calloc(bound, 1);            /* unpacks: used other than by "extract component 0" */
    int bad = !at || !no;
    for (i = 5; !bad && i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) { bad = 1; break; }
        if (op == IMPORT && wc >= 3 && !strncmp((const char *)&w[i + 2], "GLSL.std.450", (size_t)(wc - 2) * 4)) glsl = w[i + 1];
        if (op == TYPEINT && wc == 4 && w[i + 2] == 32) *(w[i + 3] ? &s32 : &u32) = w[i + 1];
        if (op == FUNCTION && !func) func = i;
        if (((op == CONSTANT && wc == 4) || (op == AND && wc == 5) || (op == EXTINST && wc == 6)) && w[i + 2] < bound) at[w[i + 2]] = (uint32_t)i;
    }
    if (bad || !glsl || !func) goto out;
    /* every id-sized word after the result of every instruction counts as a use (a literal that looks like an id only leaves one alone) */
    for (i = func; i < n; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (op == EXTRACT && wc == 5 && w[i + 4] == 0) continue;
        for (k = 1; k < wc; k++)
            if (w[i + k] < bound && at[w[i + k]] != i) no[w[i + k]] = 1;
    }
#define IS_MASK(id) ((id) < bound && at[id] && (w[at[id]] & 0xffff) == CONSTANT && w[at[id] + 1] && (w[at[id] + 1] == u32 || w[at[id] + 1] == s32) && w[at[id] + 3] == 0xffff)
    for (int pass = 0; pass < 2; pass++) {
        for (i = func; i < n; i += w[i] >> 16) {
            if (w[i] != (6u << 16 | EXTINST) || w[i + 3] != glsl || w[i + 4] != UNPACKHALF || w[i + 2] >= bound || no[w[i + 2]]) continue;
            uint32_t a = w[i + 5], src;
            if (a >= bound || !at[a] || w[at[a]] != (5u << 16 | AND)) continue;
            uint32_t x = w[at[a] + 3], y = w[at[a] + 4], mask;
            if (w[at[a] + 1] != u32 && w[at[a] + 1] != s32) continue;
            if (IS_MASK(y)) src = x, mask = y;
            else if (IS_MASK(x)) src = y, mask = x;
            else continue;
            if (pass) o[i + 5] = flags & VKB_UNPACK_HALF_IMITATE ? mask : src;
            else hits++;
        }
        if (pass || !hits) break;
        if (!(o = malloc(size))) break;
        memcpy(o, w, size);
    }
out:
    free(at), free(no);
    if (bad) return -1;
    if (!o) return 0;
    *out = o, *n_ = hits;
    return 1;
}
