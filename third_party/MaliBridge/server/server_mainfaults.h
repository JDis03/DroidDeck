/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The game main thread's fault and CPU split for the perf diagnostics' "main-faults:" line (server_perf.c; VKBRIDGE_PERF_FAULTS=1,
 * off by default; tests/mainfaults_unit.c). From /proc/<pid>/task/<pid>/stat at each sample (the sampler's, one every few seconds):
 * minflt / majflt (a major fault = a page read back: from zram swap on Android, decompressed in this thread's SYSTEM time),
 * utime / stime in clock ticks, the state letter and the CPU it is on. Over a window: major and minor faults a second, user and
 * system time in % of one core, how many samples saw the main thread in R and how many of those saw another game thread in R on
 * the same CPU (it waited for that core), and those threads' names (most first). Question (1) of F303-ER-WAITS: is the main
 * thread's running time zram swap-in (system time with many major faults) or game/FEX code (user time)? (2): who holds its core.
 * Read-only, header only, no allocation.
 */
#ifndef VKB_SERVER_MAINFAULTS_H
#define VKB_SERVER_MAINFAULTS_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct mf_stat {
    char st;
    int cpu;
    uint64_t minflt, majflt, utime, stime;
} mf_stat;

/* fields after the last ')': 3 state ... 10 minflt, 12 majflt, 14 utime, 15 stime ... 39 processor. 1 = all read. */
static inline int mf_parse_stat(const char *buf, mf_stat *o)
{
    if (!buf) return 0;
    const char *r = strrchr(buf, ')');
    if (!r || r[1] != ' ') return 0;
    const char *p = r + 2;
    memset(o, 0, sizeof(*o));
    o->cpu = -1;
    int field = 3;
    for (; *p && field <= 39; field++) {
        if (field == 3) o->st = *p;
        else if (field == 10) o->minflt = strtoull(p, NULL, 10);
        else if (field == 12) o->majflt = strtoull(p, NULL, 10);
        else if (field == 14) o->utime = strtoull(p, NULL, 10);
        else if (field == 15) o->stime = strtoull(p, NULL, 10);
        else if (field == 39) o->cpu = atoi(p);
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
    return field > 39 && o->cpu >= 0;
}

#define MF_CO 8

typedef struct mf_acc {
    mf_stat last;
    int have;
    uint64_t dmin, dmaj, dut, dst;
    uint32_t samples, main_r, shared;
    struct { char name[16]; uint32_t n; } co[MF_CO];
    int nco;
} mf_acc;

static inline void mf_acc_init(mf_acc *a) { memset(a, 0, sizeof(*a)); }

static inline void mf_acc_reset(mf_acc *a)
{
    mf_stat last = a->last;
    int have = a->have;
    memset(a, 0, sizeof(*a));
    a->last = last;
    a->have = have;
}

/* one sample: the main thread's stat now, and the names of the OTHER game threads seen in R on its CPU (the caller gives them only
 * when the main thread is in R). The first sample only sets the base; counters that went backwards add nothing. */
static inline void mf_acc_sample(mf_acc *a, const mf_stat *s, const char *const *co, int nco)
{
    if (!a->have) {
        a->last = *s;
        a->have = 1;
        return;
    }
    if (s->minflt >= a->last.minflt && s->majflt >= a->last.majflt && s->utime >= a->last.utime && s->stime >= a->last.stime) {
        a->dmin += s->minflt - a->last.minflt;
        a->dmaj += s->majflt - a->last.majflt;
        a->dut += s->utime - a->last.utime;
        a->dst += s->stime - a->last.stime;
    }
    a->last = *s;
    a->samples++;
    if (s->st == 'R') a->main_r++;
    if (nco > 0) a->shared++;
    for (int i = 0; i < nco; i++) {
        int k;
        for (k = 0; k < a->nco && strncmp(a->co[k].name, co[i], sizeof(a->co[k].name) - 1); k++)
            ;
        if (k == a->nco) {
            if (a->nco == MF_CO) continue;
            snprintf(a->co[k].name, sizeof(a->co[k].name), "%s", co[i]);
            a->co[k].n = 0;
            a->nco++;
        }
        a->co[k].n++;
    }
}

/* "main-faults: pid=.. comm=.. s=.. majflt_s=.. minflt_s=.. user=.. sys=.. samples=.. main_R=.. shared=.. co=name:n,..": user/sys in % of
 * one core (hz = clock ticks a second). Always NUL-terminated within cap. */
static inline void mf_acc_text(const mf_acc *a, int pid, const char *comm, double secs, long hz, char *out, size_t cap)
{
    double s = secs > 0 ? secs : 1, h = hz > 0 ? (double)hz : 100.0;
    int idx[MF_CO], n = a->nco;
    for (int i = 0; i < n; i++) idx[i] = i;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && a->co[idx[j]].n > a->co[idx[j - 1]].n; j--) {
            int t = idx[j];
            idx[j] = idx[j - 1], idx[j - 1] = t;
        }
    char co[200] = "";
    size_t o = 0;
    for (int i = 0; i < n && o < sizeof(co); i++)
        o += (size_t)snprintf(co + o, sizeof(co) - o, "%s%s:%u", i ? "," : "", a->co[idx[i]].name, a->co[idx[i]].n);
    if (!o) snprintf(co, sizeof(co), "-");
    snprintf(out, cap, "main-faults: pid=%d comm=%s s=%.1f majflt_s=%.0f minflt_s=%.0f user=%.0f sys=%.0f samples=%u main_R=%u shared=%u co=%s",
             pid, comm && *comm ? comm : "?", secs, a->dmaj / s, a->dmin / s, a->dut / h / s * 100.0, a->dst / h / s * 100.0, a->samples,
             a->main_r, a->shared, co);
}

#endif
