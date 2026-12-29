/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Which GPU faults of a session say that the shared-memory guard is what the game needs (server_wlsauto.c). The Mali driver logs
 * 'sideband(<address>), status(<S>)' per fault. SILENT HILL 2's compute shader (a 512-wide prefix sum in two halves) loads shared memory
 * at index ((x - 4) >> 2) + 0x200 with x = 0, which is 0x400001FF: an address ending in 7fc, so on the line ending in 7c0, far from any
 * mapping: a READ (bits 8-9: 2), a translation fault at level 1 (bits 0-7: 0xc1), from the shader cores' load unit (bits 16-24: 0x100).
 * Three other Unreal games of players fault at the same line with the same status. At least 4 such lines, and at least 9 in 10 of the
 * session's: Elden Ring has a few of them by chance among hundreds of others. tests/wlsauto_lines.txt: the sessions it was drawn from.
 */
#ifndef VKB_WLSAUTO_RULE_H
#define VKB_WLSAUTO_RULE_H

#include <stdint.h>

#define VKB_WLSAUTO_LINES 4u

typedef struct vkb_wlsauto_tally {
    uint32_t lines, match;
} vkb_wlsauto_tally;

static inline int vkb_wlsauto_match(uint64_t va, uint32_t status)
{
    return (va & 0xfffu) == 0x7c0u && (status & 0x3ffu) == 0x2c1u && ((status >> 16) & 0x1ffu) == 0x100u;
}

/* One more fault line; 1 when the session's lines now say so */
static inline int vkb_wlsauto_add(vkb_wlsauto_tally *y, uint64_t va, uint32_t status)
{
    y->lines++;
    y->match += (uint32_t)vkb_wlsauto_match(va, status);
    return y->match >= VKB_WLSAUTO_LINES && (uint64_t)y->match * 10 >= (uint64_t)y->lines * 9;
}

#endif
