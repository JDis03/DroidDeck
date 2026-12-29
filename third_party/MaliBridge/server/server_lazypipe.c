/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * LAZYPIPE (VKBRIDGE_LAZY_PIPES=1; default "count": nothing deferred, server_pcache.c only counts; 0: off): pipelines a game
 * makes and never binds are not made in the driver. RE Village makes ~12.7k pipelines at its title and binds ~160 (S10+ count
 * mode 11-20: 12,501 of 12,659 found in the cache and never bound); each holds ~39 KB of driver memory on the G720.
 *
 * Installed right above the persistent pipeline cache (server_pcache.c), so the create info seen here is the one it keys, and
 * every layer beneath (cache, emulations, errata, the compile watchdog, the driver) only ever sees real pipelines. A create is
 * deferred when ALL hold:
 *   - one create info (a batch goes as before), no pipeline cache of the app's, not on a replay thread (the layers above make
 *     their variants while a command buffer is replayed, and bind them at once);
 *   - no library, derivative, fail-on-compile-required, early-return or capture flags, no library / creation-feedback structure;
 *   - its key is in a cache of the device (vkb_pcache_lazy_verdict: a make later is a find, no compile);
 *   - its pipeline layout is known here and holds no immutable sampler made with a YCbCr conversion (a driver may refuse such a
 *     layout: Mali and the Xclipse refuse immutable YCbCr samplers in compute layouts, ycbcr_swap_test). Plain immutable samplers
 *     do not stop it (vkd3d-proton makes a root signature's static samplers immutable samplers: RE3 DX12 on a Mali-G720, 2359 of 2395
 *     creates kept eager by them before 12-07, none deferrable); the made-good gate below still holds for them, and
 *   - its key + its layout's fingerprint (set layouts' binding types / counts / stages / flags, immutable samplers, push ranges:
 *     the pcache key leaves layouts out) was MADE by the driver with VK_SUCCESS in an earlier session (<cache file>.good, the
 *     made-good set; a guard fallback does not count): a deferred create can then not turn a refusal into VK_SUCCESS now and a
 *     failure at its bind. A make at a first bind that fails takes its entry out of the set (counted);
 *   - it was never bound in an earlier session (<cache file>.bound, the keys bound before, learned below), and such a list exists
 *     (a first session with this build only learns: eager, except a REPEAT create of a key + layout the driver made earlier in
 *     this same session, whose make at its bind is a find; a 0-key history counts as none, and a device that bound nothing
 *     writes none, so a game's short first device cannot mark the program learned);
 *   - its create info can be kept (server_pipekeep.c: encoded, its shaders' code held, its layout / render pass destroy held back).
 * A deferred create gets a stand-in (the record's address) at once and counts in the cache layer as found (pcache's counts and
 * generations as without deferral). Its pipeline is made through the layers beneath at its first vkCmdBindPipeline (graphics
 * or compute bind point), with the device's table set (the Arm errata layers find their device by it):
 *   - when a command stream is about to be replayed (vkb_lazypipe_scan, server_conn.c), its binds of stand-ins not made yet go to
 *     VKBRIDGE_LAZY_THREADS (default 3) threads; the replay's bind waits only for its own, and makes one still queued itself;
 *   - a make that took VKBRIDGE_PCACHE_SLOW_MS (20) or more was a compile after all: its key goes into the bind history, so the
 *     next session makes it at its create;
 *   - a make that fails leaves the bind point with nothing bound, so the replay leaves its draws / dispatches out (counted).
 * A derivative whose base is a stand-in is made at its create (flags), its base made first. vkDestroyPipeline of a stand-in never
 * made: no driver call. The bind history (sorted keys, VKBRIDGE_LAZY_PIPES's own file beside <name>.keys) is merged with what is in
 * the file (several processes of one program) every 30 s while it changed and at the device's end. Not parked
 * (server_pcache.c) while stand-ins are unmade. A line per device every 30 s while it changes and at its end:
 *   "lazy pipelines, device N: C creates (D deferred; E eager: bound before .., new .., app cache .., flags/structures ..,
 *    replay thread .., no bind history yet .., other ..); F made at first bind (p50/p99/max ms, their time in all; S made by the scan's threads,
 *    W waited on the replay thread, longest replay wait, replay waits in all; K compiled = slow, now eager next time);
 *    G destroyed never made; records R KB"
 * VKBRIDGE_LAZY_IMITATE_MS=<ms> (host tests): every make waits that long first (a slow find).
 *
 * LAZYNEW (VKBRIDGE_LAZY_NEW, with deferral on; default off): creates whose key no cache of the device lists ('new' in the line) are
 * deferred too, under the same rules otherwise (layout known, no YCbCr immutable sampler, never bound before, a bind history, keepable).
 * Resident Evil 4 on a Mali-G925 tablet (one session): 31,454 creates, 7,897 'new' made at once, ~735 pipelines bound in a run.
 *   =1: only when the driver made the key + layout before (made-good): no list names it, yet the driver likely holds it (a find);
 *   =2: every new GRAPHICS create, compute ones only when made-good: a graphics first bind may be a compile (RE4, another session: logged
 *       graphics compiles p50 88 ms / p90 146 ms; compute ones p50 827 ms / p90 1.3 s, so they stay behind the made-good gate);
 *   =3: every new create, compute too. Never-bound ones are never compiled.
 * A first bind of one learns its key (bind history): the next session makes it at its create. Its own stall guard: 3 replay waits
 * >= 300 ms on such makes within 60 s = new creates made at once for the rest of the session. The line gets "; new deferred ..."
 * only while the switch is on.
 *
 * LAZYAUTO (VKBRIDGE_LAZY_PIPES unset or empty, VKBRIDGE_LAZY_AUTO=0 off): on by itself where it pays. RE Village on an
 * 11 GB G925 phone: 34,895 creates, 18,673 keys, 794 bound (2.3 %), 1,905 MB of live pipelines, the server swapping (fps 62 ->
 * 15-22), and the count mode never wrote a bind history. On when ALL hold at the device's start: RAM (MemTotal) under 12800 MB; its cache
 * file named >= 8000 pipelines (vkb_pcache_listed); no earlier session of the program was stopped for stalls (<name>.lazyoff); and no
 * bind history yet (the session learns: nothing deferred, .bound / .good written) or the keys bound before are under 10 % of those listed.
 * Lines: "lazy pipelines, device N: on (auto: RAM M MB < 12800, K pipelines listed, bound before B = P %)" or "... auto off (bound
 * before B of K = P % >= 10 %)". The stall guard (auto only; Lies of P on a 12 GB device, first-bind
 * stalls p99 178 ms, max 1.4 s at a new place): 3 replay waits on first-bind makes of >= 300 ms within 60 s = creates from then on are
 * made at once, and <name>.lazyoff keeps auto off for the program's next sessions (VKBRIDGE_LAZY_PIPES=1 still turns it on). The
 * device's line names the replay waits of >= 300 ms (count and the first 8 times). Test-only (getenv, host): VKBRIDGE_TEST_LAZY_AUTO_KEYS,
 * VKBRIDGE_TEST_LAZY_AUTO_PCT.
 *
 * PIPEEVICT (VKBRIDGE_PIPE_EVICT=1, default off; with or without VKBRIDGE_LAZY_PIPES=1): while memory is low (vkb_mem_low) the driver
 * pipelines the app made and never bound are destroyed and made again at their first bind. Lies of P (G720 tablet, 12 GB, 11-26): 23.3k pipelines made in 14 minutes,
 * 634 ever bound, none destroyed; ~40 KB of driver memory each (host objects + GPU pages), and Android's low-memory killer closed the app.
 *   - at the create of a pipeline that could be made again from its create info (one create info, no app cache, no library / derivative / compile-required /
 *     capture flags, only structures the wire encoder keeps, made by the driver itself, its key not in the bind history, its kept size under
 *     VKBRIDGE_PIPE_EVICT_KB (32)) the create info is kept as a LAZYPIPE stand-in's is (server_pipekeep.c) in a candidate record, oldest first;
 *   - a candidate's first vkCmdBindPipeline or its vkDestroyPipeline ends it (released): only a pipeline that was NEVER bound can be evicted, so no command buffer
 *     of the driver can hold it (the app's command streams are replayed at their end/submit and look the handle up then);
 *   - an evictor thread (tick VKBRIDGE_PIPE_EVICT_TICK_MS, 1000) takes, while memory is low, up to VKBRIDGE_PIPE_EVICT_BATCH (200) candidates older than
 *     VKBRIDGE_PIPE_EVICT_AGE_S (20 s), oldest first, whose key a not parked pipeline cache of the device holds (so the make later is a find; a hold keeps the cache
 *     from being parked while any evicted pipeline waits): the record becomes a stand-in under the pipeline's own handle (state UNMADE, like a deferred create), and
 *     the driver pipeline is destroyed. The first bind makes it again (the scan threads do it before the replay gets there, as for deferred ones);
 *   - a create that returns a handle value an evicted one still owns (the driver reuses addresses) is wrapped in a record with a handle of its own;
 *   - off for a device that enabled an extension naming pipelines outside create/bind (ray tracing, device generated commands, executable properties, ...).
 * Lines: one per eviction round ("pipe evict, device N: round R: evicted C (about M MB) ... memory low"), one per re-made pipeline (the first 10, then every
 * 100th, every slow one; at most one a second after the first 10) and a summary every 30 s while it changes and at the device's end.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_cores.h"
#include "server_pipekeep.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LP_THREADS_DEFAULT 3
#define LP_THREADS_MAX 8
#define LP_PERIOD_NS 30000000000ull
#define LP_SLOW_MS_DEFAULT 20.0
#define LP_HB 1200 /* make-time buckets: 0.05 ms under 10 ms, 1 ms up to 1 s */
#define LP_BOUND_MAGIC "VKBLZBD1"
#define LP_DEAD (~0ull)

enum { LS_UNMADE, LS_QUEUED, LS_MAKING, LS_MADE, LS_FAILED };
enum { E_BOUND, E_NEW, E_APP, E_FLAGS, E_REPLAY, E_NOHIST, E_OTHER, E_IMM, E_NOTGOOD, E_AUTOOFF, E_N };
#define LP_AUTO_RAM_MB 12800
#define LP_AUTO_KEYS 8000
#define LP_AUTO_PCT 10
#define LP_STALL_MS 300.0
#define LP_STALL_N 3
#define LP_STALL_WINDOW_NS 60000000000ull
#define LP_GOOD_MAGIC "VKBLZGD1"
#define LP_FP_IMM 1ull   /* a layout fingerprint's low bit: it holds an immutable sampler made with a YCbCr conversion */
#define LP_FP_KNOWN 2ull /* set on every fingerprint (0: not known) */

typedef struct lp_rec {
    uint64_t key, good; /* good: key + layout fingerprint (the made-good entry) */
    vkb_pk_ci *k;  /* the kept create info (released once made) */
    VkPipeline real;
    size_t bytes;  /* held for it (the line's records) */
    uint8_t compute, state, destroyed, bound;
    uint8_t isnew;  /* LAZYNEW: deferred though no cache listed its key (its make may be a compile) */
    uint8_t cand, evicted; /* PIPEEVICT: cand = a made, never-bound pipeline kept for eviction (real = its driver pipeline); evicted = a stand-in of one */
    uint32_t waiters;
    uint64_t born_ns;
    struct lp_rec *qnext, *cprev, *cnext; /* qnext: the make queue; cprev/cnext: the candidates, oldest first */
} lp_rec;

/* u64 -> u64 (open addressing, tombstones; 0 and LP_DEAD are never keys) */
typedef struct lp_map {
    uint64_t *k, *v;
    uint32_t cap, n, live;
} lp_map;

typedef struct lp_hdr {
    char magic[8];
    uint32_t version, flags;
    uint64_t n;
} lp_hdr;

typedef struct vkb_lazypipe {
    vkb_srv_table *t;
    vkb_dispatch next; /* the layers beneath (the cache first) */
    vkb_pk *pk;
    pthread_mutex_t lk;
    pthread_cond_t work_cv, done_cv;
    lp_map recs;  /* stand-in -> its record */
    lp_map eager; /* a pipeline made at its create -> its key, until its first bind */
    lp_map bound; /* keys bound in this session or an earlier one (and made slowly) -> 1 */
    lp_map good;  /* key + layout fingerprint made by the driver (this session or an earlier one) -> 1 */
    lp_map bad;   /* ... whose make failed in this session (out of the file at the next write) -> 1 */
    lp_map mine;  /* ... made by the driver in THIS session: a repeat create of one is deferred even before a bind history exists */
    lp_map dsl, pl; /* descriptor set / pipeline layout -> its fingerprint (LP_FP_*) */
    lp_map ycs;     /* samplers made with a VkSamplerYcbcrConversionInfo -> 1 */
    int history;  /* a bind history was there at the device's start */
    int dirty, gdirty; /* bound keys / made-good entries changed since the last write */
    uint64_t gdropped; /* made-good entries dropped after a failed make */
    uint64_t d_rep;    /* deferred as in-session repeats (key + layout made by the driver earlier in this session) */
    /* LAZYNEW (VKBRIDGE_LAZY_NEW, default off): 1 = creates no cache lists are deferred too when their key + layout was made by the
     * driver in an earlier session (made-good); 2 = graphics ones without that gate; 3 = all without it. new_off: its stall guard stopped it for this session (atomic) */
    int lazy_new, new_off;
    uint64_t d_new, f_new, k_new, x_new, w_new, n_new_good; /* deferred / made at first bind / of them slow (compiles) / failed / waits >= 300 ms / new creates with a made-good entry */
    uint64_t wn_ns[LP_STALL_N];
    vkb_codefile *cf;  /* VKBRIDGE_LAZY_CODEFILE=1: deferred creates' shader code in <name>.code (server_codefile.c) */
    char path[600], gpath[600], vkpc[560];
    lp_rec *qh, *qt;
    int nthreads, stop;
    pthread_t th[LP_THREADS_MAX];
    double imitate_ms, slow_ms;
    int imitate_fail;
    uint64_t c, d, e[E_N], f, s_scan, w_replay, k_slow, g_never, failed, unmade;
    uint64_t k_save; /* : slow makes a cache save spanned (not learned) */
    int gate_strict;  /* VKBRIDGE_LAZY_GATE=1: first-bind makes go through the compile gate as before */
    double wait_max_ms, wait_total_ms, make_max_ms, make_total_ms;
    /* LAZYAUTO: auto_mode = on by LAZYAUTO; auto_off = the stall guard stopped deferring (atomic: read at creates) */
    int auto_mode, auto_off;
    uint64_t w300, w300_ns[LP_STALL_N];
    float w300_ms[8];
    char offpath[600];
    uint32_t hist[LP_HB];
    uint64_t rec_bytes;
    uint64_t told, told_ns;
    /* PIPEEVICT */
    int defer_on, evict_on;
    lp_map cands;               /* the driver's handle -> its candidate record */
    lp_rec *ch, *ct;            /* candidates, oldest (ch) to newest */
    uint32_t ncand;
    uint64_t cand_bytes;        /* held for the candidates */
    pthread_t evth;
    int evth_on;
    pthread_cond_t ev_cv;
    double ev_age_s;
    int ev_tick_ms, ev_batch;
    size_t ev_kb;
    uint64_t ev_total, ev_rounds, ev_remade, ev_slow, ev_destroyed, ev_toobig, ev_wrap, ev_nocache, ev_live, ev_kept_all;
    double ev_ms_total, ev_ms_max;
    uint64_t ev_told, ev_told_ns, ev_remade_log_ns, ev_lines;
} vkb_lazypipe;

static unsigned tmp_seq;
/* vkb_srv_current_cmd (server_conn.c, the crash line): a field of the one thread-local struct, vkb_crashctx.h */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static vkb_lazypipe *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t ? t->lazypipe : NULL;
}

/* ------------------------------------------------------------------ the maps */

static uint32_t mslot(uint64_t k, uint32_t cap) { return (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 32) & (cap - 1); }

static uint64_t *map_slot(lp_map *m, uint64_t k, int add)
{
    if (!k || k == LP_DEAD) return NULL;
    if (add && (m->n + 1) * 4 >= m->cap * 3) {
        uint32_t nc = m->cap ? m->cap : 256;
        while ((m->live + 1) * 2 >= nc) nc *= 2; /* half full at most after a rebuild (tombstones dropped) */
        uint64_t *nk = calloc(nc, sizeof(*nk)), *nv = calloc(nc, sizeof(*nv));
        if (!nk || !nv) {
            free(nk), free(nv);
            return NULL;
        }
        for (uint32_t i = 0; i < m->cap; i++)
            if (m->k[i] && m->k[i] != LP_DEAD) {
                uint32_t j = mslot(m->k[i], nc);
                while (nk[j]) j = (j + 1) & (nc - 1);
                nk[j] = m->k[i], nv[j] = m->v[i];
            }
        free(m->k), free(m->v);
        m->k = nk, m->v = nv, m->cap = nc, m->n = m->live;
    }
    if (!m->cap) return NULL;
    uint64_t *tomb = NULL;
    for (uint32_t j = mslot(k, m->cap);; j = (j + 1) & (m->cap - 1)) {
        if (m->k[j] == k) return &m->v[j];
        if (m->k[j] == LP_DEAD) {
            if (!tomb) tomb = &m->k[j];
            continue;
        }
        if (!m->k[j]) {
            if (!add) return NULL;
            uint64_t *ks = tomb ? tomb : &m->k[j];
            if (!tomb) m->n++;
            m->live++;
            *ks = k;
            m->v[ks - m->k] = 0;
            return &m->v[ks - m->k];
        }
    }
}

static uint64_t map_get(lp_map *m, uint64_t k)
{
    uint64_t *v = map_slot(m, k, 0);
    return v ? *v : 0;
}

static void map_put(lp_map *m, uint64_t k, uint64_t v)
{
    uint64_t *s = map_slot(m, k, 1);
    if (s) *s = v;
}

static void map_del(lp_map *m, uint64_t k)
{
    uint64_t *v = map_slot(m, k, 0);
    if (v) m->k[v - m->v] = LP_DEAD, *v = 0, m->live--;
}

static void map_free(lp_map *m)
{
    free(m->k), free(m->v);
    memset(m, 0, sizeof(*m));
}

/* a key into the bind history (lk held): 1 when it is new there */
static int bound_add(vkb_lazypipe *L, uint64_t key)
{
    if (!key || map_get(&L->bound, key)) return 0;
    map_put(&L->bound, key, 1);
    L->dirty = L->defer_on; /* VKBRIDGE_PIPE_EVICT alone reads an earlier session's history but teaches none */
    return 1;
}

/* ------------------------------------------------------------------ the bind history file */

/* the file's keys added to m (lk not needed: m is the caller's); 1 when it was there and whole */
static int hist_read_m(const char *path, const char *magic, lp_map *m);
static int hist_read(const char *path, lp_map *m) { return hist_read_m(path, LP_BOUND_MAGIC, m); }
static int hist_read_m(const char *path, const char *magic, lp_map *m)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    lp_hdr h;
    struct stat st;
    int ok = pread(fd, &h, sizeof(h), 0) == (ssize_t)sizeof(h) && !memcmp(h.magic, magic, 8) && h.version == 1 &&
             fstat(fd, &st) == 0 && (uint64_t)st.st_size == sizeof(h) + h.n * 8;
    uint64_t buf[512];
    for (uint64_t done = 0; ok && done < h.n;) {
        size_t want = h.n - done < 512 ? (size_t)(h.n - done) : 512;
        if (pread(fd, buf, want * 8, (off_t)(sizeof(h) + done * 8)) != (ssize_t)(want * 8)) {
            ok = 0;
            break;
        }
        for (size_t i = 0; i < want; i++) map_put(m, buf[i], 1);
        done += want;
    }
    close(fd);
    return ok;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* ours with what the file has now (another process of the program may have written it), less `minus` (made-good: the
 * entries whose make failed here), sorted, by a rename. Not with lk held. */
static void file_write(vkb_lazypipe *L, const char *path, const char *magic, lp_map *ours, lp_map *minus, int *dirty, const char *when);
static void hist_write(vkb_lazypipe *L, const char *when)
{
    vkb_codefile_sync(L->cf); /* the code appended since the last write made durable */
    if (L->dirty) file_write(L, L->path, LP_BOUND_MAGIC, &L->bound, NULL, &L->dirty, when);
    if (L->gdirty) file_write(L, L->gpath, LP_GOOD_MAGIC, &L->good, &L->bad, &L->gdirty, when);
}
static void file_write(vkb_lazypipe *L, const char *path, const char *magic, lp_map *ours, lp_map *minus, int *dirty, const char *when)
{
    lp_map all = {0};
    hist_read_m(path, magic, &all);
    pthread_mutex_lock(&L->lk);
    for (uint32_t i = 0; i < ours->cap; i++)
        if (ours->k[i] && ours->k[i] != LP_DEAD) map_put(&all, ours->k[i], 1);
    for (uint32_t i = 0; minus && i < minus->cap; i++)
        if (minus->k[i] && minus->k[i] != LP_DEAD) map_del(&all, minus->k[i]);
    *dirty = 0;
    pthread_mutex_unlock(&L->lk);
    uint64_t *keys = malloc(((size_t)all.live + 1) * 8);
    uint64_t n = 0;
    for (uint32_t i = 0; keys && i < all.cap; i++)
        if (all.k[i] && all.k[i] != LP_DEAD) keys[n++] = all.k[i];
    map_free(&all);
    if (!keys) return;
    qsort(keys, n, 8, cmp_u64);
    /* <file>.vkpc.<pid>.<n>.bound.tmp: a killed write's goes as a killed save's .tmp does (server_pcache.c trim) */
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s.%d.%u.%s.tmp", L->vkpc, (int)getpid(), __atomic_add_fetch(&tmp_seq, 1, __ATOMIC_RELAXED),
             !strcmp(magic, LP_GOOD_MAGIC) ? "good" : "bound");
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    int e = fd < 0;
    lp_hdr h = {{0}, 1, 0, n};
    memcpy(h.magic, magic, 8);
    if (!e && (write(fd, &h, sizeof(h)) != (ssize_t)sizeof(h) || (n && write(fd, keys, n * 8) != (ssize_t)(n * 8)))) e = 1;
    if (fd >= 0 && close(fd) != 0) e = 1;
    free(keys);
    if (e || rename(tmp, path) != 0) {
        if (fd >= 0) unlink(tmp);
        pthread_mutex_lock(&L->lk);
        *dirty = 1; /* tried again at the next write */
        pthread_mutex_unlock(&L->lk);
        return;
    }
    VKB_DBG("lazy pipelines, device %u: %s written %s (%llu keys)", L->t->id, path, when, (unsigned long long)n);
}

/* ------------------------------------------------------------------ the line */

static double hist_ms(uint32_t b) { return b < 200 ? b * 0.05 : b < LP_HB - 1 ? 10.0 + (b - 200) : 1000.0; }

static double pct(const vkb_lazypipe *L, double q)
{
    if (!L->f) return 0;
    uint64_t want = (uint64_t)(q * (double)(L->f - 1)) + 1, seen = 0;
    for (uint32_t b = 0; b < LP_HB; b++)
        if ((seen += L->hist[b]) >= want) return b == LP_HB - 1 ? L->make_max_ms : hist_ms(b);
    return L->make_max_ms;
}

static void eline(vkb_lazypipe *L, int end); /* PIPEEVICT's own line */

static void line(vkb_lazypipe *L, int end) /* lk held */
{
    if (L->evict_on && !end) eline(L, 0);
    if (!L->defer_on) return;
    uint64_t sum = L->c + L->f + L->g_never;
    if (!end && sum == L->told) return;
    uint64_t now = now_ns();
    if (!end && now - L->told_ns < LP_PERIOD_NS) return;
    L->told = sum, L->told_ns = now;
    if (!L->c) return;
    uint64_t eg = 0;
    for (int i = 0; i < E_N; i++) eg += L->e[i];
    char fl[160] = "";
    int fo = 0;
    if (L->failed) fo = snprintf(fl, sizeof(fl), ", %llu failed (their draws left out)", (unsigned long long)L->failed);
    if (L->k_save && fo >= 0 && fo < (int)sizeof(fl))
        snprintf(fl + fo, sizeof(fl) - fo, "; %llu slow while a cache save ran (not learned)", (unsigned long long)L->k_save);
    char st[200] = ""; /* the replay waits of >= 300 ms: the first-bind stalls a player feels */
    int so = 0;
    for (uint64_t i = 0; i < L->w300 && i < 8 && so >= 0 && so < (int)sizeof(st); i++)
        so += snprintf(st + so, sizeof(st) - so, "%s%.0f", i ? ", " : " (", L->w300_ms[i]);
    if (so > 0 && so < (int)sizeof(st)) snprintf(st + so, sizeof(st) - so, "%s ms)", L->w300 > 8 ? ", ..." : "");
    char nw[360] = ""; /* LAZYNEW: only while its switch is on (the line as before without it) */
    if (L->lazy_new)
        snprintf(nw, sizeof(nw), "; new deferred %llu (VKBRIDGE_LAZY_NEW=%d%s; new creates made by the driver before %llu): %llu made at first bind, "
                 "%llu of them compiled (slow), %llu failed, replay waits >= 300 ms on them %llu%s", (unsigned long long)L->d_new, L->lazy_new,
                 L->lazy_new >= 3 ? ", all" : L->lazy_new == 2 ? ", graphics + made-good compute" : ", made-good only", (unsigned long long)__atomic_load_n(&L->n_new_good, __ATOMIC_RELAXED),
                 (unsigned long long)L->f_new, (unsigned long long)L->k_new, (unsigned long long)L->x_new, (unsigned long long)L->w_new,
                 __atomic_load_n(&L->new_off, __ATOMIC_RELAXED) ? ", off for new creates after first-bind stalls" : "");
    char au[160] = "";
    if (L->auto_mode)
        snprintf(au, sizeof(au), "; auto (VKBRIDGE_LAZY_PIPES unset)%s", __atomic_load_n(&L->auto_off, __ATOMIC_RELAXED)
                 ? ", off for new creates after first-bind stalls" : "");
    VKB_INFO("lazy pipelines, device %u: %llu creates (%llu deferred; %llu eager: bound before %llu, new %llu, app cache %llu, flags/structures %llu, "
             "replay thread %llu, no bind history yet %llu, other %llu, immutable YCbCr samplers %llu, not made with this layout before %llu); %llu made at first bind (p50 %.2f/p99 %.2f/max %.2f ms, %.1f ms in all; %llu made by the "
             "scan's threads, %llu waited on the replay thread, longest replay wait %.1f ms, replay waits %.1f ms in all, replay waits >= 300 ms %llu%s; %llu compiled = slow, "
             "now eager next time%s); %llu destroyed never made; records %llu KB; made-good set %u (%llu dropped after a failed make); %llu in-session repeats deferred; "
             "made at once after the stall guard %llu%s%s%s",
             L->t->id, (unsigned long long)L->c, (unsigned long long)L->d, (unsigned long long)eg, (unsigned long long)L->e[E_BOUND],
             (unsigned long long)L->e[E_NEW], (unsigned long long)L->e[E_APP], (unsigned long long)L->e[E_FLAGS],
             (unsigned long long)L->e[E_REPLAY], (unsigned long long)L->e[E_NOHIST], (unsigned long long)L->e[E_OTHER],
             (unsigned long long)L->e[E_IMM], (unsigned long long)L->e[E_NOTGOOD],
             (unsigned long long)L->f, pct(L, 0.5), pct(L, 0.99), L->make_max_ms, L->make_total_ms, (unsigned long long)L->s_scan,
             (unsigned long long)L->w_replay, L->wait_max_ms, L->wait_total_ms, (unsigned long long)L->w300, st, (unsigned long long)L->k_slow, fl,
             (unsigned long long)L->g_never, (unsigned long long)((L->rec_bytes + 1023) >> 10), L->good.live, (unsigned long long)L->gdropped,
             (unsigned long long)L->d_rep, (unsigned long long)L->e[E_AUTOOFF], au, nw, end ? " (device end)" : "");
}

/* ------------------------------------------------------------------ making a stand-in's pipeline */

enum { WHO_SCAN, WHO_REPLAY, WHO_CREATE };

/* r is LS_MAKING and the caller holds one of its waiter references, lk not held: made through the layers beneath (the device's
 * table set); its record updated, waiters woken. A record the app destroyed meanwhile goes with the last reference
 * (gone()). */
static void make(vkb_lazypipe *L, lp_rec *r, int who)
{
    vkb_srv_table *saved = vkb_srv_current_table();
    const char *saved_cmd = vkb_srv_current_cmd;
    vkb_srv_set_current_table(L->t);
    vkb_srv_current_cmd = r->compute ? "vkCreateComputePipelines (a lazy pipeline at its first bind)"
                                     : "vkCreateGraphicsPipelines (a lazy pipeline at its first bind)";
    vkb_pcache_lazy_making = 1;
    if (!r->evicted && !L->gate_strict) vkb_compile_gate_pass(1); /* LAZYGATE: a find, not a compile (VKBRIDGE_LAZY_GATE=1: gated as before) */
    unsigned sq0 = __atomic_load_n(&vkb_pcache_save_seq, __ATOMIC_ACQUIRE);
    uint64_t t0 = now_ns(); /* an imitated slow find counts as the make's time */
    if (L->imitate_ms > 0) {
        struct timespec ts = {(time_t)(L->imitate_ms / 1000), (long)((L->imitate_ms - (time_t)(L->imitate_ms / 1000) * 1000.0) * 1e6)};
        nanosleep(&ts, NULL);
    }
    VkPipeline real = VK_NULL_HANDLE;
    unsigned fb0 = vkb_guard_fallbacks;
    VkResult res = L->imitate_fail ? VK_ERROR_INITIALIZATION_FAILED /* VKBRIDGE_LAZY_IMITATE_FAIL (host tests) */
                   : r->compute ? vkb_pk_make_compute(L->pk, r->k, &real) : vkb_pk_make(L->pk, r->k, NULL, NULL, &real);
    int by_driver = vkb_guard_fallbacks == fb0;
    double ms = (now_ns() - t0) / 1e6;
    if (!r->evicted && !L->gate_strict) vkb_compile_gate_pass(0);
    unsigned sq1 = __atomic_load_n(&vkb_pcache_save_seq, __ATOMIC_ACQUIRE);
    int in_save = (sq0 & 1) || sq1 != sq0; /* a background cache save ran during it: a wait in the driver, not a compile */
    vkb_pcache_lazy_making = 0;
    if (res != VK_SUCCESS) real = VK_NULL_HANDLE;
    vkb_pk_ci *k = r->k;
    int was_ev = r->evicted;
    uint64_t ev_n = 0;
    pthread_mutex_lock(&L->lk);
    r->k = NULL;
    r->real = real;
    r->state = real ? LS_MADE : LS_FAILED;
    if (was_ev) { /* PIPEEVICT: an evicted pipeline made again (not a LAZYPIPE first-bind make: its own counts) */
        L->ev_remade++, L->ev_live--, ev_n = L->ev_remade;
        L->ev_ms_total += ms;
        if (ms > L->ev_ms_max) L->ev_ms_max = ms;
        if (ms >= L->slow_ms) L->ev_slow++;
        if (!real) L->failed++;
    } else {
    L->f++;
    if (who == WHO_SCAN) L->s_scan++;
    if (!real) L->failed++;
    if (r->isnew) {
        L->f_new++;
        if (!real) L->x_new++;
        else if (ms >= L->slow_ms && !in_save) L->k_new++;
    }
    uint32_t b = ms < 10 ? (uint32_t)(ms * 20) : ms < 1000 ? 200 + (uint32_t)(ms - 10) : LP_HB - 1;
    L->hist[b < LP_HB ? b : LP_HB - 1]++;
    if (ms > L->make_max_ms) L->make_max_ms = ms;
    L->make_total_ms += ms;
    if (real && ms >= L->slow_ms && in_save) L->k_save++; /* LAZYGATE: not learned as a compile */
    else if (real && ms >= L->slow_ms) {
        L->k_slow++;
        bound_add(L, r->key); /* a compile after all: made at its create next time */
    }
    }
    if (!was_ev && (!real || !by_driver)) { /* out of the made-good set: the next session makes it at its create */
        if (map_get(&L->good, r->good)) map_del(&L->good, r->good), L->gdropped++;
        map_del(&L->mine, r->good);
        map_put(&L->bad, r->good, 1);
        L->gdirty = 1;
    }
    L->rec_bytes -= r->bytes - sizeof(*r);
    r->bytes = sizeof(*r);
    pthread_cond_broadcast(&L->done_cv);
    line(L, 0);
    int say = 0;
    if (was_ev) { /* the first 10, every 100th, every slow one; the others at most once a second */
        uint64_t nn = now_ns();
        say = ev_n <= 10 || ms >= L->slow_ms || ev_n % 100 == 0 || nn - L->ev_remade_log_ns >= 1000000000ull;
        if (say) L->ev_remade_log_ns = nn;
    }
    pthread_mutex_unlock(&L->lk);
    if (say)
        VKB_INFO("pipe evict, device %u: re-made an evicted %s pipeline at its bind in %.2f ms%s (%llu re-made so far)%s", L->t->id,
                 r->compute ? "compute" : "graphics", ms, ms >= L->slow_ms ? " = a compile after all (pipeline cache did not have it)" : "",
                 (unsigned long long)ev_n, real ? "" : ", FAILED");
    if (!real)
        VKB_WARN("lazy pipelines, device %u: a %s pipeline failed at its first bind (%d); its %s are left out", L->t->id,
                 r->compute ? "compute" : "graphics", res, r->compute ? "dispatches" : "draws");
    vkb_pk_release(L->pk, k); /* its held layout / render pass destroys happen now (the table still set: they go down the layers) */
    vkb_pcache_lazy_unhold(L->t);
    vkb_srv_current_cmd = saved_cmd;
    vkb_srv_set_current_table(saved);
}

/* lk held, a waiter reference just dropped: a record the app destroyed meanwhile goes with its pipeline once nobody is on it.
 * 1: gone (lk was let go and taken again; r is not to be touched). */
static int gone(vkb_lazypipe *L, lp_rec *r)
{
    if (r->waiters || !r->destroyed || (r->state != LS_MADE && r->state != LS_FAILED)) return 0;
    VkPipeline real = r->real;
    L->rec_bytes -= r->bytes;
    pthread_mutex_unlock(&L->lk);
    if (real) { /* maybe on a scan thread: the layers beneath find the device by its table */
        vkb_srv_table *saved = vkb_srv_current_table();
        vkb_srv_set_current_table(L->t);
        L->next.vkDestroyPipeline(L->t->device, real, NULL);
        vkb_srv_set_current_table(saved);
    }
    free(r);
    pthread_mutex_lock(&L->lk);
    return 1;
}

/* LAZYAUTO's stall guard (lk held): a replay waited >= 300 ms on a first-bind make. Auto mode: the 3rd within 60 s stops deferring
 * new creates and marks the program (<name>.lazyoff, one small file, once) */
static void stall(vkb_lazypipe *L, double ms)
{
    uint64_t now = now_ns();
    if (L->w300 < 8) L->w300_ms[L->w300] = (float)ms;
    L->w300_ns[L->w300 % LP_STALL_N] = now;
    L->w300++;
    if (!L->auto_mode || L->auto_off || L->w300 < LP_STALL_N) return;
    if (now - L->w300_ns[L->w300 % LP_STALL_N] > LP_STALL_WINDOW_NS) return; /* the oldest of the last 3 */
    __atomic_store_n(&L->auto_off, 1, __ATOMIC_RELAXED);
    int fd = open(L->offpath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        char b[96];
        int n = snprintf(b, sizeof(b), "%d first-bind waits >= %.0f ms within %llu s, the last %.0f ms\n", LP_STALL_N, LP_STALL_MS,
                         (unsigned long long)(LP_STALL_WINDOW_NS / 1000000000ull), ms);
        if (n > 0 && write(fd, b, (size_t)n) != (ssize_t)n) { /* the line says it all the same */ }
        close(fd);
    }
    VKB_INFO("lazy pipelines, device %u: auto off for new creates (%d first-bind waits >= %.0f ms within %llu s, the last %.0f ms): "
             "creates from now on are made at once; the next sessions of the program keep auto off (%s%s; VKBRIDGE_LAZY_PIPES=1 turns it on)",
             L->t->id, LP_STALL_N, LP_STALL_MS, (unsigned long long)(LP_STALL_WINDOW_NS / 1000000000ull), ms, L->offpath,
             fd < 0 ? ": not written" : "");
}

/* LAZYNEW's stall guard (lk held): a replay waited >= 300 ms on a first-bind make of a deferred NEW create (a compile at the bind). The 3rd
 * within 60 s: new creates are made at their create again for the rest of the session (nothing written: the next session tries again) */
static void new_stall(vkb_lazypipe *L, double ms)
{
    uint64_t now = now_ns();
    L->wn_ns[L->w_new % LP_STALL_N] = now;
    L->w_new++;
    if (__atomic_load_n(&L->new_off, __ATOMIC_RELAXED) || L->w_new < LP_STALL_N) return;
    if (now - L->wn_ns[L->w_new % LP_STALL_N] > LP_STALL_WINDOW_NS) return; /* the oldest of the last 3 */
    __atomic_store_n(&L->new_off, 1, __ATOMIC_RELAXED);
    VKB_INFO("lazy pipelines, device %u: new creates made at once again (VKBRIDGE_LAZY_NEW: %d first-bind waits >= %.0f ms on them within %llu s, "
             "the last %.0f ms)", L->t->id, LP_STALL_N, LP_STALL_MS, (unsigned long long)(LP_STALL_WINDOW_NS / 1000000000ull), ms);
}

/* r's pipeline, made here if it is not yet (lk held, and held again on return; NULL: its make failed) */
static VkPipeline ensure(vkb_lazypipe *L, lp_rec *r, int who)
{
    uint64_t t0 = now_ns();
    int waited = 0;
    for (;;) {
        if (r->state == LS_MADE) break;
        if (r->state == LS_FAILED) break;
        if (r->state == LS_MAKING) {
            waited = 1;
            r->waiters++;
            pthread_cond_wait(&L->done_cv, &L->lk);
            r->waiters--;
            if (gone(L, r)) return VK_NULL_HANDLE; /* destroyed while it was bound (not valid in Vulkan): nothing bound */
            continue;
        }
        if (r->state == LS_QUEUED) { /* not started: made here (a scan thread would only start it later) */
            lp_rec **pp = &L->qh, *prev = NULL;
            while (*pp && *pp != r) prev = *pp, pp = &(*pp)->qnext;
            if (*pp) *pp = r->qnext;
            if (L->qt == r) L->qt = prev;
            r->qnext = NULL;
        }
        r->state = LS_MAKING;
        L->unmade--;
        waited = 1;
        r->waiters++;
        pthread_mutex_unlock(&L->lk);
        make(L, r, who);
        pthread_mutex_lock(&L->lk);
        r->waiters--;
        if (gone(L, r)) return VK_NULL_HANDLE;
    }
    if (who == WHO_REPLAY && waited && !r->evicted) {
        double ms = (now_ns() - t0) / 1e6;
        L->w_replay++;
        L->wait_total_ms += ms;
        if (ms > L->wait_max_ms) L->wait_max_ms = ms;
        if (ms >= LP_STALL_MS) stall(L, ms);
        if (ms >= LP_STALL_MS && r->isnew) new_stall(L, ms);
    }
    return r->state == LS_MADE ? r->real : VK_NULL_HANDLE;
}

static void *worker(void *arg)
{
    vkb_lazypipe *L = arg;
    vkb_cores_plain_thread(); /* started from a connection thread: makes never take a fast core from the game */
    pthread_mutex_lock(&L->lk); /* held while the threads are started: th[0] is set */
    int first = pthread_equal(L->th[0], pthread_self());
    while (!L->stop) {
        lp_rec *r = L->qh;
        if (r) {
            L->qh = r->qnext;
            if (!L->qh) L->qt = NULL;
            r->qnext = NULL;
            r->state = LS_MAKING;
            L->unmade--;
            r->waiters++;
            pthread_mutex_unlock(&L->lk);
            make(L, r, WHO_SCAN);
            pthread_mutex_lock(&L->lk);
            r->waiters--;
            gone(L, r); /* the app destroyed it while it was made */
            continue;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 30;
        int rc = pthread_cond_timedwait(&L->work_cv, &L->lk, &ts);
        if (rc == ETIMEDOUT && first && !L->stop) { /* every 30 s: the line while it changes, the bind history while it grew */
            line(L, 0);
            int dirty = L->dirty || L->gdirty;
            pthread_mutex_unlock(&L->lk);
            if (dirty) hist_write(L, "in the background");
            else vkb_codefile_sync(L->cf); /* code appended without a new key: made durable all the same */
            pthread_mutex_lock(&L->lk);
        }
    }
    pthread_mutex_unlock(&L->lk);
    return NULL;
}

/* ------------------------------------------------------------------ PIPEEVICT: the evictor */

static void cand_unlink(vkb_lazypipe *L, lp_rec *c);
static void cand_free(vkb_lazypipe *L, lp_rec *c);

/* lk held */
static void eline(vkb_lazypipe *L, int end)
{
    if (!end && L->ev_told == L->ev_total + L->ev_remade + L->ev_destroyed) return;
    uint64_t now = now_ns();
    if (!end && now - L->ev_told_ns < LP_PERIOD_NS) return;
    L->ev_told = L->ev_total + L->ev_remade + L->ev_destroyed, L->ev_told_ns = now;
    if (!end && !L->ev_total) return;
    VKB_INFO("pipe evict, device %u: evicted %llu in %llu round(s) (about %llu MB of driver memory at %zu KB each; kept create infos %llu KB now, %llu KB over the session); "
             "re-made %llu at their bind (%llu slow = %.0f ms or more, longest %.1f ms, %.1f ms in all); destroyed while evicted %llu; evicted and waiting %llu; "
             "candidates now %u (%llu KB), too big to keep %llu, not in a pipeline cache %llu, handles wrapped %llu, failed makes %llu%s", L->t->id,
             (unsigned long long)L->ev_total, (unsigned long long)L->ev_rounds, (unsigned long long)(L->ev_total * L->ev_kb >> 10), L->ev_kb,
             (unsigned long long)(L->cand_bytes + L->rec_bytes + 1023) >> 10, (unsigned long long)(L->ev_kept_all + 1023) >> 10,
             (unsigned long long)L->ev_remade, (unsigned long long)L->ev_slow, L->slow_ms, L->ev_ms_max, L->ev_ms_total,
             (unsigned long long)L->ev_destroyed, (unsigned long long)L->ev_live, L->ncand, (unsigned long long)((L->cand_bytes + 1023) >> 10),
             (unsigned long long)L->ev_toobig, (unsigned long long)L->ev_nocache, (unsigned long long)L->ev_wrap, (unsigned long long)L->failed,
             end ? " (device end)" : "");
}

/* one round: up to ev_batch of the oldest candidates old enough, a cache of the device holding their keys, become stand-ins under their own handles (all under
 * lk: a bind either came first, and the record is gone from the candidates, or finds the stand-in) and their driver pipelines are destroyed. Returns how many. */
static unsigned evict_round(vkb_lazypipe *L)
{
    VkPipeline *gone_h = malloc((size_t)L->ev_batch * sizeof(*gone_h));
    if (!gone_h) return 0;
    unsigned n = 0;
    uint64_t now = now_ns(), age = (uint64_t)(L->ev_age_s * 1e9), bytes = 0;
    pthread_mutex_lock(&L->lk);
    lp_rec *r = L->ch;
    for (int scanned = 0; r && n < (unsigned)L->ev_batch && scanned < 4 * L->ev_batch; scanned++) {
        lp_rec *nx = r->cnext;
        if (now - r->born_ns < age) break; /* oldest first: the rest are younger */
        VkPipeline h = r->real;
        if (!vkb_pcache_evict_hold(L->t, r->key)) { /* not in a cache of the device (or parked): not now; looked at again after the age */
            L->ev_nocache++;
            cand_unlink(L, r);
            r->born_ns = now;
            map_put(&L->cands, (uint64_t)(uintptr_t)h, (uint64_t)(uintptr_t)r);
            r->cprev = L->ct, r->cnext = NULL;
            if (L->ct) L->ct->cnext = r;
            else L->ch = r;
            L->ct = r;
            L->ncand++, L->cand_bytes += r->bytes;
            r = nx;
            continue;
        }
        map_put(&L->recs, (uint64_t)(uintptr_t)h, (uint64_t)(uintptr_t)r);
        if (map_get(&L->recs, (uint64_t)(uintptr_t)h) != (uint64_t)(uintptr_t)r) { /* no memory for its entry */
            vkb_pcache_lazy_unhold(L->t);
            break;
        }
        cand_unlink(L, r);
        map_del(&L->eager, (uint64_t)(uintptr_t)h);
        r->cand = 0, r->evicted = 1, r->real = VK_NULL_HANDLE, r->state = LS_UNMADE;
        L->unmade++, L->ev_live++, L->rec_bytes += r->bytes;
        bytes += r->bytes;
        gone_h[n++] = h;
        r = nx;
    }
    if (n) L->ev_total += n, L->ev_rounds++;
    uint64_t round = L->ev_rounds, live = L->ev_live;
    unsigned left = L->ncand;
    pthread_mutex_unlock(&L->lk);
    if (n) {
        vkb_srv_table *saved = vkb_srv_current_table();
        const char *saved_cmd = vkb_srv_current_cmd;
        vkb_srv_set_current_table(L->t); /* the layers beneath find the device by its table */
        vkb_srv_current_cmd = "vkDestroyPipeline (pipe evict: a pipeline never bound, memory low)"; /* the crash line names it */
        for (unsigned i = 0; i < n; i++) L->next.vkDestroyPipeline(L->t->device, gone_h[i], NULL);
        vkb_srv_current_cmd = saved_cmd;
        vkb_srv_set_current_table(saved);
        uint64_t av = vkb_memavail_kb() >> 10, tot = vkb_memtotal_mb();
        pthread_mutex_lock(&L->lk);
        int say = L->ev_lines++ < 200 || now - L->ev_told_ns >= 10000000000ull;
        if (say) L->ev_told_ns = now_ns();
        pthread_mutex_unlock(&L->lk);
        if (say)
            VKB_INFO("pipe evict, device %u: round %llu: evicted %u pipelines (about %llu MB: %zu KB each; their kept create infos %llu KB), reason memory low "
                     "(%llu MB free of %llu MB), %u candidates left, %llu evicted ones waiting", L->t->id, (unsigned long long)round, n,
                     (unsigned long long)((uint64_t)n * L->ev_kb >> 10), L->ev_kb, (unsigned long long)((bytes + 1023) >> 10), (unsigned long long)av,
                     (unsigned long long)tot, left, (unsigned long long)live);
    }
    free(gone_h);
    return n;
}

static void *evictor(void *arg)
{
    vkb_lazypipe *L = arg;
    vkb_cores_plain_thread();
    pthread_mutex_lock(&L->lk);
    while (!L->stop) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += L->ev_tick_ms / 1000;
        ts.tv_nsec += (long)(L->ev_tick_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&L->ev_cv, &L->lk, &ts);
        if (L->stop) break;
        if (!L->ncand || !vkb_mem_low()) continue;
        pthread_mutex_unlock(&L->lk);
        evict_round(L);
        pthread_mutex_lock(&L->lk);
    }
    pthread_mutex_unlock(&L->lk);
    return NULL;
}

/* ------------------------------------------------------------------ the wrappers */

/* the flags and structures a deferred create may not carry (a make later must be the create it stands for) */
static int bad_flags(int compute, const void *ci)
{
    const VkPipelineCreateFlags bad = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_DERIVATIVE_BIT |
                                      VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT |
                                      VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR | VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
    const VkPipelineCreateFlags2KHR bad2 = VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_2_DERIVATIVE_BIT_KHR |
                                           VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_KHR |
                                           VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT_KHR | VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR |
                                           VK_PIPELINE_CREATE_2_CAPTURE_STATISTICS_BIT_KHR |
                                           VK_PIPELINE_CREATE_2_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
    VkPipelineCreateFlags f = compute ? ((const VkComputePipelineCreateInfo *)ci)->flags : ((const VkGraphicsPipelineCreateInfo *)ci)->flags;
    const VkBaseInStructure *b = compute ? ((const VkComputePipelineCreateInfo *)ci)->pNext : ((const VkGraphicsPipelineCreateInfo *)ci)->pNext;
    if (f & bad) return 1; /* basePipelineIndex / basePipelineHandle count only with DERIVATIVE (bad above) */
    for (; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR || b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO ||
            b->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT)
            return 1;
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR && (((const VkPipelineCreateFlags2CreateInfoKHR *)b)->flags & bad2))
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ layout fingerprints (the deferral decision only) */

static uint64_t fmix(uint64_t h, uint64_t v)
{
    for (int i = 0; i < 8; i++) h = (h ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    return h;
}

/* lk held */
static uint64_t fp_dsl(vkb_lazypipe *L, const VkDescriptorSetLayoutCreateInfo *ci)
{
    uint64_t h = fmix(0xcbf29ce484222325ull, 0x64736cu), imm = 0;
    h = fmix(h, ci->flags);
    h = fmix(h, ci->bindingCount);
    const VkDescriptorSetLayoutBindingFlagsCreateInfo *bf = NULL;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) bf = (const void *)b;
        else h = fmix(h, (uint64_t)b->sType); /* any other structure changes it too */
    }
    for (uint32_t i = 0; ci->pBindings && i < ci->bindingCount; i++) {
        const VkDescriptorSetLayoutBinding *x = &ci->pBindings[i];
        h = fmix(h, x->binding);
        h = fmix(h, (uint64_t)x->descriptorType);
        h = fmix(h, x->descriptorCount);
        h = fmix(h, x->stageFlags);
        int has = x->pImmutableSamplers && x->descriptorCount &&
                  (x->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || x->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
        h = fmix(h, (uint64_t)has);
        for (uint32_t k = 0; has && k < x->descriptorCount; k++) /* only a YCbCr one keeps a create eager */
            if (x->pImmutableSamplers[k] && map_get(&L->ycs, (uint64_t)(uintptr_t)x->pImmutableSamplers[k])) imm = 1;
        h = fmix(h, bf && i < bf->bindingCount && bf->pBindingFlags ? bf->pBindingFlags[i] : 0);
    }
    return (h & ~3ull) | LP_FP_KNOWN | (imm ? LP_FP_IMM : 0);
}

/* lk held; 0: a set layout not known here */
static uint64_t fp_pl(vkb_lazypipe *L, const VkPipelineLayoutCreateInfo *ci)
{
    uint64_t h = fmix(0xcbf29ce484222325ull, 0x706cu), imm = 0;
    h = fmix(h, ci->flags);
    h = fmix(h, ci->setLayoutCount);
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) {
        VkDescriptorSetLayout s = ci->pSetLayouts ? ci->pSetLayouts[i] : VK_NULL_HANDLE;
        uint64_t f = s ? map_get(&L->dsl, (uint64_t)(uintptr_t)s) : LP_FP_KNOWN;
        if (!f) return 0;
        h = fmix(h, f);
        imm |= f & LP_FP_IMM;
    }
    h = fmix(h, ci->pushConstantRangeCount);
    for (uint32_t i = 0; ci->pPushConstantRanges && i < ci->pushConstantRangeCount; i++) {
        h = fmix(h, ci->pPushConstantRanges[i].stageFlags);
        h = fmix(h, ci->pPushConstantRanges[i].offset);
        h = fmix(h, ci->pPushConstantRanges[i].size);
    }
    return (h & ~3ull) | LP_FP_KNOWN | imm;
}

/* every structure of the create info is one the wire's encoder keeps (pipekeep encodes with it; one it drops would be missing
 * from the make later): 1 when so */
static int chain_known(const void *p)
{
    for (const VkBaseInStructure *b = p; b; b = b->pNext)
        if (!vkb_struct_size(b->sType)) return 0;
    return 1;
}

static int keepable(int compute, const void *ci)
{
    if (compute) {
        const VkComputePipelineCreateInfo *c = ci;
        return chain_known(c->pNext) && chain_known(c->stage.pNext);
    }
    const VkGraphicsPipelineCreateInfo *g = ci;
    if (!chain_known(g->pNext)) return 0;
    for (uint32_t i = 0; g->pStages && i < g->stageCount; i++)
        if (!chain_known(g->pStages[i].pNext)) return 0;
    const void *st[] = {g->pVertexInputState, g->pInputAssemblyState, g->pTessellationState, g->pViewportState, g->pRasterizationState,
                        g->pMultisampleState, g->pDepthStencilState, g->pColorBlendState, g->pDynamicState};
    for (unsigned i = 0; i < sizeof(st) / sizeof(st[0]); i++)
        if (st[i] && !chain_known(((const VkBaseInStructure *)st[i])->pNext)) return 0;
    return 1;
}

/* lk held: a candidate out of the list and the map (its record is the caller's, to cand_free outside lk) */
static void cand_unlink(vkb_lazypipe *L, lp_rec *c)
{
    if (c->cprev) c->cprev->cnext = c->cnext;
    else L->ch = c->cnext;
    if (c->cnext) c->cnext->cprev = c->cprev;
    else L->ct = c->cprev;
    c->cprev = c->cnext = NULL;
    map_del(&L->cands, (uint64_t)(uintptr_t)c->real);
    L->ncand--, L->cand_bytes -= c->bytes;
}

static void cand_free(vkb_lazypipe *L, lp_rec *c) /* lk not held: its kept create info goes (held layout / render pass destroys happen now) */
{
    vkb_pk_release(L->pk, c->k);
    free(c);
}

static VkResult create(vkb_lazypipe *L, int compute, VkDevice device, VkPipelineCache cache, uint32_t n, const void *ci,
                       const VkAllocationCallbacks *a, VkPipeline *out)
{
    size_t sz = compute ? sizeof(VkComputePipelineCreateInfo) : sizeof(VkGraphicsPipelineCreateInfo);
    int why = -1, rep = 0, isnew = 0;
    uint64_t key = 0, good = 0;
    if (cache) why = E_APP;
    else if (vkb_srv_replay_cb) why = E_REPLAY;
    else if (n != 1 || bad_flags(compute, ci)) why = E_FLAGS;
    else {
        int v = vkb_pcache_lazy_verdict(L->t, compute, ci, &key);
        /* key + layout fingerprint: what a create made by the driver puts into the made-good set (new ones too) */
        VkPipelineLayout lay = compute ? ((const VkComputePipelineCreateInfo *)ci)->layout : ((const VkGraphicsPipelineCreateInfo *)ci)->layout;
        pthread_mutex_lock(&L->lk);
        uint64_t fp = key && lay ? map_get(&L->pl, (uint64_t)(uintptr_t)lay) : 0;
        good = fp ? fmix(fmix(0xcbf29ce484222325ull, key), fp) | 1 : 0;
        int was = map_get(&L->bound, key) != 0, made = good && map_get(&L->good, good);
        rep = good && map_get(&L->mine, good);
        pthread_mutex_unlock(&L->lk);
        if (v < 0) why = E_OTHER;
        else if (!v) {
            why = E_NEW;
            /* LAZYNEW: deferred too, under the found ones' rules (layout known, no YCbCr immutable sampler, never bound, a bind history),
             * and with =1 only when the driver made this key + layout before (made-good: likely in the cache file though no list names it) */
            if (made && L->defer_on) __atomic_add_fetch(&L->n_new_good, 1, __ATOMIC_RELAXED);
            if (L->lazy_new && L->defer_on && fp && !(fp & LP_FP_IMM) && !was && L->history && (made || L->lazy_new >= 3 || (L->lazy_new == 2 && !compute)) &&
                !__atomic_load_n(&L->new_off, __ATOMIC_RELAXED) && !__atomic_load_n(&L->auto_off, __ATOMIC_RELAXED) && keepable(compute, ci))
                why = -1, isnew = 1;
        } else {
            if (!fp) why = E_OTHER;
            else if (fp & LP_FP_IMM) why = E_IMM;
            else if (was) why = E_BOUND;
            else if (!L->history && !rep) why = E_NOHIST; /* a repeat of this session's own make: its make at the bind is a find */
            else if (!made) why = E_NOTGOOD;
            else if (!keepable(compute, ci)) why = E_OTHER;
        }
        if (why < 0 && !L->defer_on) why = E_OTHER; /* VKBRIDGE_PIPE_EVICT alone: nothing deferred */
        if (why < 0 && __atomic_load_n(&L->auto_off, __ATOMIC_RELAXED)) why = E_AUTOOFF; /* LAZYAUTO's stall guard */
    }
    if (why < 0) {
        lp_rec *r = calloc(1, sizeof(*r));
        vkb_pk_ci *k = !r ? NULL : compute ? vkb_pk_keep_compute(L->pk, device, ci) : vkb_pk_keep(L->pk, device, ci);
        if (k && L->cf) vkb_pk_spill(L->pk, k, L->cf); /* its code to the file: read back only if it is made */
        if (k && (isnew ? vkb_pcache_lazy_take_new(L->t, key, (uint64_t)(uintptr_t)r) : vkb_pcache_lazy_take(L->t, key, (uint64_t)(uintptr_t)r))) {
            r->key = key, r->good = good, r->k = k, r->compute = (uint8_t)compute, r->state = LS_UNMADE, r->isnew = (uint8_t)isnew;
            r->bytes = sizeof(*r) + vkb_pk_size(k);
            pthread_mutex_lock(&L->lk);
            map_put(&L->recs, (uint64_t)(uintptr_t)r, (uint64_t)(uintptr_t)r);
            if (map_get(&L->recs, (uint64_t)(uintptr_t)r)) {
                L->c++, L->d++, L->unmade++;
                if (rep) L->d_rep++;
                if (isnew) L->d_new++;
                L->rec_bytes += r->bytes;
                line(L, 0);
                pthread_mutex_unlock(&L->lk);
                out[0] = (VkPipeline)(uintptr_t)r;
                return VK_SUCCESS;
            }
            pthread_mutex_unlock(&L->lk); /* no memory for its entry: made now after all (the cache counted it as found already) */
            vkb_pcache_lazy_unhold(L->t);
        }
        vkb_pk_release(L->pk, k);
        free(r);
        why = isnew ? E_NEW : E_OTHER;
    }
    /* made now; a base that is a stand-in is made first (its real pipeline is the base: the create stays the app's own) */
    void *copy = NULL;
    for (uint32_t i = 0; i < n; i++) {
        VkPipeline base = compute ? ((const VkComputePipelineCreateInfo *)ci)[i].basePipelineHandle : ((const VkGraphicsPipelineCreateInfo *)ci)[i].basePipelineHandle;
        if (!base) continue;
        pthread_mutex_lock(&L->lk);
        lp_rec *r = (lp_rec *)(uintptr_t)map_get(&L->recs, (uint64_t)(uintptr_t)base);
        VkPipeline real = r ? ensure(L, r, WHO_CREATE) : base;
        pthread_mutex_unlock(&L->lk);
        if (!r) continue;
        if (!copy && (copy = malloc(sz * n))) memcpy(copy, ci, sz * n);
        if (!copy) return VK_ERROR_OUT_OF_HOST_MEMORY;
        if (compute) {
            VkComputePipelineCreateInfo *c = &((VkComputePipelineCreateInfo *)copy)[i];
            c->basePipelineHandle = real;
            if (!real) c->flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
        } else {
            VkGraphicsPipelineCreateInfo *g = &((VkGraphicsPipelineCreateInfo *)copy)[i];
            g->basePipelineHandle = real;
            if (!real) g->flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
        }
    }
    const void *use = copy ? copy : ci;
    unsigned fb0 = vkb_guard_fallbacks;
    VkResult res = compute ? L->next.vkCreateComputePipelines(device, cache, n, (const VkComputePipelineCreateInfo *)use, a, out)
                           : L->next.vkCreateGraphicsPipelines(device, cache, n, (const VkGraphicsPipelineCreateInfo *)use, a, out);
    free(copy);
    /* PIPEEVICT: the create info of a pipeline that can be destroyed and made again, kept now (the app's memory is gone after this call) */
    vkb_pk_ci *ck = NULL;
    lp_rec *cr = NULL;
    uint64_t ev_big = 0;
    if (L->evict_on && n == 1 && res == VK_SUCCESS && out[0] && key && why != E_BOUND && why != E_APP && why != E_FLAGS && why != E_REPLAY &&
        vkb_guard_fallbacks == fb0 && keepable(compute, ci)) {
        ck = compute ? vkb_pk_keep_compute(L->pk, device, ci) : vkb_pk_keep(L->pk, device, ci);
        if (ck && vkb_pk_size(ck) >= L->ev_kb * 1024) {
            vkb_pk_release(L->pk, ck);
            ck = NULL, ev_big = 1;
        }
        if (ck && !(cr = calloc(1, sizeof(*cr)))) vkb_pk_release(L->pk, ck), ck = NULL;
    }
    pthread_mutex_lock(&L->lk);
    L->c += n;
    L->e[why] += n;
    L->ev_toobig += ev_big;
    int wrapped = 0;
    for (uint32_t i = 0; L->evict_on && res == VK_SUCCESS && i < n; i++) { /* the driver gave a handle value an evicted pipeline still owns */
        if (!out[i] || !map_get(&L->recs, (uint64_t)(uintptr_t)out[i])) continue;
        lp_rec *w = calloc(1, sizeof(*w));
        L->ev_wrap++;
        if (!w) continue; /* counted; a handle owned twice only until the evicted one is made or destroyed */
        w->real = out[i], w->state = LS_MADE, w->compute = (uint8_t)compute;
        map_put(&L->recs, (uint64_t)(uintptr_t)w, (uint64_t)(uintptr_t)w);
        out[i] = (VkPipeline)(uintptr_t)w;
        wrapped = 1;
    }
    if (wrapped && ck) { /* not a candidate: its handle is a record's */
        pthread_mutex_unlock(&L->lk);
        vkb_pk_release(L->pk, ck);
        free(cr);
        pthread_mutex_lock(&L->lk);
        ck = NULL, cr = NULL;
    }
    /* its key until its first bind: a bound one goes into the bind history (bound before ones are there already) */
    if (key && n == 1 && why != E_BOUND && res == VK_SUCCESS && out[0] && !wrapped) map_put(&L->eager, (uint64_t)(uintptr_t)out[0], key);
    if (cr && ck) {
        cr->key = key, cr->k = ck, cr->real = out[0], cr->compute = (uint8_t)compute, cr->cand = 1, cr->state = LS_UNMADE;
        cr->bytes = sizeof(*cr) + vkb_pk_size(ck), cr->born_ns = now_ns();
        map_put(&L->cands, (uint64_t)(uintptr_t)out[0], (uint64_t)(uintptr_t)cr);
        if (map_get(&L->cands, (uint64_t)(uintptr_t)out[0]) == (uint64_t)(uintptr_t)cr) {
            cr->cprev = L->ct, cr->cnext = NULL;
            if (L->ct) L->ct->cnext = cr;
            else L->ch = cr;
            L->ct = cr;
            L->ncand++, L->cand_bytes += cr->bytes, L->ev_kept_all += cr->bytes;
            cr = NULL, ck = NULL;
        }
    }
    /* made by the driver (no guard fallback answered it): with this layout it may be deferred in a later session */
    if (L->defer_on && good && n == 1 && res == VK_SUCCESS && out[0] && vkb_guard_fallbacks == fb0) map_put(&L->mine, good, 1);
    if (L->defer_on && good && n == 1 && res == VK_SUCCESS && out[0] && vkb_guard_fallbacks == fb0 && !map_get(&L->good, good)) {
        map_put(&L->good, good, 1);
        map_del(&L->bad, good);
        L->gdirty = 1;
    }
    line(L, 0);
    pthread_mutex_unlock(&L->lk);
    if (ck) vkb_pk_release(L->pk, ck); /* no entry for it (no memory) */
    free(cr);
    return res;
}

static VkResult VKAPI_CALL lp_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                      const VkAllocationCallbacks *a, VkPipeline *out)
{
    return create(cur(), 0, device, cache, n, ci, a, out);
}

static VkResult VKAPI_CALL lp_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                     const VkAllocationCallbacks *a, VkPipeline *out)
{
    return create(cur(), 1, device, cache, n, ci, a, out);
}

static void VKAPI_CALL lp_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    vkb_lazypipe *L = cur();
    if (p) {
        pthread_mutex_lock(&L->lk);
        lp_rec *r = (lp_rec *)(uintptr_t)map_get(&L->recs, (uint64_t)(uintptr_t)p);
        if (!r) {
            uint64_t key = map_get(&L->eager, (uint64_t)(uintptr_t)p);
            if (key) map_del(&L->eager, (uint64_t)(uintptr_t)p), bound_add(L, key);
            lp_rec *c = L->evict_on ? (lp_rec *)(uintptr_t)map_get(&L->cands, (uint64_t)(uintptr_t)p) : NULL;
            if (c) cand_unlink(L, c); /* bound: never evicted now (a command buffer of the driver holds it) */
            pthread_mutex_unlock(&L->lk);
            if (c) cand_free(L, c);
            L->next.vkCmdBindPipeline(cb, bp, p);
            return;
        }
        if (!r->bound) r->bound = 1, bound_add(L, r->key);
        VkPipeline real = ensure(L, r, vkb_srv_replay_cb ? WHO_REPLAY : WHO_CREATE);
        pthread_mutex_unlock(&L->lk);
        if (!real) { /* its make failed: nothing bound, so the replay leaves the draws / dispatches after it out (server_conn.c) */
            if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) vkb_srv_replay_gfx = 0;
            else if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) vkb_srv_replay_comp = 0;
            return;
        }
        p = real;
    }
    L->next.vkCmdBindPipeline(cb, bp, p);
}

static void VKAPI_CALL lp_DestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks *a)
{
    vkb_lazypipe *L = cur();
    if (!p) return;
    pthread_mutex_lock(&L->lk);
    lp_rec *r = (lp_rec *)(uintptr_t)map_get(&L->recs, (uint64_t)(uintptr_t)p);
    if (!r) {
        map_del(&L->eager, (uint64_t)(uintptr_t)p);
        lp_rec *c = L->evict_on ? (lp_rec *)(uintptr_t)map_get(&L->cands, (uint64_t)(uintptr_t)p) : NULL;
        if (c) cand_unlink(L, c);
        pthread_mutex_unlock(&L->lk);
        if (c) cand_free(L, c);
        L->next.vkDestroyPipeline(device, p, a);
        return;
    }
    map_del(&L->recs, (uint64_t)(uintptr_t)p);
    if (r->state == LS_MAKING || r->waiters) { /* its maker (or the last one waiting on it) lets it go */
        r->destroyed = 1;
        pthread_mutex_unlock(&L->lk);
        return;
    }
    vkb_pk_ci *k = NULL;
    VkPipeline real = r->real;
    if (r->state == LS_UNMADE || r->state == LS_QUEUED) {
        if (r->state == LS_QUEUED) {
            lp_rec **pp = &L->qh, *prev = NULL;
            while (*pp && *pp != r) prev = *pp, pp = &(*pp)->qnext;
            if (*pp) *pp = r->qnext;
            if (L->qt == r) L->qt = prev;
        }
        L->unmade--;
        if (r->evicted) L->ev_destroyed++, L->ev_live--;
        else L->g_never++;
        k = r->k;
        real = VK_NULL_HANDLE;
    }
    L->rec_bytes -= r->bytes;
    line(L, 0);
    pthread_mutex_unlock(&L->lk);
    if (k) {
        vkb_pk_release(L->pk, k);
        vkb_pcache_lazy_unhold(L->t);
    }
    if (real) L->next.vkDestroyPipeline(device, real, a);
    free(r);
}

static VkResult VKAPI_CALL lp_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                 VkShaderModule *out)
{
    vkb_lazypipe *L = cur();
    VkResult r = L->next.vkCreateShaderModule(device, ci, a, out);
    if (r == VK_SUCCESS) vkb_pk_module_created(L->pk, *out, ci);
    return r;
}

static void VKAPI_CALL lp_DestroyShaderModule(VkDevice device, VkShaderModule m, const VkAllocationCallbacks *a)
{
    vkb_lazypipe *L = cur();
    vkb_pk_module_destroyed(L->pk, m);
    L->next.vkDestroyShaderModule(device, m, a);
}

static VkResult VKAPI_CALL lp_CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *a,
                                                        VkDescriptorSetLayout *out)
{
    vkb_lazypipe *L = cur();
    VkResult r = L->next.vkCreateDescriptorSetLayout(device, ci, a, out);
    if (r == VK_SUCCESS && *out) {
        pthread_mutex_lock(&L->lk);
        uint64_t f = fp_dsl(L, ci);
        map_put(&L->dsl, (uint64_t)(uintptr_t)*out, f);
        pthread_mutex_unlock(&L->lk);
    }
    return r;
}

static VkResult VKAPI_CALL lp_CreateSampler(VkDevice device, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *out)
{
    vkb_lazypipe *L = cur();
    VkResult r = L->next.vkCreateSampler(device, ci, a, out);
    int ycbcr = 0;
    for (const VkBaseInStructure *b = ci ? ci->pNext : NULL; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO) ycbcr = 1;
    if (r == VK_SUCCESS && *out && ycbcr) {
        pthread_mutex_lock(&L->lk);
        map_put(&L->ycs, (uint64_t)(uintptr_t)*out, 1);
        pthread_mutex_unlock(&L->lk);
    }
    return r;
}

static void VKAPI_CALL lp_DestroySampler(VkDevice device, VkSampler s, const VkAllocationCallbacks *a)
{
    vkb_lazypipe *L = cur();
    if (s) {
        pthread_mutex_lock(&L->lk);
        map_del(&L->ycs, (uint64_t)(uintptr_t)s);
        pthread_mutex_unlock(&L->lk);
    }
    L->next.vkDestroySampler(device, s, a);
}

static void VKAPI_CALL lp_DestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout l, const VkAllocationCallbacks *a)
{
    vkb_lazypipe *L = cur();
    if (l) {
        pthread_mutex_lock(&L->lk);
        map_del(&L->dsl, (uint64_t)(uintptr_t)l);
        pthread_mutex_unlock(&L->lk);
    }
    L->next.vkDestroyDescriptorSetLayout(device, l, a);
}

static VkResult VKAPI_CALL lp_CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a,
                                                   VkPipelineLayout *out)
{
    vkb_lazypipe *L = cur();
    VkResult r = L->next.vkCreatePipelineLayout(device, ci, a, out);
    if (r == VK_SUCCESS && *out) {
        pthread_mutex_lock(&L->lk);
        uint64_t f = fp_pl(L, ci);
        if (f) map_put(&L->pl, (uint64_t)(uintptr_t)*out, f);
        else map_del(&L->pl, (uint64_t)(uintptr_t)*out); /* a set layout not seen: never deferred */
        pthread_mutex_unlock(&L->lk);
    }
    return r;
}

static void VKAPI_CALL lp_DestroyPipelineLayout(VkDevice device, VkPipelineLayout l, const VkAllocationCallbacks *a)
{
    vkb_lazypipe *L = cur();
    if (l && vkb_pk_layout_destroy(L->pk, l)) return; /* a kept create info names it: destroyed with the last of them */
    L->next.vkDestroyPipelineLayout(device, l, a);
}

static void VKAPI_CALL lp_DestroyRenderPass(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks *a)
{
    vkb_lazypipe *L = cur();
    if (rp && vkb_pk_render_pass_destroy(L->pk, rp)) return;
    L->next.vkDestroyRenderPass(device, rp, a);
}

/* ------------------------------------------------------------------ the scan, the device */

void vkb_lazypipe_scan(vkb_srv_table *t, const uint8_t *s, size_t len)
{
    vkb_lazypipe *L = t ? t->lazypipe : NULL;
    if (!L || !s || !__atomic_load_n(&L->unmade, __ATOMIC_RELAXED)) return;
    unsigned queued = 0;
    pthread_mutex_lock(&L->lk);
    for (size_t pos = 0; pos + 8 <= len;) {
        uint32_t id, n;
        memcpy(&id, s + pos, 4);
        memcpy(&n, s + pos + 4, 4);
        pos += 8;
        if (n > len - pos) break;
        if (id == VKB_CMD_vkCmdBindPipeline && n >= 20) { /* command buffer (8), bind point (4), pipeline (8) */
            uint64_t h;
            memcpy(&h, s + pos + 12, 8);
            lp_rec *r = (lp_rec *)(uintptr_t)map_get(&L->recs, h);
            if (r && r->state == LS_UNMADE) {
                r->state = LS_QUEUED;
                r->qnext = NULL;
                if (L->qt) L->qt->qnext = r;
                else L->qh = r;
                L->qt = r;
                queued++;
            }
        }
        pos += ((size_t)n + 7) & ~(size_t)7;
    }
    if (queued) pthread_cond_broadcast(&L->work_cv);
    pthread_mutex_unlock(&L->lk);
}

/* extensions whose calls name a pipeline outside vkCreate*Pipelines / vkCmdBindPipeline / vkDestroyPipeline: a destroyed driver pipeline would be named there */
static const char *evict_blocker(const VkDeviceCreateInfo *ci)
{
    static const char *const names[] = {"VK_KHR_ray_tracing_pipeline", "VK_NV_ray_tracing", "VK_NV_device_generated_commands",
                                        "VK_NV_device_generated_commands_compute", "VK_EXT_device_generated_commands", "VK_KHR_pipeline_executable_properties",
                                        "VK_AMD_shader_info", "VK_ARM_data_graph", "VK_EXT_pipeline_properties", "VK_HUAWEI_subpass_shading",
                                        "VK_KHR_pipeline_binary", "VK_AMDX_shader_enqueue", "VK_NV_cuda_kernel_launch"};
    for (uint32_t i = 0; ci && i < ci->enabledExtensionCount; i++)
        for (size_t k = 0; k < sizeof(names) / sizeof(*names); k++)
            if (ci->ppEnabledExtensionNames[i] && !strcmp(ci->ppEnabledExtensionNames[i], names[k])) return names[k];
    return NULL;
}

/* <name><ext> beside the device's cache file <name>.vkpc */
static void beside(char *out, size_t cap, const char *vkpc, const char *ext)
{
    size_t fl = strlen(vkpc);
    snprintf(out, cap, "%.*s%s", (int)(fl > 5 && !strcmp(vkpc + fl - 5, ".vkpc") ? fl - 5 : fl), vkpc, ext);
}

static uint64_t test_num(const char *name, uint64_t dflt) /* host tests only (getenv: not read on a phone) */
{
    const char *s = getenv(name);
    return s && *s >= '0' && *s <= '9' ? strtoull(s, NULL, 10) : dflt;
}

/* LAZYAUTO (VKBRIDGE_LAZY_PIPES unset or empty): 1 = defer for this device, `why` the on line's reason. The bind history's key count
 * is read from its header (validated as hist_read_m does) before anything is allocated. */
static int lazy_auto(vkb_srv_table *t, const char *file, char *why, size_t cap)
{
    const char *a = vkb_srv_env("VKBRIDGE_LAZY_AUTO");
    if (a && !strcmp(a, "0")) return 0;
    if (!t->pcache || !file) return 0;
    uint64_t ram = vkb_memtotal_mb();
    if (!ram || ram >= LP_AUTO_RAM_MB) return 0;
    uint64_t listed = vkb_pcache_listed(t), want = test_num("VKBRIDGE_TEST_LAZY_AUTO_KEYS", LP_AUTO_KEYS);
    if (listed < want || !listed) return 0;
    char p[600];
    beside(p, sizeof(p), file, ".lazyoff");
    if (access(p, F_OK) == 0) {
        VKB_INFO("lazy pipelines, device %u: auto off (first-bind stalls in an earlier session: %s; VKBRIDGE_LAZY_PIPES=1 turns it on)", t->id, p);
        return 0;
    }
    beside(p, sizeof(p), file, ".bound");
    uint64_t nb = 0;
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        lp_hdr h;
        struct stat st;
        if (pread(fd, &h, sizeof(h), 0) == (ssize_t)sizeof(h) && !memcmp(h.magic, LP_BOUND_MAGIC, 8) && h.version == 1 &&
            fstat(fd, &st) == 0 && (uint64_t)st.st_size == sizeof(h) + h.n * 8)
            nb = h.n;
        close(fd);
    }
    uint64_t pctl = test_num("VKBRIDGE_TEST_LAZY_AUTO_PCT", LP_AUTO_PCT);
    double share = 100.0 * (double)nb / (double)listed;
    if (nb && nb * 100 >= listed * pctl) {
        VKB_INFO("lazy pipelines, device %u: auto off (bound before %llu of %llu = %.1f %% >= %llu %%): RAM %llu MB", t->id,
                 (unsigned long long)nb, (unsigned long long)listed, share, (unsigned long long)pctl, (unsigned long long)ram);
        return 0;
    }
    if (nb)
        snprintf(why, cap, "auto: RAM %llu MB < %d, %llu pipelines listed, bound before %llu = %.1f %%", (unsigned long long)ram,
                 LP_AUTO_RAM_MB, (unsigned long long)listed, (unsigned long long)nb, share);
    else
        snprintf(why, cap, "auto: RAM %llu MB < %d, %llu pipelines listed, no bind history yet: this session learns", (unsigned long long)ram,
                 LP_AUTO_RAM_MB, (unsigned long long)listed);
    return 1;
}

void vkb_lazypipe_device_init(vkb_srv_table *t, const VkDeviceCreateInfo *dci)
{
    const char *v = vkb_srv_env("VKBRIDGE_LAZY_PIPES"), *ev = vkb_srv_env("VKBRIDGE_PIPE_EVICT");
    int defer_on = v && (!strcmp(v, "1") || !strcmp(v, "defer")); /* count (the default) and 0: nothing deferred */
    char autow[240] = "";
    int auto_on = !v || !*v ? lazy_auto(t, vkb_pcache_file(t), autow, sizeof(autow)) : 0;
    if (auto_on) defer_on = 1;
    int evict_on = ev && !strcmp(ev, "1");
    const char *blocker = evict_on ? evict_blocker(dci) : NULL;
    if (blocker) {
        VKB_INFO("pipe evict, device %u: off (the device enabled %s: it names pipelines outside create / bind / destroy)", t->id, blocker);
        evict_on = 0;
    }
    if (!defer_on && !evict_on) return;
    const char *file = vkb_pcache_file(t);
    vkb_dispatch *dt = &t->dt;
    if (!t->pcache || !file || !dt->vkCreateGraphicsPipelines || !dt->vkCreateComputePipelines || !dt->vkDestroyPipeline ||
        !dt->vkCmdBindPipeline || !dt->vkCreateShaderModule || !dt->vkDestroyShaderModule || !dt->vkDestroyPipelineLayout ||
        !dt->vkDestroyRenderPass || !dt->vkCreateDescriptorSetLayout || !dt->vkDestroyDescriptorSetLayout || !dt->vkCreatePipelineLayout) {
        VKB_INFO("lazy pipelines, device %u: off (%s)", t->id, !t->pcache || !file ? "no pipeline cache file for it" : "a call missing");
        return;
    }
    vkb_lazypipe *L = calloc(1, sizeof(*L));
    if (!L) return;
    L->t = t;
    L->defer_on = defer_on, L->evict_on = evict_on;
    L->auto_mode = auto_on;
    beside(L->offpath, sizeof(L->offpath), file, ".lazyoff");
    L->next = *dt;
    if (!(L->pk = vkb_pk_create(&L->next))) {
        free(L);
        return;
    }
    pthread_mutex_init(&L->lk, NULL);
    pthread_cond_init(&L->work_cv, NULL);
    pthread_cond_init(&L->done_cv, NULL);
    pthread_cond_init(&L->ev_cv, NULL);
    snprintf(L->vkpc, sizeof(L->vkpc), "%s", file);
    size_t fl = strlen(L->vkpc);
    snprintf(L->path, sizeof(L->path), "%.*s.bound", (int)(fl > 5 && !strcmp(L->vkpc + fl - 5, ".vkpc") ? fl - 5 : fl), L->vkpc);
    L->history = hist_read(L->path, &L->bound) && L->bound.live > 0; /* a 0-key file (older builds' probe devices) = none yet */
    snprintf(L->gpath, sizeof(L->gpath), "%.*s.good", (int)(fl > 5 && !strcmp(L->vkpc + fl - 5, ".vkpc") ? fl - 5 : fl), L->vkpc);
    hist_read_m(L->gpath, LP_GOOD_MAGIC, &L->good);
    const char *cfs = vkb_srv_env("VKBRIDGE_LAZY_CODEFILE");
    if (defer_on && !(cfs && !strcmp(cfs, "0"))) L->cf = vkb_codefile_open(L->vkpc); /* on by default (12-08); =0 keeps the code in RAM */
    const char *imf = vkb_srv_env("VKBRIDGE_LAZY_IMITATE_FAIL");
    L->imitate_fail = imf && *imf && strcmp(imf, "0");
    const char *im = vkb_srv_env("VKBRIDGE_LAZY_IMITATE_MS"), *sl = vkb_srv_env("VKBRIDGE_PCACHE_SLOW_MS"), *th = vkb_srv_env("VKBRIDGE_LAZY_THREADS");
    L->imitate_ms = im && *im ? atof(im) : 0;
    L->slow_ms = sl && *sl ? atof(sl) : LP_SLOW_MS_DEFAULT;
    { const char *g = vkb_srv_env("VKBRIDGE_LAZY_GATE"); L->gate_strict = g && *g == '1'; }
    { /* LAZYNEW: 1 made-good only, 2 every new create (a compile at its first bind possible); off by default */
        const char *ln = vkb_srv_env("VKBRIDGE_LAZY_NEW");
        L->lazy_new = defer_on && ln && *ln >= '1' && *ln <= '3' && !ln[1] ? *ln - '0' : 0;
        if (L->lazy_new)
            VKB_INFO("lazy pipelines, device %u: new creates deferred too (VKBRIDGE_LAZY_NEW=%d: %s)", t->id, L->lazy_new,
                     L->lazy_new == 1 ? "only those the driver made with this layout before"
                     : L->lazy_new == 2 ? "graphics ones, compute ones made before; a graphics first bind may compile"
                                        : "all of them; a first bind may compile");
    }
    int nt = th && *th ? atoi(th) : LP_THREADS_DEFAULT;
    nt = nt < 1 ? 1 : nt > LP_THREADS_MAX ? LP_THREADS_MAX : nt;
    if (evict_on) {
        const char *a = vkb_srv_env("VKBRIDGE_PIPE_EVICT_AGE_S"), *tk = vkb_srv_env("VKBRIDGE_PIPE_EVICT_TICK_MS"), *bt = vkb_srv_env("VKBRIDGE_PIPE_EVICT_BATCH"),
                   *kb = vkb_srv_env("VKBRIDGE_PIPE_EVICT_KB");
        L->ev_age_s = a && *a ? atof(a) : 20.0;
        L->ev_tick_ms = tk && *tk ? atoi(tk) : 1000;
        L->ev_batch = bt && *bt ? atoi(bt) : 200;
        L->ev_kb = kb && *kb ? (size_t)atol(kb) : 32;
        if (L->ev_age_s < 0) L->ev_age_s = 0;
        if (L->ev_tick_ms < 50) L->ev_tick_ms = 50;
        if (L->ev_batch < 1) L->ev_batch = 1;
        if (L->ev_batch > 100000) L->ev_batch = 100000;
        if (L->ev_kb < 1) L->ev_kb = 1;
    }
    pthread_mutex_lock(&L->lk); /* the workers wait for it (th[0] is read by them) */
    for (int i = 0; i < nt; i++) {
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 4u << 20); /* as the connection threads: the driver's compiler may run on it */
        if (pthread_create(&L->th[L->nthreads], &at, worker, L) == 0) L->nthreads++;
        pthread_attr_destroy(&at);
    }
    if (evict_on) {
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 1u << 20);
        L->evth_on = pthread_create(&L->evth, &at, evictor, L) == 0;
        pthread_attr_destroy(&at);
    }
    pthread_mutex_unlock(&L->lk);
    t->lazypipe = L;
    if (auto_on) vkb_pcache_lazy_defer_on(t); /* a partial list's keys kept for the verdicts, as with VKBRIDGE_LAZY_PIPES=1 */
    dt->vkCreateGraphicsPipelines = lp_CreateGraphicsPipelines;
    dt->vkCreateComputePipelines = lp_CreateComputePipelines;
    dt->vkDestroyPipeline = lp_DestroyPipeline;
    dt->vkCmdBindPipeline = lp_CmdBindPipeline;
    dt->vkCreateShaderModule = lp_CreateShaderModule;
    dt->vkDestroyShaderModule = lp_DestroyShaderModule;
    dt->vkDestroyPipelineLayout = lp_DestroyPipelineLayout;
    dt->vkDestroyRenderPass = lp_DestroyRenderPass;
    dt->vkCreateDescriptorSetLayout = lp_CreateDescriptorSetLayout;
    dt->vkDestroyDescriptorSetLayout = lp_DestroyDescriptorSetLayout;
    dt->vkCreatePipelineLayout = lp_CreatePipelineLayout;
    dt->vkCreateSampler = lp_CreateSampler;
    dt->vkDestroySampler = lp_DestroySampler;
    if (defer_on)
        VKB_INFO("lazy pipelines, device %u: on (%s): found pipelines never bound before are made at their first bind; "
                 "bind history %s (%s, %u keys), made-good set %u; %d threads for the scans%s", t->id, auto_on ? autow : "VKBRIDGE_LAZY_PIPES=1", L->path,
                 L->history ? "there" : "none yet: this session learns", L->bound.live, L->good.live, L->nthreads,
                 L->imitate_fail ? " (VKBRIDGE_LAZY_IMITATE_FAIL: every make fails)" : "");
    if (evict_on)
        VKB_INFO("pipe evict, device %u: on (VKBRIDGE_PIPE_EVICT=1): while memory is low the driver pipelines never bound and older than %.0f s are destroyed "
                 "(%d at a time, every %d ms, oldest first, about %zu KB each, none kept above that size) and made again at their first bind%s", t->id,
                 L->ev_age_s, L->ev_batch, L->ev_tick_ms, L->ev_kb, L->evth_on ? "" : " (no thread: nothing is evicted)");
}

void vkb_lazypipe_device_destroy(vkb_srv_table *t)
{
    vkb_lazypipe *L = t->lazypipe;
    if (!L) return;
    pthread_mutex_lock(&L->lk);
    L->stop = 1;
    pthread_cond_broadcast(&L->work_cv);
    pthread_cond_broadcast(&L->ev_cv);
    pthread_mutex_unlock(&L->lk);
    if (L->evth_on) pthread_join(L->evth, NULL); /* a round under way ends first */
    for (int i = 0; i < L->nthreads; i++) pthread_join(L->th[i], NULL); /* a make under way ends first */
    vkb_srv_table *saved = vkb_srv_current_table(); /* a process's clean-up runs with no table set: the releases below go down the layers */
    vkb_srv_set_current_table(t);
    /* stand-ins left alive: their kept create infos go (held layout / render pass destroys happen now); a made one's pipeline is
     * the app's to leave alive, as any pipeline it did not destroy (the device takes it) */
    for (uint32_t i = 0; i < L->recs.cap; i++) {
        if (!L->recs.k[i] || L->recs.k[i] == LP_DEAD) continue;
        lp_rec *r = (lp_rec *)(uintptr_t)L->recs.v[i];
        if (r->k) {
            vkb_pk_release(L->pk, r->k);
            vkb_pcache_lazy_unhold(t);
        }
        free(r);
    }
    if (L->evict_on) {
        pthread_mutex_lock(&L->lk);
        eline(L, 1);
        pthread_mutex_unlock(&L->lk);
    }
    for (uint32_t i = 0; i < L->cands.cap; i++) { /* PIPEEVICT: candidates left alive: their kept create infos go; their pipelines are the app's */
        if (!L->cands.k[i] || L->cands.k[i] == LP_DEAD) continue;
        lp_rec *c = (lp_rec *)(uintptr_t)L->cands.v[i];
        vkb_pk_release(L->pk, c->k);
        free(c);
    }
    map_free(&L->cands), L->ch = L->ct = NULL, L->ncand = 0, L->cand_bytes = 0;
    pthread_mutex_lock(&L->lk);
    line(L, 1);
    /* a first session that bound something writes its history (the binds set dirty): the next one has one. A device that bound
     * nothing writes none: re8.exe's 0.25 s first device (36 creates, no bind) made the game's main device read 'there, 0 keys'
     * and never learn (G925 tablet learn-try2 srv.log:2212-2353) */
    pthread_mutex_unlock(&L->lk);
    hist_write(L, "at the device's end");
    if (L->cf) { /* every kept create info is released above: nothing reads it any more */
        vkb_codefile_line(L->cf, t->id, "device end");
        vkb_codefile_close(L->cf);
        L->cf = NULL;
    }
    vkb_dispatch *dt = &t->dt;
#define UNHOOK(f, w) if (dt->f == w) dt->f = L->next.f
    UNHOOK(vkCreateGraphicsPipelines, lp_CreateGraphicsPipelines);
    UNHOOK(vkCreateComputePipelines, lp_CreateComputePipelines);
    UNHOOK(vkDestroyPipeline, lp_DestroyPipeline);
    UNHOOK(vkCmdBindPipeline, lp_CmdBindPipeline);
    UNHOOK(vkCreateShaderModule, lp_CreateShaderModule);
    UNHOOK(vkDestroyShaderModule, lp_DestroyShaderModule);
    UNHOOK(vkDestroyPipelineLayout, lp_DestroyPipelineLayout);
    UNHOOK(vkDestroyRenderPass, lp_DestroyRenderPass);
    UNHOOK(vkCreateDescriptorSetLayout, lp_CreateDescriptorSetLayout);
    UNHOOK(vkDestroyDescriptorSetLayout, lp_DestroyDescriptorSetLayout);
    UNHOOK(vkCreatePipelineLayout, lp_CreatePipelineLayout);
    UNHOOK(vkCreateSampler, lp_CreateSampler);
    UNHOOK(vkDestroySampler, lp_DestroySampler);
#undef UNHOOK
    vkb_srv_set_current_table(saved);
    t->lazypipe = NULL;
    vkb_pk_destroy(L->pk);
    map_free(&L->recs), map_free(&L->eager), map_free(&L->bound), map_free(&L->good), map_free(&L->bad), map_free(&L->mine), map_free(&L->dsl), map_free(&L->pl), map_free(&L->ycs);
    pthread_cond_destroy(&L->work_cv);
    pthread_cond_destroy(&L->done_cv);
    pthread_cond_destroy(&L->ev_cv);
    pthread_mutex_destroy(&L->lk);
    free(L);
}
