/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * TEXCOMPRESS rules (no Vulkan calls here; host-tested in tests/texcompress/test_core.c). server_texcompress.c audits large
 * RGBA8/BGRA8 textures per signature (format, extent, mips, layers, usage, flags, view formats) and, from a later start, may store
 * the clean ones as ASTC 4x4 (stage 2). A signature is applied only when every earlier start saw it uploaded whole, never read back,
 * never viewed with a foreign format, and its content is neither pixel art / text (flat hard-edged 4x4 blocks) nor noise: ASTC 4x4
 * shifts the colours of 2-6 colour hard-edged blocks visibly (pixel-art atlases 40 %, text UI 64-80 % of their blocks; painted
 * textures 0-1 %, measured 12-04 on the bridge's own encoder).
 */
#ifndef VKB_TEXCOMPRESS_CORE_H
#define VKB_TEXCOMPRESS_CORE_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { TC_OK = 0, TC_SMALL = 1, TC_NO = 2 };
#define TC_MIN_PIXELS (256u * 256u)   /* smaller images save too little to be worth a signature */
#define TC_MAX_VIEW_FORMATS 8

typedef struct tc_create {
    uint32_t format, type, tiling, samples, usage, flags, w, h, d, mips, layers;
    int external;                                /* external memory, DRM modifier, or anything chained we do not know */
    uint32_t n_view_formats, view_formats[TC_MAX_VIEW_FORMATS];
} tc_create;

typedef struct tc_content { uint32_t blocks, flat_hard, noise, solid; } tc_content;   /* solid: one-colour blocks, not written to the file */

typedef struct tc_sig { uint32_t format, w, h, mips, layers, usage, flags, views; } tc_sig;

typedef struct tc_verdict {
    uint32_t sessions, made, readback, partial, reupload, foreign_view, late;
    tc_content c;
} tc_verdict;

/* RGBA8 (37 UNORM, 43 SRGB) or BGRA8 (44 UNORM, 50 SRGB): the UNORM/SRGB twin of the same order */
static inline int tc_rgba_class(uint32_t f) { return (f == 37 || f == 43) ? 1 : (f == 44 || f == 50) ? 2 : 0; }

static inline int tc_candidate(const tc_create *c)
{
    const uint32_t usage_ok = 0x1 | 0x2 | 0x4;           /* TRANSFER_SRC | TRANSFER_DST | SAMPLED */
    const uint32_t flags_ok = 0x8 | 0x400;               /* MUTABLE_FORMAT (view formats checked below); ALIAS (vkd3d-proton's placed
                                                          * textures: identical aliases share a signature, so a decision) */
    int cls = tc_rgba_class(c->format);
    if (!cls || c->type != 1 || c->tiling != 0 || c->samples != 1 || c->external) return TC_NO;
    if (c->usage & ~usage_ok || !(c->usage & 0x4) || c->flags & ~flags_ok) return TC_NO;
    if (c->n_view_formats > TC_MAX_VIEW_FORMATS) return TC_NO;
    for (uint32_t i = 0; i < c->n_view_formats; i++)
        if (tc_rgba_class(c->view_formats[i]) != cls) return TC_NO;
    if ((uint64_t)c->w * c->h < TC_MIN_PIXELS) return TC_SMALL;
    return TC_OK;
}

static inline uint32_t tc_views_hash(const tc_create *c)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < c->n_view_formats && i < TC_MAX_VIEW_FORMATS; i++) { h ^= c->view_formats[i]; h *= 16777619u; }
    return c->n_view_formats ? h : 0;
}

/* Counts 4x4 blocks of an RGBA8/BGRA8 picture (every stride-th block in both directions): flat-hard = 2..6 distinct colours with
 * a colour channel span >= 64 (pixel art, text, UI edges); noise = >= 12 distinct colours with a span >= 128. */
static inline void tc_sample(tc_content *k, const uint8_t *px, uint32_t w, uint32_t h, uint32_t pitch, uint32_t stride)
{
    if (!stride) stride = 1;
    for (uint32_t by = 0; by + 4 <= h; by += 4 * stride)
        for (uint32_t bx = 0; bx + 4 <= w; bx += 4 * stride) {
            uint32_t col[16], n = 0;
            int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
            for (uint32_t y = 0; y < 4; y++)
                for (uint32_t x = 0; x < 4; x++) {
                    const uint8_t *p = px + (size_t)(by + y) * pitch + (size_t)(bx + x) * 4;
                    uint32_t v; memcpy(&v, p, 4);
                    uint32_t i = 0;
                    while (i < n && col[i] != v) i++;
                    if (i == n) col[n++] = v;
                    for (int ch = 0; ch < 3; ch++) { if (p[ch] < lo[ch]) lo[ch] = p[ch]; if (p[ch] > hi[ch]) hi[ch] = p[ch]; }
                }
            int span = 0;
            for (int ch = 0; ch < 3; ch++) if (hi[ch] - lo[ch] > span) span = hi[ch] - lo[ch];
            k->blocks++;
            if (n == 1) k->solid++;
            if (n >= 2 && n <= 6 && span >= 64) k->flat_hard++;
            else if (n >= 12 && span >= 128) k->noise++;
        }
}

/* A sample counts when it has at least 32 blocks of more than one colour: staging read before the game wrote it reads as zeros
 * (no such block), while a sprite or UI atlas that is mostly transparent still shows its sprites (a 2026-12 Unity game's:
 * the old 'under half one-colour' rule turned away 9 samples of 10). One-colour blocks are exact in ASTC either way. */
#define TC_MIN_VISIBLE 32u
static inline int tc_sample_usable(const tc_content *k) { return k->blocks >= k->solid + TC_MIN_VISIBLE; }

/* The sample counted over its visible (not one-colour) blocks only, before it is kept: the pixel-art / noise shares are of what
 * the texture shows, not diluted by its transparent space. */
static inline void tc_visible(tc_content *k) { k->blocks -= k->solid; k->solid = 0; }

/* Left as it is: never sampled, >= 10 % flat-hard blocks, or >= 1 % noise blocks. */
static inline int tc_skip(const tc_content *k)
{
    if (!k->blocks) return 1;
    return (uint64_t)k->flat_hard * 10 >= k->blocks || (uint64_t)k->noise * 100 >= k->blocks;
}

static inline int tc_sig_eq(const tc_sig *a, const tc_sig *b) { return !memcmp(a, b, sizeof *a); }

static inline void tc_line(char *out, size_t cap, const tc_sig *s, const tc_verdict *v)
{
    snprintf(out, cap, "tc1 %u %u %u %u %u 0x%x 0x%x 0x%x %u %u %u %u %u %u %u %u %u %u\n", s->format, s->w, s->h, s->mips, s->layers,
             s->usage, s->flags, s->views, v->sessions, v->made, v->readback, v->partial, v->reupload, v->foreign_view, v->late,
             v->c.blocks, v->c.flat_hard, v->c.noise);
}

/* 1 = a verdict line, 0 = not one (comment, old or broken line: ignored) */
static inline int tc_parse(const char *line, tc_sig *s, tc_verdict *v)
{
    memset(s, 0, sizeof *s); memset(v, 0, sizeof *v);
    return sscanf(line, "tc1 %u %u %u %u %u %x %x %x %u %u %u %u %u %u %u %u %u %u", &s->format, &s->w, &s->h, &s->mips, &s->layers,
                  &s->usage, &s->flags, &s->views, &v->sessions, &v->made, &v->readback, &v->partial, &v->reupload,
                  &v->foreign_view, &v->late, &v->c.blocks, &v->c.flat_hard, &v->c.noise) == 18;
}

static inline void tc_merge(tc_verdict *into, const tc_verdict *v)
{
    into->sessions += v->sessions; into->made += v->made;
    into->readback |= v->readback; into->partial |= v->partial; into->reupload |= v->reupload;
    into->foreign_view |= v->foreign_view; into->late |= v->late;
    into->c.blocks += v->c.blocks; into->c.flat_hard += v->c.flat_hard; into->c.noise += v->c.noise;
}

/* Stored as ASTC from the next start: seen in an earlier start, sampled, and nothing ever spoke against it. */
static inline int tc_apply(const tc_verdict *v)
{
    return v->sessions >= 1 && !v->readback && !v->partial && !v->reupload && !v->foreign_view && !v->late && !tc_skip(&v->c);
}

/* Is TEXCOMPRESS on? env = VKBRIDGE_TEX_COMPRESS (NULL: unset), ram_mb = MemTotal in MB (0: unknown).
 * 0: off; 1: on by the switch (1, learn, ...); 2: on by RAM (auto). */
#define TC_AUTO_UNDER_MB 9216u
static inline int tc_wanted(const char *env, uint64_t ram_mb)
{
    if (env && *env && strcmp(env, "auto")) return strcmp(env, "0") ? 1 : 0;
    return ram_mb && ram_mb < TC_AUTO_UNDER_MB ? 2 : 0;   /* 8 GB phones: their low-memory kills are big RGBA8 sets (a census of player logs) */
}

#endif
