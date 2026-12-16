/* Buffer-release bookkeeping for the diagnostics: see buffer_release.h. */
#include "buffer_release.h"

#include <stdio.h>
#include <string.h>

#define BREL_SLOTS 256 /* buffers followed (a few per swapchain); past it the oldest is forgotten */
#define BREL_LINES 200 /* per-event lines a session */

struct brel_entry {
    const void *buf;
    int held;            /* attached since its last release */
    int last_site;       /* the last release's site, -1 none */
    int64_t last_ns;     /* ... and when */
    uint64_t touched;    /* for the oldest-first eviction */
};

static struct brel_entry g_tab[BREL_SLOTS];
static uint64_t g_tick;
static unsigned g_sent[BREL_SITES], g_second[BREL_SITES], g_shown[BREL_SITES];
static unsigned g_lines;

static const char *const g_names[BREL_SITES] = {
    "paced-timer", "unpaced", "pace-nomem", "drop-dmabuf", "shm-copied", "pixel-copied",
    "cursor", "cursor-set", "idle-too-big", "idle-dropped", "unknown-buffer", "other", "state-replaced",
};

const char *brel_site_name(int site) { return site >= 0 && site < BREL_SITES ? g_names[site] : "?"; }

static struct brel_entry *find(const void *buf, int make) {
    struct brel_entry *empty = NULL, *oldest = NULL;
    for (int i = 0; i < BREL_SLOTS; i++) {
        struct brel_entry *e = &g_tab[i];
        if (e->buf == buf) return e;
        if (!e->buf) { if (!empty) empty = e; }
        else if (!oldest || e->touched < oldest->touched) oldest = e;
    }
    if (!make) return NULL;
    struct brel_entry *e = empty ? empty : oldest;
    memset(e, 0, sizeof(*e));
    e->buf = buf;
    e->last_site = -1;
    return e;
}

void brel_attached(const void *buf, int64_t now) {
    (void)now;
    if (!buf) return;
    struct brel_entry *e = find(buf, 1);
    e->held = 1;
    e->touched = ++g_tick;
}

static unsigned g_reattach, g_reattach_first;
static int64_t g_reattach_min_ns;

void brel_note_reattach(const void *buf, unsigned id, int main_window, int64_t now, int64_t frame_ns) {
    if (!buf || !main_window) return;
    struct brel_entry *e = find(buf, 0);
    if (e && !e->held && e->last_site >= 0 && now >= e->last_ns && now - e->last_ns <= frame_ns) {
        int64_t gap = now - e->last_ns;
        if (!g_reattach++ || gap < g_reattach_min_ns) g_reattach_min_ns = gap;
        if (g_reattach == 1) g_reattach_first = id;
    }
}

void brel_attached_on(const void *buf, unsigned id, int main_window, int64_t now, int64_t frame_ns) {
    brel_note_reattach(buf, id, main_window, now, frame_ns);
    brel_attached(buf, now);
}

int brel_release(const void *buf, int site, int still_shown, int64_t now, int *prev_site, int64_t *ago_ns) {
    if (site < 0 || site >= BREL_SITES) site = BREL_OTHER;
    g_sent[site]++;
    if (!buf) return BREL_OK;
    struct brel_entry *e = find(buf, 0);
    int ev = BREL_OK;
    if (e && !e->held && e->last_site >= 0) {
        ev = BREL_SECOND;
        g_second[site]++;
        if (prev_site) *prev_site = e->last_site;
        if (ago_ns) *ago_ns = now - e->last_ns;
    } else if (still_shown) {
        ev = BREL_STILL_SHOWN;
        g_shown[site]++;
    }
    if (!e) e = find(buf, 1); /* first seen at its release (attached before the bookkeeping saw it): normal */
    e->held = 0;
    e->last_site = site;
    e->last_ns = now;
    e->touched = ++g_tick;
    return ev;
}

void brel_forget(const void *buf) {
    struct brel_entry *e = buf ? find(buf, 0) : NULL;
    if (e) memset(e, 0, sizeof(*e));
}

static int counts(char *out, size_t cap, const unsigned *v) {
    int o = 0, any = 0;
    out[0] = 0;
    for (int i = 0; i < BREL_SITES && o < (int)cap - 32; i++)
        if (v[i]) o += snprintf(out + o, cap - (size_t)o, "%s%s %u", any++ ? ", " : "", g_names[i], v[i]);
    if (!any) snprintf(out, cap, "none");
    return any;
}

int brel_take_summary(char *out, size_t cap) {
    unsigned total = 0, second = 0, shown = 0;
    for (int i = 0; i < BREL_SITES; i++) total += g_sent[i], second += g_second[i], shown += g_shown[i];
    int notable = second || shown || g_reattach;
    if (notable && out && cap) {
        char a[300], b[300], c[300];
        counts(a, sizeof(a), g_sent);
        counts(b, sizeof(b), g_second);
        counts(c, sizeof(c), g_shown);
        int o = snprintf(out, cap, "buffer releases, last 10 s: %u sent (%s); %u with no attach since the buffer's previous release (%s); "
                         "%u sent while the buffer was shown again (%s)", total, a, second, b, shown, c);
        if (g_reattach && o > 0 && (size_t)o < cap)
            snprintf(out + o, cap - (size_t)o, "; %u released and attached again to the main window within one frame (first buffer %u, "
                     "shortest gap %.1f ms)", g_reattach, g_reattach_first, (double)g_reattach_min_ns / 1e6);
    }
    g_reattach = 0;
    memset(g_sent, 0, sizeof(g_sent));
    memset(g_second, 0, sizeof(g_second));
    memset(g_shown, 0, sizeof(g_shown));
    return notable;
}

int brel_line_allowed(void) { return g_lines < BREL_LINES ? (g_lines++, 1) : 0; }
