/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The default budget of vkd3d-proton's reserved (sparse) buffers (server_emu_sparse.c, VKBRIDGE_SPARSE_MAX_MB unset), from the
 * device's RAM. Only arithmetic, so tests/sparse_budget_unit.c builds it alone.
 *
 * Without sparse binding (Mali) a reserved buffer gets memory for its whole size at creation, so the budget is real memory.
 *   MemTotal below SPARSE_BIGRAM_MB (11 GB: 4, 6, 8 GB phones)   1024 MB, as before: no change where RAM is tight
 *   from SPARSE_BIGRAM_MB (12 and 16 GB tablets)                 RAM/4, at most 3072 MB (12 GB ~2800 MB, 16 GB 3072 MB)
 * UE5 titles reserve one 2048 MB buffer at start (GameTechBench, UE 5.5): refused at 1024 MB it ends in UE's "Out of video
 * memory trying to allocate a rendering resource".
 */
#ifndef SERVER_SPARSE_BUDGET_H
#define SERVER_SPARSE_BUDGET_H

#include <stdint.h>

#define SPARSE_MAX_MB_DEFAULT 1024u
#define SPARSE_BIGRAM_MB 11000u /* MemTotal of a "12 GB" device reads ~11.2-11.6 GB */
#define SPARSE_MAX_MB_BIG 3072u

/* The budget in MB for a device with ram_mb of MemTotal (0: unknown, taken as a phone). */
static inline uint32_t sparse_default_budget_mb(uint64_t ram_mb)
{
    if (ram_mb < SPARSE_BIGRAM_MB) return SPARSE_MAX_MB_DEFAULT;
    uint64_t mb = ram_mb / 4;
    if (mb < SPARSE_MAX_MB_DEFAULT) mb = SPARSE_MAX_MB_DEFAULT;
    return mb > SPARSE_MAX_MB_BIG ? SPARSE_MAX_MB_BIG : (uint32_t)mb;
}

#endif
