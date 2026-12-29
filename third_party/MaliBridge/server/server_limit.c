/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What limits the frame rate: GPU busy windows, per-thread CPU shares, the classifier and its summary. See server_limit.h.
 * No dependency on the rest of the server.
 */
#define _GNU_SOURCE
#include "server_limit.h"

#include <ctype.h>
#include <stdarg.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

int lm_parse_mode(const char *v)
{
    if (!v || !*v) return LM_MODE_OFF;
    if (!strcmp(v, "1") || !strcasecmp(v, "on") || !strcasecmp(v, "all") || !strcasecmp(v, "true")) return LM_MODE_ALL;
    if (!strcasecmp(v, "gpu")) return LM_MODE_GPU;
    if (!strcasecmp(v, "cpu")) return LM_MODE_CPU;
    return LM_MODE_OFF;
}

/* ------------------------------------------------------------------ GPU */

lm_gpu_win lm_gpu_window(double active, double cycles, uint64_t ts_start, uint64_t ts_end)
{
    lm_gpu_win w = {0, 0, 0};
    if (!(ts_end > ts_start) || !(active >= 0) || !(cycles >= 0)) return w;
    double secs = (double)(ts_end - ts_start) / 1e9;
    w.valid = 1;
    w.mhz = cycles / secs / 1e6;
    w.busy = cycles > 0 ? 100.0 * active / cycles : 0; /* no cycles counted: the GPU was off */
    if (w.busy > 100.0) w.busy = 100.0;
    return w;
}

static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static lm_gpu_snap gpu_tot;

void lm_gpu_feed(double active, double cycles, double secs, double now_mono)
{
    if (!(active >= 0) || !(cycles >= 0) || !(secs > 0)) return;
    pthread_mutex_lock(&gpu_lock);
    gpu_tot.active += active;
    gpu_tot.cycles += cycles;
    gpu_tot.secs += secs;
    gpu_tot.t_mono = now_mono;
    gpu_tot.n++;
    pthread_mutex_unlock(&gpu_lock);
}

int lm_gpu_snapshot(lm_gpu_snap *s, double now_mono)
{
    pthread_mutex_lock(&gpu_lock);
    *s = gpu_tot;
    pthread_mutex_unlock(&gpu_lock);
    return s->n > 0 && now_mono - s->t_mono <= LM_STALE_S;
}

lm_gpu_win lm_gpu_delta(const lm_gpu_snap *prev, const lm_gpu_snap *cur)
{
    lm_gpu_win w = {0, 0, 0};
    if (cur->n <= prev->n || !(cur->secs > prev->secs)) return w;
    double secs = cur->secs - prev->secs, act = cur->active - prev->active, cy = cur->cycles - prev->cycles;
    w.valid = 1;
    w.mhz = cy > 0 ? cy / secs / 1e6 : 0;
    w.busy = cy > 0 ? 100.0 * act / cy : 0;
    if (w.busy > 100.0) w.busy = 100.0;
    return w;
}

void lm_gpu_reset(void)
{
    pthread_mutex_lock(&gpu_lock);
    memset(&gpu_tot, 0, sizeof(gpu_tot));
    pthread_mutex_unlock(&gpu_lock);
}

/* ------------------------------------------------------------------ CPU threads */

int lm_parse_stat(const char *line, uint64_t *ticks, char comm[16])
{
    const char *open = strchr(line, '(');
    const char *close = strrchr(line, ')');
    if (!open || !close || close < open) return 0;
    size_t n = (size_t)(close - open - 1);
    if (n > 15) n = 15;
    memcpy(comm, open + 1, n);
    comm[n] = 0;
    const char *p = close + 1;
    /* fields after the comm: 3 state, 4 ppid, ... 14 utime, 15 stime */
    unsigned long long ut = 0, st = 0;
    for (int f = 3; f <= 15; f++) {
        while (*p == ' ') p++;
        if (!*p) return 0;
        if (f == 14 || f == 15) {
            char *e;
            unsigned long long v = strtoull(p, &e, 10);
            if (e == p) return 0;
            if (f == 14) ut = v;
            else st = v;
        }
        while (*p && *p != ' ') p++;
    }
    *ticks = ut + st;
    return 1;
}

int lm_is_background(const char *comm)
{
    static const char *const pat[] = {"shader", "compil", "transcod", "fossil", "audio", "pulse", "alsa", "mixer"};
    for (size_t i = 0; i < sizeof(pat) / sizeof(pat[0]); i++)
        if (strcasestr(comm, pat[i])) return 1;
    return 0;
}

static int read_stat(const char *path, uint64_t *ticks, char comm[16])
{
    char b[640];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return 0;
    b[n] = 0;
    return lm_parse_stat(b, ticks, comm);
}

int lm_thr_scan(lm_thr *t, const char *root, int pid, double now, long clk_tck)
{
    char dir[400];
    snprintf(dir, sizeof(dir), "%.300s/%d/task", root, pid);
    DIR *d = opendir(dir);
    if (!d) {
        t->ok = 0;
        t->hot = -1;
        return -1;
    }
    double dt = now - t->t_last;
    int have_dt = t->primed && dt > 0.2 && clk_tck > 0;
    lm_th old[LM_MAX_THREADS];
    int nold = t->n;
    memcpy(old, t->th, sizeof(lm_th) * (size_t)nold);
    t->n = 0;
    t->overflow = 0;
    t->hot = have_dt ? 0 : -1;
    t->bg = have_dt ? 0 : -1;
    t->hot_name[0] = t->bg_name[0] = 0;
    t->hot_tid = 0;
    int read_n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        int tid = atoi(e->d_name);
        if (tid <= 0) continue;
        char path[500];
        snprintf(path, sizeof(path), "%.300s/%d/stat", dir, tid);
        uint64_t ticks;
        char comm[16];
        if (!read_stat(path, &ticks, comm)) continue;
        read_n++;
        if (t->n >= LM_MAX_THREADS) {
            t->overflow++;
            continue;
        }
        lm_th *nt = &t->th[t->n++];
        nt->tid = tid;
        nt->ticks = ticks;
        nt->seen = 1;
        memcpy(nt->comm, comm, sizeof(nt->comm));
        if (!have_dt) continue;
        uint64_t before = 0;
        int known = 0;
        for (int i = 0; i < nold; i++)
            if (old[i].tid == tid && old[i].ticks <= ticks) { /* a smaller count: the tid was reused by a new thread */
                before = old[i].ticks;
                known = 1;
                break;
            }
        (void)known; /* a thread born since the last scan has used all its ticks in this interval */
        double share = ticks > before ? 100.0 * (double)(ticks - before) / ((double)clk_tck * dt) : 0;
        if (share > 100.0) share = 100.0;
        if (lm_is_background(comm)) {
            if (share > t->bg) {
                t->bg = share;
                memcpy(t->bg_name, comm, sizeof(t->bg_name));
            }
        } else if (share > t->hot) {
            t->hot = share;
            t->hot_tid = tid;
            memcpy(t->hot_name, comm, sizeof(t->hot_name));
        }
    }
    closedir(d);
    t->ok = read_n > 0;
    t->t_last = now;
    if (t->ok) t->primed = 1;
    if (!t->ok) t->hot = t->bg = -1;
    return read_n;
}

/* ------------------------------------------------------------------ classifier */

const char *const lm_class_name[LM_NCLASS] = {"waiting", "GPU", "CPU", "GPU and CPU both", "compiling", "not the CPU", "not the GPU"};

int lm_classify(double busy, double hot, double bg)
{
    int hg = busy >= 0, hc = hot >= 0;
    double sg = hg ? busy / LM_GPU_SAT : 0, sc = hc ? hot / LM_CPU_SAT : 0;
    if (!hg && !hc) return -1;
    if (hg && hc) {
        if (sg >= 1.0 && sc >= 1.0) return LM_BOTH;
        if (sg < LM_MIN_SCORE && sc < LM_MIN_SCORE) return bg >= LM_BG_BUSY ? LM_COMPILE : LM_WAIT;
        return sg >= sc ? LM_GPU : LM_CPU;
    }
    if (hg) return sg >= LM_MIN_SCORE ? LM_GPU : LM_NOT_GPU;
    return sc >= LM_MIN_SCORE ? LM_CPU : LM_NOT_CPU;
}

/* ------------------------------------------------------------------ per-process summary */

static int bucket(double v)
{
    int b = (int)(v / 5.0 + 0.5);
    return b < 0 ? 0 : b > 20 ? 20 : b;
}

void lm_stats_add(lm_stats *s, double dt, int cls, double busy, double mhz, double hot, const char *hot_name)
{
    if (cls < 0 || cls >= LM_NCLASS || !(dt > 0)) return;
    s->secs += dt;
    s->t[cls] += dt;
    s->ticks++;
    if (busy >= 0) {
        s->busy_hist[bucket(busy)]++;
        s->busy_n++;
        if (mhz > 0) {
            s->mhz_sum += mhz;
            s->mhz_n++;
        }
    }
    if (hot >= 0) {
        s->hot_hist[bucket(hot)]++;
        s->hot_n++;
        if (hot > s->hot_max) s->hot_max = hot;
    }
    if ((cls == LM_CPU || cls == LM_BOTH) && hot_name && *hot_name) {
        int slot = -1, small = 0;
        for (int i = 0; i < LM_NAMES; i++) {
            if (!strcmp(s->names[i].name, hot_name)) {
                slot = i;
                break;
            }
            if (s->names[i].t < s->names[small].t) small = i;
        }
        if (slot < 0) {
            slot = small;
            memset(&s->names[slot], 0, sizeof(s->names[slot]));
            snprintf(s->names[slot].name, sizeof(s->names[slot].name), "%s", hot_name);
        /* thread names are the game's own text, written into a report line: plain characters only */
        for (char *c = s->names[slot].name; *c; c++)
            if (!isalnum((unsigned char)*c) && !strchr("._-+ ", *c)) *c = '?';
        }
        s->names[slot].t += dt;
        if (hot > s->names[slot].max) s->names[slot].max = hot;
    }
}

double lm_hist_median(const uint32_t *h, uint32_t n)
{
    if (!n) return -1;
    uint32_t seen = 0;
    for (int i = 0; i < 21; i++) {
        seen += h[i];
        if (seen * 2 >= n) return i * 5.0;
    }
    return 100.0;
}

int lm_headline(const lm_stats *s)
{
    if (!(s->secs > 0)) return -1;
    int best = -1;
    for (int c = 0; c < LM_NCLASS; c++)
        if (s->t[c] * 2 > s->secs && (best < 0 || s->t[c] > s->t[best])) best = c;
    return best;
}

static int top_name(const lm_stats *s)
{
    int best = -1;
    for (int i = 0; i < LM_NAMES; i++)
        if (s->names[i].name[0] && (best < 0 || s->names[i].t > s->names[best].t)) best = i;
    return best;
}

typedef struct {
    char *p;
    size_t cap, len;
} sb;

static void sbf(sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sbf(sb *b, const char *fmt, ...)
{
    if (b->len + 1 >= b->cap) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (n > 0) b->len = b->len + (size_t)n < b->cap ? b->len + (size_t)n : b->cap - 1;
}

size_t lm_text(const lm_stats *s, char *out, size_t cap)
{
    if (!cap) return 0;
    out[0] = 0;
    if (s->secs < LM_MIN_SECONDS) return 0;
    sb b = {out, cap, 0};
    int head = lm_headline(s);
    sbf(&b, "limited by: ");
    if (head >= 0 && head != LM_WAIT && head != LM_BOTH && head != LM_NOT_CPU && head != LM_NOT_GPU)
        sbf(&b, "mostly %s (%.0f%% of the %.0f s sampled)", lm_class_name[head], 100.0 * s->t[head] / s->secs, s->secs);
    else if (head >= 0) sbf(&b, "%s (%.0f%% of the %.0f s sampled)", lm_class_name[head], 100.0 * s->t[head] / s->secs, s->secs);
    else sbf(&b, "mixed (%.0f s sampled)", s->secs);
    int first = 1;
    for (int c = 0; c < LM_NCLASS; c++) {
        if (c == head || !(s->t[c] > 0) || 100.0 * s->t[c] / s->secs < 1.0) continue;
        sbf(&b, "%s%s %.0f%%", first ? ", otherwise " : ", ", lm_class_name[c], 100.0 * s->t[c] / s->secs);
        first = 0;
    }
    int tn = top_name(s);
    if (tn >= 0 && s->t[LM_CPU] + s->t[LM_BOTH] > 0)
        sbf(&b, "; CPU side: thread %s (up to %.0f%% of a core)", s->names[tn].name, s->names[tn].max);
    double bm = lm_hist_median(s->busy_hist, s->busy_n), hm = lm_hist_median(s->hot_hist, s->hot_n);
    if (bm >= 0) {
        sbf(&b, "; GPU busy median %.0f%%", bm);
        if (s->mhz_n) sbf(&b, " (average clock while busy %.0f MHz, GPU-wide)", s->mhz_sum / s->mhz_n);
    } else sbf(&b, "; GPU busy unknown");
    if (hm >= 0) sbf(&b, "; hottest game thread median %.0f%%, at most %.0f%% of a core", hm, s->hot_max);
    else sbf(&b, "; CPU threads unreadable");
    return b.len;
}

size_t lm_json(const lm_stats *s, char *out, size_t cap)
{
    if (!cap) return 0;
    out[0] = 0;
    sb b = {out, cap, 0};
    double bm = lm_hist_median(s->busy_hist, s->busy_n), hm = lm_hist_median(s->hot_hist, s->hot_n);
    int head = s->secs >= LM_MIN_SECONDS ? lm_headline(s) : -2;
    const char *v = head == -2 ? "too short" : head < 0 ? "mixed" : lm_class_name[head];
    sbf(&b, "{\"seconds\": %.1f, \"verdict\": \"%s\"", s->secs, v);
    static const char *const key[LM_NCLASS] = {"wait_s", "gpu_s", "cpu_s", "both_s", "compile_s", "not_cpu_s", "not_gpu_s"};
    for (int c = 0; c < LM_NCLASS; c++) sbf(&b, ", \"%s\": %.1f", key[c], s->t[c]);
    if (bm >= 0) sbf(&b, ", \"gpu_busy_median\": %.0f", bm);
    else sbf(&b, ", \"gpu_busy_median\": null");
    if (s->mhz_n) sbf(&b, ", \"gpu_mhz_avg\": %.0f", s->mhz_sum / s->mhz_n);
    else sbf(&b, ", \"gpu_mhz_avg\": null");
    if (hm >= 0) sbf(&b, ", \"hot_thread_median\": %.0f, \"hot_thread_max\": %.0f", hm, s->hot_max);
    else sbf(&b, ", \"hot_thread_median\": null, \"hot_thread_max\": null");
    int tn = top_name(s);
    if (tn >= 0) {
        sbf(&b, ", \"cpu_thread\": \"");
        for (const char *c = s->names[tn].name; *c; c++) {
            unsigned char ch = (unsigned char)*c;
            if (ch == '"' || ch == '\\') sbf(&b, "\\%c", ch);
            else if (ch < 0x20 || ch >= 0x7f) sbf(&b, "?");
            else sbf(&b, "%c", ch);
        }
        sbf(&b, "\"");
    }
    sbf(&b, "}");
    return b.len;
}
