/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * HALFTEX's rules as pure functions (server_halftex.c; host unit test tests/halftex/test_core.c). */
#ifndef HALFTEX_CORE_H
#define HALFTEX_CORE_H

#include <stdint.h>
#include <string.h>

#define HT_AUTO_UNDER_MB 9216u        /* the same phones as TEXCOMPRESS's automatic switch (texcompress_core.h TC_AUTO_UNDER_MB) */
#define HT_EXACT_MB 256u              /* a program's first 256 MB of such textures stay exact: small games never change */
#define HT_EXACT_SMALL_MB 64u         /* ... 64 MB on a phone under HT_SMALL_UNDER_MB (8 GB phones report 7.2-7.7 GB; light games
                                       * like Hollow Knight hold 200-300 MB of them and are ended by the low-memory killer there) */
#define HT_SMALL_UNDER_MB 8192u
#define HT_MIN_BYTES (64u * 1024u)    /* below 64 KB the saving is nothing */
#define HT_IGNORED_OFF 4              /* the driver ignored the rate this many times with none applied: off for the device */

/* VKBRIDGE_HALFTEX: '0' off; unset, '' or 'auto': on when RAM is known and under HT_AUTO_UNDER_MB (2 = automatic); anything else on (1) */
static inline int ht_wanted(const char *env, uint64_t ram_mb)
{
    if (env && *env && strcmp(env, "auto")) return strcmp(env, "0") ? 1 : 0;
    return ram_mb && ram_mb < HT_AUTO_UNDER_MB ? 2 : 0;
}

/* RGBA8 / BGRA8, UNORM or SRGB (VkFormat 37, 43, 44, 50) */
static inline int ht_format(uint32_t f) { return f == 37 || f == 43 || f == 44 || f == 50; }

typedef struct ht_create {
    uint32_t format, type, tiling, samples, usage, flags, w, h, depth, layers, mips;
    int ext_mem;   /* VkExternalMemoryImageCreateInfo chained */
    int comp;      /* the app chained its own VkImageCompressionControlEXT */
    int fmt_list;  /* a format list is chained */
    uint32_t list_ok; /* every format of that list is RGBA8/BGRA8 UNORM/SRGB of the same channel order (twin only) */
} ht_create;

/* 1: a texture the fixed rate may hold. 2D (type 1), optimal (tiling 0), one sample, usage within SAMPLED (0x4) | TRANSFER_SRC (0x1) |
 * TRANSFER_DST (0x2), no flags but MUTABLE_FORMAT (0x8) with a twin-only format list, no external memory, no app compression struct,
 * at least HT_MIN_BYTES at level 0 */
static inline int ht_candidate(const ht_create *c)
{
    if (!ht_format(c->format) || c->type != 1 || c->tiling != 0 || c->samples != 1 || c->depth != 1) return 0;
    if (c->usage & ~0x7u) return 0;
    if (!(c->usage & 0x4u)) return 0;
    if (c->flags & ~0x8u) return 0;
    if ((c->flags & 0x8u) && !(c->fmt_list && c->list_ok)) return 0;
    if (c->ext_mem || c->comp) return 0;
    return (uint64_t)c->w * c->h * 4u >= HT_MIN_BYTES;
}

/* bytes of the full-rate texture (level 0..mips-1, layers) */
static inline uint64_t ht_bytes(const ht_create *c)
{
    uint64_t t = 0;
    uint32_t w = c->w, h = c->h;
    for (uint32_t m = 0; m < (c->mips ? c->mips : 1); m++) {
        t += (uint64_t)w * h * 4u;
        w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1;
    }
    return t * (c->layers ? c->layers : 1);
}

/* 1: past the exact share (held = bytes of candidates already alive at full or half rate counted at full) */
/* the exact budget in MB: VKBRIDGE_HALFTEX_EXACT_MB (a whole number 0..65536; 0 = every candidate at the fixed rate), else by RAM:
 * 64 under 8 GB, 256 from 8 GB or when the RAM is not known */
static inline unsigned ht_exact_mb(const char *v, uint64_t ram_mb)
{
    const unsigned def = ram_mb && ram_mb < HT_SMALL_UNDER_MB ? HT_EXACT_SMALL_MB : HT_EXACT_MB;
    if (!v || !*v) return def;
    unsigned long n = 0;
    for (const char *p = v; *p; p++) {
        if (*p < '0' || *p > '9' || n > 65536) return def;
        n = n * 10 + (unsigned long)(*p - '0');
    }
    return n <= 65536 ? (unsigned)n : def;
}
static inline int ht_past_exact_mb(uint64_t held, unsigned mb) { return held >= (uint64_t)mb * 1048576u; }
static inline int ht_past_exact(uint64_t held) { return ht_past_exact_mb(held, HT_EXACT_MB); }

#endif
