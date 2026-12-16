#include "content_sample.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct {
    int frames, samples, one, varied, kind;
    uint32_t colour;
} g_cs = {.kind = -1};

void cs_reset(void) {
    g_cs.frames = g_cs.samples = g_cs.one = g_cs.varied = 0;
    g_cs.kind = -1;
    g_cs.colour = 0;
}

int cs_want(void) {
    if (g_cs.frames >= CS_FRAMES) return 0;
    return g_cs.frames++ % CS_EVERY == 0;
}

static int luma(uint32_t p) {
    int b = p & 0xff, g = (p >> 8) & 0xff, r = (p >> 16) & 0xff;
    return (r * 299 + g * 587 + b * 114) / 1000;
}

int cs_classify(const uint32_t *bgra, int n, uint32_t *colour, int *lmin, int *lmax) {
    int lo = 255, hi = 0, same = 1;
    const uint32_t first = n > 0 ? bgra[0] : 0;
    for (int i = 0; i < n; i++) {
        const uint32_t p = bgra[i];
        for (int s = 0; s < 24; s += 8)
            if (abs((int)((p >> s) & 0xff) - (int)((first >> s) & 0xff)) > 2) same = 0;
        const int l = luma(p);
        if (l < lo) lo = l;
        if (l > hi) hi = l;
    }
    if (colour) *colour = first & 0xffffff;
    if (lmin) *lmin = n > 0 ? lo : 0;
    if (lmax) *lmax = n > 0 ? hi : 0;
    return same;
}

void cs_feed(const uint32_t *bgra, int n, int src_w, int src_h, char *out, size_t len) {
    out[0] = 0;
    uint32_t colour;
    int lo, hi;
    const int one = cs_classify(bgra, n, &colour, &lo, &hi);
    g_cs.samples++;
    if (one) g_cs.one++; else g_cs.varied++;
    /* no further sample in this window: the one at frames - 1 + CS_EVERY would be past it */
    const int last = g_cs.frames - 1 + CS_EVERY >= CS_FRAMES;
    const int changed = g_cs.kind != one || (one && colour != g_cs.colour);
    size_t at = 0;
    if (changed) {
        if (one)
            at = (size_t)snprintf(out, len, "frame %d (%dx%d): the picture is one colour #%06x%s", g_cs.frames - 1, src_w, src_h,
                                  colour, colour == 0 ? " (black)" : "");
        else
            at = (size_t)snprintf(out, len, "frame %d (%dx%d): the picture has content (luma %d..%d)", g_cs.frames - 1, src_w,
                                  src_h, lo, hi);
    }
    if (last && at < len)
        snprintf(out + at, len - at, "%sfirst %d frames checked: %d samples, one colour in %d, content in %d", at ? "; " : "",
                 g_cs.frames, g_cs.samples, g_cs.one, g_cs.varied);
    g_cs.kind = one;
    g_cs.colour = colour;
}

/* ---- black while presenting (content_sample.h) ---- */
static struct {
    uint64_t last_ms, presents, presents_at_last;
    int rate, streak, episode, dark_in_episode;
} g_bw;

void bw_reset(void) { memset(&g_bw, 0, sizeof(g_bw)); }

void bw_present(void) { g_bw.presents++; }

int bw_want(uint64_t now_ms) {
    if (!g_bw.last_ms) {
        g_bw.last_ms = now_ms ? now_ms : 1;
        g_bw.presents_at_last = g_bw.presents;
        return 0;
    }
    if (now_ms < g_bw.last_ms + BW_EVERY_MS) return 0;
    const uint64_t dt = now_ms - g_bw.last_ms;
    g_bw.rate = (int)(((g_bw.presents - g_bw.presents_at_last) * 1000 + dt / 2) / dt);
    g_bw.last_ms = now_ms;
    g_bw.presents_at_last = g_bw.presents;
    return 1;
}

void bw_feed(const uint32_t *bgra, int n, uint64_t now_ms, char *out, size_t len) {
    (void)now_ms;
    out[0] = 0;
    if (n <= 0) return;
    uint64_t sum = 0;
    for (int i = 0; i < n; i++) sum += (uint64_t)luma(bgra[i]);
    const int dark = sum <= (uint64_t)BW_DARK * (uint64_t)n;
    if (!dark) {
        if (g_bw.episode) snprintf(out, len, "black ended after %d dark samples", g_bw.dark_in_episode);
        g_bw.streak = g_bw.episode = g_bw.dark_in_episode = 0;
        return;
    }
    if (g_bw.rate < BW_MIN_RATE) { g_bw.streak = 0; return; }   /* not presenting: a paused or idle picture is no black screen */
    g_bw.streak++;
    if (g_bw.episode) g_bw.dark_in_episode++;
    if (!g_bw.episode && g_bw.streak >= BW_NEED) {
        g_bw.episode = 1;
        g_bw.dark_in_episode = g_bw.streak;
        snprintf(out, len, "black: %d dark samples at %d presents/s", g_bw.streak, g_bw.rate);
    }
}
