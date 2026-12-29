/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Descriptor-write counting for the perf line (desc_writes_s=): a vkUpdateDescriptorSets request's descriptorWriteCount read
 * from a COPY of its decoder (the handler decodes the request untouched). Built alone by tests/desccount_unit.c.
 * why: mb_desc_shadow (vkd3d's descriptor CPU shadow) helps CPU-bound DX12 games that write descriptors fast (ER, CP); a
 * self-gate needs the write rate, which no log carried (a census of player logs).
 */
#ifndef VKB_SERVER_DESCCOUNT_H
#define VKB_SERVER_DESCCOUNT_H

#include "vkb_wire.h"

#include <stdint.h>
#include <string.h>

/* The request's descriptorWriteCount (wire: device u64, then the count u32); 0 for a short or bad message */
static inline uint32_t vkb_desc_writes_peek(const vkb_dec *d)
{
    if (!d || d->err || !d->buf || d->pos > d->len || d->len - d->pos < 12) return 0;
    uint32_t n;
    memcpy(&n, d->buf + d->pos + 8, sizeof(n));
    return n;
}

#endif
