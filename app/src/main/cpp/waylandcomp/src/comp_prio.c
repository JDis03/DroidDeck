#define _POSIX_C_SOURCE 200809L
#include "comp_prio.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 2: a stalled window needs felt loss too. Version 1 records counted stalls on long waits alone, so they are not used. */
#define CPR_VERSION 2
#define CPR_FILE_MAX 2048

/* A value goes on one line: line breaks and '=' cannot reach the file. */
static void one_line(char *dst, size_t n, const char *src) {
    size_t i = 0;
    for (; src && src[i] && i + 1 < n; i++) dst[i] = (src[i] == '\n' || src[i] == '\r') ? ' ' : src[i];
    if (n) dst[i] = 0;
}

static int parse_uint(const char *v, unsigned *out) {
    if (!*v) return -1;
    char *end = NULL;
    errno = 0;
    unsigned long x = strtoul(v, &end, 10);
    if (errno || !end || *end || *v == '-' || x > 0xFFFFFFFFul) return -1;
    *out = (unsigned)x;
    return 0;
}

int cpr_record_parse(const char *text, struct cpr_record *r) {
    memset(r, 0, sizeof(*r));
    if (!text) return -1;
    enum { K_V = 1, K_GPU = 2, K_DRV = 4, K_NC = 8, K_NS = 16, K_HC = 32, K_HS = 64, K_ALL = 127 };
    unsigned seen = 0, version = 0;
    struct cpr_record t;
    memset(&t, 0, sizeof(t));
    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (!eol) return -1;   /* every line ends: a file cut short does not */
        char line[256];
        if (len >= sizeof(line)) return -1;
        memcpy(line, p, len);
        line[len] = 0;
        p = eol + 1;
        if (!len) continue;
        char *eq = strchr(line, '=');
        if (!eq) return -1;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        unsigned bit = 0;
        int bad = 0;
        if (!strcmp(k, "v")) { bit = K_V; bad = parse_uint(v, &version); }
        else if (!strcmp(k, "gpu")) { bit = K_GPU; one_line(t.gpu, sizeof(t.gpu), v); }
        else if (!strcmp(k, "driver")) { bit = K_DRV; one_line(t.driver, sizeof(t.driver), v); }
        else if (!strcmp(k, "normal_clean")) { bit = K_NC; bad = parse_uint(v, &t.normal_clean); }
        else if (!strcmp(k, "normal_stalled")) { bit = K_NS; bad = parse_uint(v, &t.normal_stalled); }
        else if (!strcmp(k, "high_clean")) { bit = K_HC; bad = parse_uint(v, &t.high_clean); }
        else if (!strcmp(k, "high_stalled")) { bit = K_HS; bad = parse_uint(v, &t.high_stalled); }
        else continue;   /* a key from a later build: ignored */
        if (bad || (seen & bit)) return -1;
        seen |= bit;
    }
    if (seen != K_ALL || !t.gpu[0] || !t.driver[0]) return -1;
    if (version != CPR_VERSION) return -2;   /* whole, but its verdicts came from another rule: *r stays empty */
    *r = t;
    return 0;
}

int cpr_record_format(const struct cpr_record *r, char *out, size_t n) {
    char gpu[sizeof(r->gpu)], drv[sizeof(r->driver)];
    one_line(gpu, sizeof(gpu), r->gpu);
    one_line(drv, sizeof(drv), r->driver);
    int k = snprintf(out, n, "v=%d\ngpu=%s\ndriver=%s\nnormal_clean=%u\nnormal_stalled=%u\nhigh_clean=%u\nhigh_stalled=%u\n",
                     CPR_VERSION, gpu, drv, r->normal_clean, r->normal_stalled, r->high_clean, r->high_stalled);
    if (k < 0 || (size_t)k >= n) {
        if (n) out[0] = 0;
        return -1;
    }
    return k;
}

static void empty_for(struct cpr_record *r, const char *gpu, const char *driver) {
    memset(r, 0, sizeof(*r));
    one_line(r->gpu, sizeof(r->gpu), gpu ? gpu : "");
    one_line(r->driver, sizeof(r->driver), driver ? driver : "");
}

int cpr_record_load(const char *path, const char *gpu, const char *driver, struct cpr_record *r) {
    empty_for(r, gpu, driver);
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return CPR_LOAD_MISSING;
    char buf[CPR_FILE_MAX + 1];
    size_t got = fread(buf, 1, CPR_FILE_MAX + 1, f);
    fclose(f);
    if (got > CPR_FILE_MAX) return CPR_LOAD_CORRUPT;
    buf[got] = 0;
    if (strlen(buf) != got) return CPR_LOAD_CORRUPT;   /* a NUL inside */
    struct cpr_record t;
    const int parsed = cpr_record_parse(buf, &t);
    if (parsed == -2) return CPR_LOAD_OLD_FORMAT;
    if (parsed != 0) return CPR_LOAD_CORRUPT;
    if (strcmp(t.gpu, r->gpu) || strcmp(t.driver, r->driver)) return CPR_LOAD_OTHER_DRIVER;
    *r = t;
    return CPR_LOAD_OK;
}

int cpr_record_save(const char *path, const struct cpr_record *r) {
    char text[CPR_FILE_MAX], tmp[1024];
    int n = cpr_record_format(r, text, sizeof(text));
    if (n < 0 || !path || snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    ssize_t w = write(fd, text, (size_t)n);
    int bad = w != n;
    if (close(fd) != 0) bad = 1;
    if (bad || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

const char *cpr_load_name(int load) {
    switch (load) {
    case CPR_LOAD_OK: return "loaded";
    case CPR_LOAD_MISSING: return "none yet";
    case CPR_LOAD_CORRUPT: return "damaged, started over";
    case CPR_LOAD_OTHER_DRIVER: return "made under another GPU or driver, started over";
    case CPR_LOAD_OLD_FORMAT: return "made by an older rule (long fence waits alone), started over";
    }
    return "?";
}

int cpr_gpu_seeded(const char *gpu) {
    return gpu && strstr(gpu, "G925") != NULL;
}

static void say(char *reason, size_t n, const char *fmt, unsigned a, unsigned b) {
    if (reason && n) snprintf(reason, n, fmt, a, b);
}

int cpr_wants_high(const char *prop, const struct cpr_record *rec, const char *gpu, const char *driver, char *reason,
                   size_t reason_n) {
    if (prop && !strcmp(prop, "0")) { say(reason, reason_n, "debug.droiddeck.comp_prio=0", 0, 0); return 0; }
    if (prop && !strcmp(prop, "1")) { say(reason, reason_n, "debug.droiddeck.comp_prio=1", 0, 0); return 1; }
    struct cpr_record none;
    char g[sizeof(none.gpu)], d[sizeof(none.driver)];
    one_line(g, sizeof(g), gpu ? gpu : "");
    one_line(d, sizeof(d), driver ? driver : "");
    if (!rec || strcmp(rec->gpu, g) || strcmp(rec->driver, d)) {
        memset(&none, 0, sizeof(none));
        rec = &none;
    }
    if (rec->high_stalled > rec->high_clean) {
        say(reason, reason_n, "HIGH did not help here: %u of %u HIGH sessions still stalled", rec->high_stalled,
            rec->high_stalled + rec->high_clean);
        return 0;
    }
    if (rec->normal_stalled) {
        say(reason, reason_n, "%u of %u NORMAL sessions stalled on this GPU and driver", rec->normal_stalled,
            rec->normal_stalled + rec->normal_clean);
        return 1;
    }
    if (!rec->normal_clean && cpr_gpu_seeded(gpu)) {
        say(reason, reason_n, "Mali-G925 class, no NORMAL session recorded yet", 0, 0);
        return 1;
    }
    if (rec->normal_clean) say(reason, reason_n, "no stall recorded (%u clean NORMAL sessions)", rec->normal_clean, 0);
    else say(reason, reason_n, "no stall recorded", 0, 0);
    return 0;
}

void cpr_session_start(struct cpr_session *s, int high) {
    memset(s, 0, sizeof(*s));
    s->high = high ? 1 : 0;
}

int cpr_session_window(struct cpr_session *s, unsigned long_waits, unsigned game_frames, unsigned lost_frames) {
    /* lost >= CPR_LOST_PCT % of the window's game frames, in 64 bits (no overflow); a menu window never counts. */
    const int felt = game_frames >= CPR_PLAY_FRAMES &&
                     (uint64_t)lost_frames * 100u >= (uint64_t)game_frames * (uint64_t)CPR_LOST_PCT;
    if (long_waits >= CPR_LONG_WAITS_PER_WINDOW && felt) s->stalled_windows++;
    if (game_frames >= CPR_PLAY_FRAMES) s->play_windows++;
    if (s->verdict != CPR_STALLED && s->stalled_windows >= CPR_STALL_WINDOWS) {
        s->verdict = CPR_STALLED;
        return 1;
    }
    if (s->verdict == CPR_NONE && s->play_windows >= CPR_CLEAN_PLAY_WINDOWS && s->stalled_windows < CPR_STALL_WINDOWS) {
        s->verdict = CPR_CLEAN;
        return 1;
    }
    return 0;
}

void cpr_record_count(struct cpr_record *r, int high, int old_verdict, int new_verdict) {
    unsigned *clean = high ? &r->high_clean : &r->normal_clean;
    unsigned *stalled = high ? &r->high_stalled : &r->normal_stalled;
    if (old_verdict == new_verdict) return;
    if (old_verdict == CPR_CLEAN && *clean) (*clean)--;
    if (old_verdict == CPR_STALLED && *stalled) (*stalled)--;
    if (new_verdict == CPR_CLEAN) (*clean)++;
    if (new_verdict == CPR_STALLED) (*stalled)++;
}

const char *cpr_verdict_name(int verdict) {
    if (verdict == CPR_CLEAN) return "CLEAN";
    if (verdict == CPR_STALLED) return "STALLED";
    return "none yet";
}

int cpr_priority_ext(int want_high, int has_khr, int has_ext) {
    if (!want_high) return CPR_PRIO_NONE;
    if (has_khr) return CPR_PRIO_KHR;
    if (has_ext) return CPR_PRIO_EXT;
    return CPR_PRIO_NONE;
}

const char *cpr_priority_ext_name(int which) {
    if (which == CPR_PRIO_KHR) return "VK_KHR_global_priority";
    if (which == CPR_PRIO_EXT) return "VK_EXT_global_priority";
    return NULL;
}
