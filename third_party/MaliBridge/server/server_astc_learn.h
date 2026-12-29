/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The learned ASTC block (server_emu_bcn.c astc_choose 3b): whether a game's record in <cache dir>/astc/learned/<app id>
 * gets ASTC 6x6 on this phone where Auto gives 4x4. Built alone by tests/astclearn_unit.c.
 */
#ifndef VKB_SERVER_ASTC_LEARN_H
#define VKB_SERVER_ASTC_LEARN_H

#include <stdint.h>

#define ASTC_AUTO_4X4_MB 10240u
#define ASTC_AUTO_6X6_MB 9216u /* 8 GB phones (7.2-7.7 GB) get 8x8: fine for weak phones; was 6656 (6x6 from 6.5 GB) */
#define ASTC_UNDER_12_5_MB 12800u
#define ASTC_LEARN_BC_MB 2500u  /* Supermarket Together held 3.3-4.3 GB; a 12 GB phone's games that play hold less */
/* The low-memory rule (census of player logs: 45 DX sessions on 10-14 GB phones ended by the low-memory killer): a game that held this much
 * BC AND saw MemAvailable under ASTC_LEARN_LOW_AVAIL_MB in a start gets 6x6 on a phone under ASTC_LEARN_LOW_UNDER_MB */
#define ASTC_LEARN_LOW_BC_MB 1000u
#define ASTC_LEARN_LOW_AVAIL_MB 1024u
#define ASTC_LEARN_LOW_UNDER_MB 14336u

/* 0: no (Auto decides); 1: learned (big BC record, under 12.5 GB); 2: learned (BC record + low memory seen, under 14 GB) */
static inline int vkb_astc_learn_6x6(uint64_t ram_mb, uint32_t bc_mb, int mem_low)
{
    if (ram_mb < ASTC_AUTO_4X4_MB) return 0; /* Auto already gives 6x6/8x8 there; learning never picks 8x8 */
    if (ram_mb < ASTC_UNDER_12_5_MB && bc_mb >= ASTC_LEARN_BC_MB) return 1;
    if (ram_mb < ASTC_LEARN_LOW_UNDER_MB && mem_low && bc_mb >= ASTC_LEARN_LOW_BC_MB) return 2;
    return 0;
}

/* Auto by RAM (server_emu_bcn.c astc_choose, the last rule): 4x4 at ASTC_AUTO_4X4_MB and more, 6x6 from ASTC_AUTO_6X6_MB, 8x8 under it;
 * 0 MB (unknown) keeps 4x4 */
static inline uint32_t vkb_astc_auto_block(uint64_t ram_mb)
{
    if (!ram_mb || ram_mb >= ASTC_AUTO_4X4_MB) return 4;
    return ram_mb >= ASTC_AUTO_6X6_MB ? 6 : 8;
}

#endif
