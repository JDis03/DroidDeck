/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Pipeline recipes in the server (the file and its ids: server_recipe.c).
 * VKBRIDGE_RECIPE (per game: a built-in preset or <cache dir>/presets/<appid>.env, or
 * <cache dir>/env): 1 record + replay, 2 record only (the device test's A arm), 0 or unset off.
 *
 * Recording: this layer sits between vpreplay and async (server_instance.c), so it sees every graphics and compute (12-09) create info as it
 * goes down to the layers that rewrite create infos and to the pipeline cache. Each create info, and the shader modules,
 * samplers, set and pipeline layouts and render passes it names, goes into <cache dir>/<game key>.vkrcp once per content
 * (records are buffered: written when 64 KB filled, every 2 s and at the device's end). The cost on the game's thread is
 * said in the game-side line (us per create).
 *
 * Replay: at the device's creation, when its recipe has pipelines, one thread at nice 19 makes them in file order through
 * the layers beneath this one (the game's own way: same rewrites, same pipeline cache, same driver hash), each destroyed at
 * once - what stays is the compile in the driver's cache, saved with the .vkpc as before - so the game's own create of it
 * later is a cache find. Never in the game's way:
 *   - a compile waits while a game create is in flight or ended under 100 ms ago (VKBRIDGE_RECIPE_YIELD=0: it does not - a
 *     loading screen's serial compiles then get a second compiler beside them, a device-test arm), and enters the compile gate
 *     only with two slots free and memory not low (vkb_compile_gate_try_bg);
 *   - memory low (MemAvailable under an eighth of RAM, the server's line) stops it for the session;
 *   - a crash of its compile (contained by the guard, never counted toward poisoning the device) stops it for good on the
 *     device and puts that entry in <recipe>.bad (never made again);
 *   - adaptive stop: after 200 game creates, under 10 % of them in the recipe = the recipe does not fit this game's build;
 *   - entries the cache already holds are skipped before anything is made for them (a done list beside the .vkpc, then the
 *     pipeline cache's own keys), so a warm session costs microseconds per entry.
 * Compile bursts (12-09): a run of pipeline creates (graphics and compute, no pause of RCP_BURST_QUIET_NS with none in flight)
 * that passes VKBRIDGE_RECIPE_BURST creates (default RCP_BURST_DEFAULT = 0: off, everything recorded as before; 1000 as tested) at RCP_BURST_RATE a
 * second or more is a game's own compile screen or start-up pre-compile: past that number its shader code and graphics pipelines
 * are not recorded (samplers, layouts and render passes still are) until the run pauses or its rate falls under RCP_BURST_RATE.
 * The game makes those pipelines itself at every start (the replay waits while it does), and they filled the file before the
 * pipelines that hitch were made: Lies of P, Galaxy Tab S10+ (Mali-G720) 12-09 - its 512 MB cap filled 4.5 min into its
 * shader-compile screen (~12,000 graphics pipelines, 21,325 records), so the title's, the menu's and gameplay's were refused.
 * The game-side line says how many were left out and in how many bursts.
 * Lines: 'recipe: device N: <file>: R records (G pipelines), replay on|off (why)' at the start; 'recipe replay: device N: X/G
 * made, K already cached, F failed, M left out, O objects made, S s CPU, paused P s for the game's compiles, Q s for the
 * compile gate: done | stopped (why) | so far' every 30 s and at its end; 'recipe game side: device N: C creates, R in the
 * recipe (B made before the ask), M not in it; recorded +A records (K KB file), recording U us per create (max X us)' every
 * 30 s and at the device's end; 'recipe: device N (<process>) takes the recording of <file> from device O (<process>): A new creates
 * vs B (K kept records written)' when the writer's role goes to a device of another process (writers[] below).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_cores.h"
#include "server_recipe.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* format version: 1 = graphics records only (the shipped behaviour); 2 (12-09) = compute records too (VKB_RCP_COMP), only with
 * VKBRIDGE_RECIPE_COMPUTE=1 (off by default): a version-1 file is then taken over at the first start */
#define RCP_FMT_V1 1u
#define RCP_FMT_V2 2u
#define RCP_FMTX ((uint64_t)(RCP_FMT_V1 ^ RCP_FMT_V2) << 56) /* two fps of one program, compute records on / off */
#define RCP_LOG_PERIOD_S 30.0
#define RCP_FLUSH_S 2.0
#define RCP_APP_QUIET_NS 100000000ull /* a game create under 100 ms ago: the replay waits */
#define RCP_PAUSE_US 20000
#define RCP_ADAPT_MIN 200
#define RCP_ADAPT_PCT 10
#define RCP_KEEP_OBJECTS 256
#define RCP_THR_MAX 8
#define RCP_W4_LOW_MB 1536 /* under this MemAvailable the warm replay takes 1 thread and phase 2 stops */
#define RCP_MAX_MB_DEFAULT 256u
/* VKBRIDGE_RECIPE unset (12-10): record only, for every game, so an update's idle replay has the game's creates. Such files carry a
 * '.auto' mark (touched at each start) and stay within RCP_DEFAULT_GAME_MB each and VKBRIDGE_RECIPE_TOTAL_MB together (the least
 * recently started marked file goes first; a row's file - no mark - and the current game's never). */
#define RCP_DEFAULT_GAME_MB 128u
/* (Elden Ring on a Mali-G720 tablet: 'reached its limit (131071 KB): nothing more is recorded'): 128 MB was also the ceiling of what a
 * replay copied onto the heap (W4: one copy for all threads). Replays read the file in place since (pread), so the server's memory no
 * longer grows with the file; only storage does: 512 MB with >= 8 GB free, 256 with >= 4 GB, 128 below (VKBRIDGE_RECIPE_MAX_MB wins).
 * VKBRIDGE_TEST_FREE_MB stands in for the free storage (host tests), as in server_pcache.c. */
static uint64_t rcp_free_mb(const char *dir)
{
    const char *v = vkb_srv_env("VKBRIDGE_TEST_FREE_MB");
    struct statvfs sv;
    if (v && *v) return strtoull(v, NULL, 10);
    return dir && statvfs(dir, &sv) == 0 ? ((uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize) >> 20 : 0;
}
static long default_game_mb(uint64_t f) { return f >= 8192 ? 512 : f >= 4096 ? 256 : RCP_DEFAULT_GAME_MB; }
/* all default-recorded games together (VKBRIDGE_RECIPE_TOTAL_MB wins): a player with many games keeps their recordings where
 * storage allows: 4096 MB with >= 16 GB free, 2048 with >= 8 GB, else RCP_TOTAL_MB_DEFAULT */
#define RCP_TOTAL_MB_DEFAULT 1024u
static long default_total_mb(uint64_t f) { return f >= 16384 ? 4096 : f >= 8192 ? 2048 : RCP_TOTAL_MB_DEFAULT; }
#define RCP_DONE_MAGIC "VKBRDON1"
#ifndef VKB_GIT
#define VKB_GIT "unknown"
#endif
/* W2 S1 (12-10): the done list is keyed by the recipe's fingerprint AND this server's build. The fingerprint covers the translator and
 * the exposed features, not our own rewrites (errata, SPIR-V fixes, per-game rows): after a bridge update that changes what the driver
 * gets, an old list said 'all already in the cache' and the replay checked nothing. Another build drops the list, so the replay checks
 * each entry against the pipeline cache's own keys (microseconds an entry) and compiles only what changed. A build without a git id
 * ("unknown") adds its build time: it errs toward checking. VKBRIDGE_TEST_BUILD_ID stands for another build in host tests. */
static uint64_t rcp_build_hash(void)
{
    const char *tb = vkb_srv_env("VKBRIDGE_TEST_BUILD_ID");
    const char *b = tb && *tb ? tb : VKB_GIT;
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *c = b; *c; c++) h = (h ^ (uint8_t)*c) * 0x100000001b3ull;
    if (!(tb && *tb) && !strcmp(VKB_GIT, "unknown"))
        for (const char *c = __DATE__ " " __TIME__; *c; c++) h = (h ^ (uint8_t)*c) * 0x100000001b3ull;
    return h ? h : 1;
}
#define RCP_BURST_DEFAULT 0u /* off by default (s8h): VKBRIDGE_RECIPE_BURST=1000 = the rule as tested */
#define RCP_BURST_QUIET_NS 2000000000ull /* a pause this long with no create in flight ends a run */
#define RCP_BURST_RATE 10u               /* creates a second over the run, at least, for it to be a burst */
#define RCP_BURST_LINES 8

/* ------------------------------------------------------------------ a u64 set (open addressing, 0 never a member) */
typedef struct u64set {
    uint64_t *k;
    size_t cap, n;
} u64set;

static int set_has(const u64set *s, uint64_t k)
{
    if (!s->cap || !k) return 0;
    for (size_t i = (size_t)(k * 0x9E3779B97F4A7C15ull >> 17) & (s->cap - 1);; i = (i + 1) & (s->cap - 1)) {
        if (!s->k[i]) return 0;
        if (s->k[i] == k) return 1;
    }
}

static int set_add(u64set *s, uint64_t k) /* 1: added */
{
    if (!k || set_has(s, k)) return 0;
    if ((s->n + 1) * 4 >= s->cap * 3) {
        size_t nc = s->cap ? s->cap * 2 : 1024;
        uint64_t *nk = calloc(nc, sizeof(*nk));
        if (!nk) return 0;
        for (size_t i = 0; i < s->cap; i++)
            if (s->k[i]) {
                size_t j = (size_t)(s->k[i] * 0x9E3779B97F4A7C15ull >> 17) & (nc - 1);
                while (nk[j]) j = (j + 1) & (nc - 1);
                nk[j] = s->k[i];
            }
        free(s->k);
        s->k = nk, s->cap = nc;
    }
    size_t i = (size_t)(k * 0x9E3779B97F4A7C15ull >> 17) & (s->cap - 1);
    while (s->k[i]) i = (i + 1) & (s->cap - 1);
    s->k[i] = k;
    s->n++;
    return 1;
}

static void set_free(u64set *s)
{
    free(s->k);
    memset(s, 0, sizeof(*s));
}

/* ------------------------------------------------------------------ the layer's state */
typedef struct vkb_recipe {
    vkb_srv_table *t;
    vkb_dispatch next; /* beneath this layer */
    int mode;          /* 1 record + replay, 2 record only */
    char path[600];    /* <cache dir>/<key>-<fp>-<gpu>.vkrcp: one file per engine fingerprint and GPU (12-01) */
    char done_path[600]; /* <the .vkpc>.rcpdone ("" without a saved cache) */
    uint64_t fp;
    pthread_mutex_t lock; /* rec, the sets, the game-side counts */
    vkb_rcp *rec;
    int dead;             /* stopped: every call passes straight down (atomic) */
    int writer;           /* this device records into path (one device per path at a time: claim_path; atomic, set under lock) */
    int may_take;         /* read only, with an engine, the writer another process's: it may take the recording over (take_over; atomic) */
    uint64_t ro_new;      /* read only: the game's creates not in the recipe (atomic, added under lock) */
    uint64_t max_bytes;   /* the file's limit (VKBRIDGE_RECIPE_MAX_MB), for a writer's open at a takeover */
    int test_open_fail;   /* VKBRIDGE_TEST_RECIPE_TAKEOVER_OPEN_FAIL=1 (host tests): its writer's open at a takeover fails */
    int full_told;
    uint8_t *dev_enc;     /* W2 S2: the device's create info, wire-encoded (common/gen: every struct's pointers, the pNext chain) */
    size_t dev_len;
    uint8_t *inst_enc;    /* W2 S2 part 2: its instance's create info, the same way (the engine name/version: the same fingerprint, the same rewrites) */
    size_t inst_len;
    int warm;             /* W2 S2 part 2: the server's own warm replay (key <game>.warm): reads the game's recipe, replays it, records nothing */
    int finished;         /* the replay thread has ended (atomic) */
    long make_delay_ms;   /* VKBRIDGE_TEST_RECIPE_MAKE_DELAY_MS (host tests): each replay compile takes this much longer */
    uint64_t done_fp;     /* W2 S1: the done list's key = fp ^ this server build's hash */
    char wl_base[512];    /* a warm replay: the start of its warm files' names (vkb_pcache_warm_base), "" else */
    uint64_t dev_fp;      /* this device's fp (fp itself is the seed's while a warm reads a compute seed in place) */
    u64set in_game;       /* a warm replay: of done, those the game's own cache file holds (under lock): not in the warm files */
    u64set done;          /* recipe pipeline ids the cache holds or that are made this session (the replay skips them) */
    u64set made_ahead;    /* made by the replay this session */
    u64set bad;           /* <recipe>.bad: crashed the compiler once */
    /* the game's side */
    uint64_t g_creates, g_in, g_before, g_not, g_refused;
    uint64_t g_comp; /* of g_creates, compute */
    uint64_t rec_ns, rec_n, rec_max_ns;
    uint64_t written0;
    double last_game_line, last_flush;
    int app_inflight;     /* game creates in flight (atomic) */
    uint64_t last_app_ns; /* when the last one ended (atomic) */
    /* the replay (1-RCP_THR_MAX threads over one copy of the file, records split by index) */
    pthread_t ths[RCP_THR_MAX];
    int th_on;            /* threads made */
    int nthr;             /* threads wanted */
    int thr_live;         /* threads still replaying (atomic) */
    int nice_v;           /* 19, or 10 (warm, phase 2) */
    uint8_t *rbuf;        /* the file, read once for every thread */
    size_t rlen;
    int stop;             /* atomic */
    uint64_t gfx_total, r_made, r_known, r_failed, r_missing, r_objects, r_bad; /* the replay's counts are atomic */
    double cpu_s, last_replay_line;
    uint64_t paused_game_us, paused_gate_us; /* atomic */
    /* phase 2: a seed taken at this start replays in the game's own device until the game plays */
    int phase2;
    int warm_cont;        /* a handed-over unfinished warm: finish gently beside the game (1 thread, nice 19, yields to game) */
    uint64_t stale_fp;    /* warm_cont because the warm warmed another program's recipe (this fp): this device finishes its own */
    int p2_done;          /* atomic: phase 2 hit world/cap and steps down to 1-thread gentle continuation */
    int cut_held;         /* this device holds the pending hand-over (server_warm.c): given back at its stop unless finished */
    int cont_perm;        /* the replay stopped for good (a compiler crash, another build's recipe): the hand-over ends too */
    int cont_fin;         /* the replay ended finished (all made) or for good (set by the last replay thread) */
    char cut_key[64];
    int family;           /* the seed taken was of the same GPU family, not this GPU */
    char seed_name[160];
    double t_dev;         /* the device's start (the phase-2 cap counts from it) */
    double max_s;         /* VKBRIDGE_RECIPE_PHASE2_MAX_S (180) */
    long world_rp;        /* VKBRIDGE_RECIPE_WORLD_RPASSES (a game's preset; 0: the generic rule) */
    int world;            /* the game plays: phase 2 stops (atomic) */
    int world_n;          /* consecutive playing windows (under glock) */
    uint64_t world_g;     /* g_creates at the last window */
    uint64_t stop_avail_mb; /* phase 2: stop under this MemAvailable (1536) */
    long test_win_ms, test_win_rp; /* VKBRIDGE_TEST_RECIPE_WINDOW_MS / _RPASSES (host tests: perf windows stood in for) */
    int test_win_idx;     /* atomic */
    char capw[96];        /* the cap's end text */
    const char *end_why;
    char low_why[128];    /* phase 2's memory stop with its numbers */
    long lowmem_after;    /* VKBRIDGE_TEST_RECIPE_LOWMEM_AFTER (host tests; -1 off) */
    int replay_wanted;    /* set at init, the thread made at vkb_recipe_device_start */
    int comp;             /* VKBRIDGE_RECIPE_COMPUTE=1 (off by default): compute pipelines recorded + replayed, format version 2 */
    int yield;            /* VKBRIDGE_RECIPE_YIELD (1 default): wait while the game compiles; 0: compile beside it (the gate rule only) */
    /* compile bursts (lock held): the current run of the game's creates */
    uint32_t burst_n;     /* VKBRIDGE_RECIPE_BURST (0: off) */
    uint64_t run_n, run_t0;
    int in_burst;
    uint64_t bursts, burst_held;
    struct vkb_recipe *gnext;
} vkb_recipe;

static pthread_mutex_t glock = PTHREAD_MUTEX_INITIALIZER;
static vkb_recipe *all;

/* One writer per file in this process (G720 tablet Overwatch 11-29, session 2026-11-29-120: devices 95 and 104 of one engine
 * fingerprint were alive together; each FILE had its own buffer, so a record split over two writes could land between the
 * other's and the scan at the next open cuts everything after it). The first device on a path records; one that starts
 * while it lives reads the file only (its replay works, it records nothing). Freed at the writer's stop.
 * The writer's role is handed over (take_over) to a read-only device of ANOTHER process (GTA V 12-13: the Rockstar Launcher, its
 * own process with the game's key and fingerprint, made 3 pipelines first and lived the whole session; the game's device was read
 * only while it made ~280 new ones, none recorded) at a game create not in the recipe, when that device has an engine (DXVK or
 * vkd3d-proton: a device with none, Wine's explorer.exe class, never takes it), it has made twice the writer's creates not in the
 * recipe and at least RCP_TAKE_MIN, and its process never handed the role away (no ping-pong). Two devices of one process: never
 * (as before). The first creates before the takeover stay out (a read-only device records no pipeline). */
#define RCP_WRITERS 16
#define RCP_TAKE_MIN 8
#define RCP_PEND_MB 16 /* a read-only device that may take over keeps its objects' records in memory up to this */
#define RCP_HANDED 32
static struct {
    char path[600];
    const vkb_recipe *own;
} writers[RCP_WRITERS];
static int handed[RCP_HANDED], n_handed; /* processes that handed the role away (glock) */
static int pid_handed(int pid) /* glock held */
{
    for (int i = 0; i < n_handed; i++)
        if (handed[i] == pid) return 1;
    return 0;
}
static int claim_path(const char *path, const vkb_recipe *r, uint32_t *holder, int *holder_pid) /* 1: r writes path */
{
    int got = 0, free_i = -1;
    pthread_mutex_lock(&glock);
    for (int i = 0; i < RCP_WRITERS; i++) {
        if (!writers[i].own) {
            if (free_i < 0) free_i = i;
        } else if (!strcmp(writers[i].path, path)) {
            if (holder) *holder = writers[i].own->t->id;
            if (holder_pid) *holder_pid = writers[i].own->t->proc ? writers[i].own->t->proc->pid : 0;
            if (holder_pid && r->t->proc && pid_handed(r->t->proc->pid)) *holder_pid = r->t->proc->pid; /* handed away: as its own */
            pthread_mutex_unlock(&glock);
            return 0;
        }
    }
    if (free_i >= 0) {
        snprintf(writers[free_i].path, sizeof(writers[free_i].path), "%s", path);
        writers[free_i].own = r;
        got = 1;
    }
    pthread_mutex_unlock(&glock);
    return got;
}
static void release_path(const vkb_recipe *r)
{
    pthread_mutex_lock(&glock);
    for (int i = 0; i < RCP_WRITERS; i++)
        if (writers[i].own == r) writers[i].own = NULL, writers[i].path[0] = 0;
    pthread_mutex_unlock(&glock);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static vkb_recipe *R(VkDevice dev)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->recipe && (!dev || t->device == dev)) return t->recipe;
    pthread_mutex_lock(&glock);
    vkb_recipe *r = all;
    while (dev && r && r->t->device != dev) r = r->gnext;
    pthread_mutex_unlock(&glock);
    return r;
}

static int live(vkb_recipe *r) { return r && !__atomic_load_n(&r->dead, __ATOMIC_ACQUIRE); }

/* ------------------------------------------------------------------ lines */
static void game_line(vkb_recipe *r, const char *when) /* lock held */
{
    vkb_rcp_stats st;
    vkb_rcp_get_stats(r->rec, &st);
    char ref[48] = "", bur[160] = "";
    if (r->g_refused) snprintf(ref, sizeof(ref), " (%llu not recordable)", (unsigned long long)r->g_refused);
    char cmp[48] = "";
    if (r->g_comp) snprintf(cmp, sizeof(cmp), " (%llu of them compute)", (unsigned long long)r->g_comp);
    if (r->bursts)
        snprintf(bur, sizeof(bur), "; %llu left out in %llu compile burst%s (VKBRIDGE_RECIPE_BURST=%u)%s", (unsigned long long)r->burst_held,
                 (unsigned long long)r->bursts, r->bursts == 1 ? "" : "s", r->burst_n, r->in_burst ? ", one going on" : "");
    char fam[240] = "";
    if (r->family && r->g_creates)
        snprintf(fam, sizeof(fam), "; family seed %s: %llu of %llu creates in the recipe (%.0f %%)", r->seed_name, (unsigned long long)r->g_in,
                 (unsigned long long)r->g_creates, 100.0 * (double)r->g_in / (double)r->g_creates);
    VKB_INFO("recipe game side: device %u: %llu creates%s, %llu in the recipe (%llu made before the ask), %llu not in it%s; recorded +%llu records "
             "(%llu KB file%s), recording %.1f us per create (max %.0f us)%s%s%s",
             r->t->id, (unsigned long long)r->g_creates, cmp, (unsigned long long)r->g_in, (unsigned long long)r->g_before,
             (unsigned long long)r->g_not, ref, (unsigned long long)(st.written - r->written0), (unsigned long long)(st.bytes >> 10),
             st.full ? ", full" : "", r->rec_n ? r->rec_ns / 1e3 / r->rec_n : 0.0, r->rec_max_ns / 1e3, bur, fam, when);
}

static void replay_line(vkb_recipe *r, const char *tail)
{
    VKB_INFO("recipe replay: device %u: %llu/%llu made, %llu already cached, %llu failed, %llu left out, %llu objects made, %.2f s CPU, "
             "paused %.1f s for the game's compiles, %.1f s for the compile gate%s",
             r->t->id, (unsigned long long)r->r_made, (unsigned long long)r->gfx_total, (unsigned long long)r->r_known,
             (unsigned long long)r->r_failed, (unsigned long long)r->r_missing, (unsigned long long)r->r_objects, r->cpu_s,
             __atomic_load_n(&r->paused_game_us, __ATOMIC_RELAXED) / 1e6, __atomic_load_n(&r->paused_gate_us, __ATOMIC_RELAXED) / 1e6, tail);
}

/* ------------------------------------------------------------------ the done list beside the .vkpc and the .bad list */
/* 1: the file's header is fp's (its ids taken), 0: no file, -1: a file of another fp */
static int ids_read(const char *path, uint64_t fp, u64set *into)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char magic[8];
    uint64_t ffp = 0, id;
    int ok = fread(magic, 1, 8, f) == 8 && !memcmp(magic, RCP_DONE_MAGIC, 8) && fread(&ffp, 8, 1, f) == 1 && ffp == fp;
    if (ok)
        while (fread(&id, 8, 1, f) == 1) set_add(into, id);
    fclose(f);
    return ok ? 1 : -1;
}

static void ids_write(const char *path, uint64_t fp, const u64set *s)
{
    char tmp[640];
    snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    int ok = fwrite(RCP_DONE_MAGIC, 1, 8, f) == 8 && fwrite(&fp, 8, 1, f) == 1;
    for (size_t i = 0; ok && i < s->cap; i++)
        if (s->k[i]) ok = fwrite(&s->k[i], 8, 1, f) == 1;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) unlink(tmp);
}

/* What the warm files waiting for a game's start hold: '<warm base>.<fp>.rcpdone', keyed by exactly those files too. A warm replay's
 * device goes before its file is saved, so its list waits here (one warm at a time) for vkb_recipe_warm_list_write. */
static struct {
    char base[512];
    uint64_t fp, done_fp;
    u64set ids;
} wl_next; /* under glock */

static void wl_path(const char *base, uint64_t fp, char *out, size_t cap)
{
    snprintf(out, cap, "%s.%016llx.rcpdone", base, (unsigned long long)fp);
}

void vkb_recipe_warm_list_write(void)
{
    pthread_mutex_lock(&glock);
    if (wl_next.base[0]) {
        char wp[640];
        wl_path(wl_next.base, wl_next.fp, wp, sizeof(wp));
        uint64_t h = vkb_pcache_warm_all_saved() ? vkb_pcache_warm_files_hash(wl_next.base) : 0;
        if (h && wl_next.ids.n) ids_write(wp, wl_next.done_fp ^ h, &wl_next.ids);
        else unlink(wp);
        set_free(&wl_next.ids);
        wl_next.base[0] = 0;
    }
    pthread_mutex_unlock(&glock);
}

static void bad_add(vkb_recipe *r, uint64_t id)
{
    char bp[640];
    snprintf(bp, sizeof(bp), "%s.bad", r->path);
    pthread_mutex_lock(&r->lock);
    set_add(&r->bad, id);
    ids_write(bp, r->fp, &r->bad);
    pthread_mutex_unlock(&r->lock);
}

/* ------------------------------------------------------------------ recording (the game's threads) */
#define REC_BEGIN_IF(r, cond)                                                                                                              \
    uint64_t rt0_ = now_ns();                                                                                                              \
    pthread_mutex_lock(&(r)->lock);                                                                                                        \
    if ((r)->rec && !(r)->dead && (cond)) {
#define REC_BEGIN(r) REC_BEGIN_IF(r, (r)->writer)
/* the objects a pipeline names: also on a read-only device that may take the recording over (kept in memory: vkb_rcp_set_pending) */
#define REC_OBJ_BEGIN(r) REC_BEGIN_IF(r, (r)->writer || (r)->may_take)
#define REC_END(r)                                                                                                                         \
    }                                                                                                                                      \
    rec_done(r, rt0_);

static void rec_done(vkb_recipe *r, uint64_t t0) /* lock held; unlocks */
{
    if (r->rec) {
        vkb_rcp_stats st;
        vkb_rcp_get_stats(r->rec, &st);
        if (st.full && !r->full_told) {
            r->full_told = 1;
            VKB_WARN("recipe: device %u: %s reached its limit (%llu KB, VKBRIDGE_RECIPE_MAX_MB): nothing more is recorded", r->t->id, r->path,
                     (unsigned long long)(st.bytes >> 10));
        }
        double now = now_s();
        if (now - r->last_flush >= RCP_FLUSH_S && st.written != r->written0) {
            r->last_flush = now;
            vkb_rcp_flush(r->rec); /* a killed game keeps all but the last 2 s */
        }
    }
    uint64_t ns = now_ns() - t0;
    r->rec_ns += ns, r->rec_n++;
    if (ns > r->rec_max_ns) r->rec_max_ns = ns;
    pthread_mutex_unlock(&r->lock);
}

/* The run of the game's creates (lock held; r->rec open). n: pipelines this create makes (0: a shader module - it only ends a run
 * that paused, so the module of the first pipeline after a pause is recorded). Holds the recipe's code and pipelines while a burst
 * goes on. */
static void run_note(vkb_recipe *r, uint32_t n)
{
    if (!r->burst_n) return;
    uint64_t now = now_ns(), last = __atomic_load_n(&r->last_app_ns, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&r->app_inflight, __ATOMIC_ACQUIRE) && (!last || now - last >= RCP_BURST_QUIET_NS)) {
        if (r->in_burst) vkb_rcp_set_hold(r->rec, 0);
        r->run_n = 0, r->in_burst = 0;
    }
    if (!n) return;
    if (!r->run_n) r->run_t0 = now;
    r->run_n += n;
    /* a burst: past burst_n creates in the run, at RCP_BURST_RATE a second or more over the whole run */
    int burst = r->run_n > r->burst_n && r->run_n * 1000000000ull >= (uint64_t)RCP_BURST_RATE * (now - r->run_t0);
    if (burst == r->in_burst) return;
    r->in_burst = burst;
    vkb_rcp_set_hold(r->rec, burst);
    if (burst && r->bursts++ < RCP_BURST_LINES)
        VKB_INFO("recipe: device %u: a compile burst (%llu pipeline creates in %.1f s without a pause): its code and pipelines are not "
                 "recorded until it pauses (the game makes them itself at every start; VKBRIDGE_RECIPE_BURST=%u, 0: record them)",
                 r->t->id, (unsigned long long)r->run_n, (now - r->run_t0) / 1e9, r->burst_n);
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                            VkShaderModule *out)
{
    vkb_recipe *r = R(d);
    VkResult res = r->next.vkCreateShaderModule(d, ci, a, out);
    if (res == VK_SUCCESS && live(r)) {
        REC_OBJ_BEGIN(r)
        run_note(r, 0);
        vkb_rcp_module(r->rec, (uint64_t)(uintptr_t)*out, ci->pCode, ci->codeSize);
        REC_END(r)
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateSampler(VkDevice d, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *out)
{
    vkb_recipe *r = R(d);
    VkResult res = r->next.vkCreateSampler(d, ci, a, out);
    if (res == VK_SUCCESS && live(r)) {
        REC_OBJ_BEGIN(r)
        vkb_rcp_sampler(r->rec, (uint64_t)(uintptr_t)*out, ci);
        REC_END(r)
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateDescriptorSetLayout(VkDevice d, const VkDescriptorSetLayoutCreateInfo *ci,
                                                                   const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
    vkb_recipe *r = R(d);
    VkResult res = r->next.vkCreateDescriptorSetLayout(d, ci, a, out);
    if (res == VK_SUCCESS && live(r)) {
        REC_OBJ_BEGIN(r)
        vkb_rcp_set_layout(r->rec, (uint64_t)(uintptr_t)*out, ci);
        REC_END(r)
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a,
                                                              VkPipelineLayout *out)
{
    vkb_recipe *r = R(d);
    VkResult res = r->next.vkCreatePipelineLayout(d, ci, a, out);
    if (res == VK_SUCCESS && live(r)) {
        REC_OBJ_BEGIN(r)
        vkb_rcp_pipe_layout(r->rec, (uint64_t)(uintptr_t)*out, ci);
        REC_END(r)
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a,
                                                          VkRenderPass *out)
{
    vkb_recipe *r = R(d);
    VkResult res = r->next.vkCreateRenderPass(d, ci, a, out);
    if (res == VK_SUCCESS && live(r)) {
        REC_OBJ_BEGIN(r)
        vkb_rcp_render_pass(r->rec, (uint64_t)(uintptr_t)*out, ci);
        REC_END(r)
    }
    return res;
}

static void forget(vkb_recipe *r, uint64_t h)
{
    if (!h || !live(r)) return;
    pthread_mutex_lock(&r->lock);
    if (r->rec) vkb_rcp_forget(r->rec, h);
    pthread_mutex_unlock(&r->lock);
}

static VKAPI_ATTR void VKAPI_CALL rc_DestroyShaderModule(VkDevice d, VkShaderModule h, const VkAllocationCallbacks *a)
{
    vkb_recipe *r = R(d);
    forget(r, (uint64_t)(uintptr_t)h);
    r->next.vkDestroyShaderModule(d, h, a);
}
static VKAPI_ATTR void VKAPI_CALL rc_DestroySampler(VkDevice d, VkSampler h, const VkAllocationCallbacks *a)
{
    vkb_recipe *r = R(d);
    forget(r, (uint64_t)(uintptr_t)h);
    r->next.vkDestroySampler(d, h, a);
}
static VKAPI_ATTR void VKAPI_CALL rc_DestroyDescriptorSetLayout(VkDevice d, VkDescriptorSetLayout h, const VkAllocationCallbacks *a)
{
    vkb_recipe *r = R(d);
    forget(r, (uint64_t)(uintptr_t)h);
    r->next.vkDestroyDescriptorSetLayout(d, h, a);
}
static VKAPI_ATTR void VKAPI_CALL rc_DestroyPipelineLayout(VkDevice d, VkPipelineLayout h, const VkAllocationCallbacks *a)
{
    vkb_recipe *r = R(d);
    forget(r, (uint64_t)(uintptr_t)h);
    r->next.vkDestroyPipelineLayout(d, h, a);
}
static VKAPI_ATTR void VKAPI_CALL rc_DestroyRenderPass(VkDevice d, VkRenderPass h, const VkAllocationCallbacks *a)
{
    vkb_recipe *r = R(d);
    forget(r, (uint64_t)(uintptr_t)h);
    r->next.vkDestroyRenderPass(d, h, a);
}

/* a pipeline create's record result k (vkb_rcp_gfx / vkb_rcp_comp), lock held */
static void count_create(vkb_recipe *r, int k, uint64_t id, int compute)
{
    r->g_creates++;
    if (compute) r->g_comp++;
    if (k < 0) {
        r->g_refused++, r->g_not++;
        return;
    }
    if (k == 2) r->burst_held++; /* a compile burst's: not written, its id still in the done list below */
    if (vkb_rcp_loaded(r->rec, id)) {
        r->g_in++;
        if (set_has(&r->made_ahead, id)) r->g_before++;
    } else
        r->g_not++;
    set_add(&r->done, id);
}

/* The writer's role to read-only device r (see writers[]): called with no lock held, after a create not in the recipe. One
 * writer at any moment: the old writer's file is closed (its records in it) and read only from then on, under glock and its
 * lock; then r opens the file as writer (the normal open: a torn tail cut), still under glock, and writes the objects it kept. */
static void take_over(vkb_recipe *r)
{
    const int pid = r->t->proc ? r->t->proc->pid : 0;
    uint64_t n_new = __atomic_load_n(&r->ro_new, __ATOMIC_RELAXED), n_old = 0;
    if (n_new < RCP_TAKE_MIN) return;
    pthread_mutex_lock(&glock);
    int slot = -1;
    for (int i = 0; i < RCP_WRITERS && slot < 0; i++)
        if (writers[i].own && !strcmp(writers[i].path, r->path)) slot = i;
    vkb_recipe *old = slot >= 0 ? (vkb_recipe *)writers[slot].own : NULL;
    if (!old || old == r || !pid || !old->t->proc || old->t->proc->pid == pid || pid_handed(pid)) {
        /* nobody writes it (the writer stopped), the writer is of this process, or this process handed it away: never, while r lives */
        if (old != r) __atomic_store_n(&r->may_take, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&glock);
        return;
    }
    pthread_mutex_lock(&old->lock);
    n_old = old->g_not + __atomic_load_n(&old->ro_new, __ATOMIC_RELAXED);
    if (n_new < 2 * n_old) {
        pthread_mutex_unlock(&old->lock);
        pthread_mutex_unlock(&glock);
        return;
    }
    if (old->rec) vkb_rcp_to_ro(old->rec);
    __atomic_store_n(&old->writer, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&old->may_take, 0, __ATOMIC_RELEASE);
    const int old_pid = old->t->proc->pid;
    const unsigned old_id = old->t->id;
    char old_comm[32];
    snprintf(old_comm, sizeof(old_comm), "%s", old->t->proc->comm);
    pthread_mutex_unlock(&old->lock);
    if (!pid_handed(old_pid) && n_handed < RCP_HANDED) handed[n_handed++] = old_pid;
    writers[slot].own = r;
    char why[300] = "the device stops";
    pthread_mutex_lock(&r->lock);
    vkb_rcp *w = NULL;
    if (r->rec && !r->dead && r->test_open_fail)
        snprintf(why, sizeof(why), "open %s: failed (VKBRIDGE_TEST_RECIPE_TAKEOVER_OPEN_FAIL)", r->path);
    else if (r->rec && !r->dead)
        w = vkb_rcp_open(r->path, r->fp, why, sizeof(why));
    size_t kept = 0;
    if (w) {
        if (r->max_bytes) vkb_rcp_set_max(w, r->max_bytes);
        kept = vkb_rcp_adopt(w, r->rec);
        vkb_rcp_close(r->rec);
        r->rec = w;
        r->written0 = 0;
        r->last_flush = now_s();
        __atomic_store_n(&r->writer, 1, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&r->may_take, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&r->lock);
    /* the open failed: the old writer records again (its file opened as writer again, its handles kept), still under glock so it
     * cannot be freed meanwhile; if it stops or its open fails too, nobody records the file for the rest of the session */
    int back = 0;
    char why2[300] = "it stops";
    if (!w) {
        pthread_mutex_lock(&old->lock);
        vkb_rcp *wo = old->rec && !old->dead ? vkb_rcp_open(old->path, old->fp, why2, sizeof(why2)) : NULL;
        if (wo) {
            if (old->max_bytes) vkb_rcp_set_max(wo, old->max_bytes);
            vkb_rcp_adopt(wo, old->rec);
            vkb_rcp_close(old->rec);
            old->rec = wo;
            old->written0 = 0;
            old->last_flush = now_s();
            __atomic_store_n(&old->writer, 1, __ATOMIC_RELEASE);
            back = 1;
        }
        pthread_mutex_unlock(&old->lock);
        if (back) {
            writers[slot].own = old;
            for (int i = 0; i < n_handed; i++) /* it did not hand the role away after all */
                if (handed[i] == old_pid) handed[i] = handed[--n_handed];
        } else
            writers[slot].own = NULL, writers[slot].path[0] = 0;
    }
    pthread_mutex_unlock(&glock);
    const char *base = strrchr(r->path, '/');
    base = base ? base + 1 : r->path;
    if (w)
        VKB_INFO("recipe: device %u (%s) takes the recording of %s from device %u (%s): %llu new creates vs %llu (%zu kept records written)",
                 r->t->id, r->t->proc->comm, base, old_id, old_comm, (unsigned long long)n_new, (unsigned long long)n_old, kept);
    else if (back)
        VKB_WARN("recipe: device %u: taking the recording of %s from device %u failed (%s): device %u records it again", r->t->id, base,
                 old_id, why, old_id);
    else
        VKB_WARN("recipe: device %u: taking the recording of %s from device %u failed (%s), and device %u could not take it back (%s): "
                 "nobody records it now", r->t->id, base, old_id, why, old_id, why2);
}

/* a read-only device's pipeline creates (graphics: comp 0, ci a VkGraphicsPipelineCreateInfo array; compute: comp 1) */
static void ro_creates(vkb_recipe *r, const void *ci, uint32_t n, int comp)
{
    int any = 0;
    pthread_mutex_lock(&r->lock);
    if (r->rec && !r->dead && !r->writer)
        for (uint32_t i = 0; i < n; i++) {
            int k = comp ? vkb_rcp_comp(r->rec, (const VkComputePipelineCreateInfo *)ci + i, NULL)
                         : vkb_rcp_gfx(r->rec, (const VkGraphicsPipelineCreateInfo *)ci + i, NULL);
            if (k < 0) __atomic_add_fetch(&r->ro_new, 1, __ATOMIC_RELAXED), any = 1;
        }
    pthread_mutex_unlock(&r->lock);
    if (any) take_over(r);
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                                                 const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                                 VkPipeline *out)
{
    vkb_recipe *r = R(d);
    if (live(r)) {
        if (__atomic_load_n(&r->may_take, __ATOMIC_ACQUIRE)) ro_creates(r, ci, n, 0); /* before it is recorded: the new writer records it */
        /* recorded before the driver call: the replay sees at once that the game asked for it (it never makes it then) */
        REC_BEGIN(r)
        run_note(r, n);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t id = 0;
            int k = vkb_rcp_gfx(r->rec, &ci[i], &id);
            count_create(r, k, id, 0);
        }
        double now = now_s();
        if (now - r->last_game_line >= RCP_LOG_PERIOD_S) {
            r->last_game_line = now;
            game_line(r, " so far");
        }
        REC_END(r)
    }
    __atomic_add_fetch(&r->app_inflight, 1, __ATOMIC_ACQ_REL);
    VkResult res = r->next.vkCreateGraphicsPipelines(d, cache, n, ci, a, out);
    __atomic_store_n(&r->last_app_ns, now_ns(), __ATOMIC_RELEASE);
    __atomic_sub_fetch(&r->app_inflight, 1, __ATOMIC_ACQ_REL);
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateComputePipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                                                const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                                VkPipeline *out)
{
    vkb_recipe *r = R(d); /* recorded as the graphics ones with VKBRIDGE_RECIPE_COMPUTE=1 (12-09: Lies of P's gameplay compiles were
                           * mostly compute); off: not recorded, seen only as the game compiling (as before) */
    if (r->comp && live(r)) {
        if (__atomic_load_n(&r->may_take, __ATOMIC_ACQUIRE)) ro_creates(r, ci, n, 1);
        REC_BEGIN(r)
        run_note(r, n);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t id = 0;
            int k = vkb_rcp_comp(r->rec, &ci[i], &id);
            count_create(r, k, id, 1);
        }
        double now = now_s();
        if (now - r->last_game_line >= RCP_LOG_PERIOD_S) {
            r->last_game_line = now;
            game_line(r, " so far");
        }
        REC_END(r)
    }
    __atomic_add_fetch(&r->app_inflight, 1, __ATOMIC_ACQ_REL);
    VkResult res = r->next.vkCreateComputePipelines(d, cache, n, ci, a, out);
    __atomic_store_n(&r->last_app_ns, now_ns(), __ATOMIC_RELEASE);
    __atomic_sub_fetch(&r->app_inflight, 1, __ATOMIC_ACQ_REL);
    return res;
}

/* ------------------------------------------------------------------ the replay thread */
static int mem_low(vkb_recipe *r)
{
    if (r->lowmem_after >= 0 && (long)r->r_made >= r->lowmem_after) return 1;
    uint64_t avail = vkb_memavail_kb(), total = vkb_memtotal_mb() << 10;
    if (r->stop_avail_mb) { /* phase 2 stops under its own line only (a tenth of RAM), not the server's eighth-of-RAM rule */
        if (avail && avail < (r->stop_avail_mb << 10)) {
            snprintf(r->low_why, sizeof(r->low_why), "memory low (phase 2: MemAvailable %llu MB, under %llu)", (unsigned long long)(avail >> 10),
                     (unsigned long long)r->stop_avail_mb);
            return 1;
        }
        return 0;
    }
    if (vkb_mem_low()) return 1;
    return avail && total && avail < total / 8;
}

static int stopping(vkb_recipe *r) { return __atomic_load_n(&r->stop, __ATOMIC_ACQUIRE); }

/* 1 make it, 0 skip it, -1 stop */
static int rp_want(void *u, uint64_t id)
{
    vkb_recipe *r = u;
    if (stopping(r)) return -1;
    if (r->phase2 && __atomic_load_n(&r->p2_done, __ATOMIC_ACQUIRE)) return -1;
    if (r->warm && vkb_warm_stopping()) {
        r->end_why = vkb_warm_handing_over() ? "the game started: handed over" : vkb_warm_app_stop() ? "the app stopped it" : "a game started";
        return -1;
    }
    if (mem_low(r)) {
        r->end_why = r->stop_avail_mb && r->low_why[0] ? r->low_why : "memory low";
        __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
        return -1;
    }
    const char *nw = vkb_pcache_warmable(r->t);
    if (nw) {
        r->end_why = nw;
        __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
        return -1;
    }
    if (r->phase2) {
        double tn = now_s();
        int wi = r->test_win_ms > 0 ? (int)((tn - r->t_dev) * 1e3 / (double)r->test_win_ms) : 0;
        if (wi > 0 && r->t->proc && __atomic_exchange_n(&r->test_win_idx, wi, __ATOMIC_ACQ_REL) != wi) /* host tests: a perf window */
            vkb_recipe_perf_window(r->t->proc->pid, 60, (uint64_t)(60 * r->test_win_rp), r->test_win_ms / 1e3);
        if (__atomic_load_n(&r->world, __ATOMIC_ACQUIRE)) {
            r->end_why = r->world_rp > 0 ? "the game plays: 2 perf windows at the preset's render passes per frame (VKBRIDGE_RECIPE_WORLD_RPASSES)"
                                         : "the game plays: 2 perf windows with frames and its compiles under 5/s";
            if (r->warm_cont) __atomic_store_n(&r->p2_done, 1, __ATOMIC_RELEASE);
            return -1;
        }
        if (r->max_s > 0 && tn - r->t_dev >= r->max_s) {
            snprintf(r->capw, sizeof(r->capw), "the %.0f s cap after the game's device (VKBRIDGE_RECIPE_PHASE2_MAX_S)", r->max_s);
            r->end_why = r->capw;
            if (r->warm_cont) __atomic_store_n(&r->p2_done, 1, __ATOMIC_RELEASE);
            return -1;
        }
    }
    pthread_mutex_lock(&r->lock);
    int done = set_has(&r->done, id), bad = set_has(&r->bad, id), made_here = set_has(&r->made_ahead, id);
    uint64_t c = r->g_creates, in = r->g_in;
    pthread_mutex_unlock(&r->lock);
    if (c >= RCP_ADAPT_MIN && in * 100 < c * RCP_ADAPT_PCT) {
        r->end_why = "the game's pipelines are not in this recipe (under 10 % of its first 200): another build or other content";
        __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
        r->cont_perm = 1;
        return -1;
    }
    if (bad) {
        __atomic_add_fetch(&r->r_bad, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (done) {
        if (!made_here) __atomic_add_fetch(&r->r_known, 1, __ATOMIC_RELAXED);
        return 0;
    }
    double now = now_s();
    if (now - r->last_replay_line >= RCP_LOG_PERIOD_S) {
        r->last_replay_line = now;
        replay_line(r, " so far");
    }
    return 1;
}

static uint64_t rp_make(void *u, int kind, uint64_t id, const void *ci, const uint32_t *code, size_t size)
{
    vkb_recipe *r = u;
    VkDevice d = r->t->device;
    if (stopping(r)) return VKB_RCP_STOP;
    if (kind == VKB_RCP_COMP && !r->next.vkCreateComputePipelines) return 0;
    if (kind == VKB_RCP_GFX || kind == VKB_RCP_COMP) {
        const VkGraphicsPipelineCreateInfo *g = ci;
        const VkComputePipelineCreateInfo *cc = ci;
        if ((kind == VKB_RCP_COMP ? vkb_pcache_known_comp(r->t, cc) : vkb_pcache_known(r->t, g)) == 1) { /* in the cache already (from an earlier session): nothing to compile */
            __atomic_add_fetch(&r->r_known, 1, __ATOMIC_RELAXED);
            pthread_mutex_lock(&r->lock);
            set_add(&r->done, id);
            if (r->wl_base[0]) set_add(&r->in_game, id);
            pthread_mutex_unlock(&r->lock);
            return 1;
        }
        int took;
        for (;;) {
            if (stopping(r)) return VKB_RCP_STOP;
            if (mem_low(r)) {
                r->end_why = "memory low";
                __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
                return VKB_RCP_STOP;
            }
            pthread_mutex_lock(&r->lock);
            int asked = set_has(&r->done, id); /* the game asked for it meanwhile: its own create compiles it */
            pthread_mutex_unlock(&r->lock);
            if (asked) {
                __atomic_add_fetch(&r->r_known, 1, __ATOMIC_RELAXED);
                return 1;
            }
            uint64_t last = __atomic_load_n(&r->last_app_ns, __ATOMIC_ACQUIRE);
            if (r->yield && (__atomic_load_n(&r->app_inflight, __ATOMIC_ACQUIRE) > 0 || (last && now_ns() - last < RCP_APP_QUIET_NS))) {
                usleep(RCP_PAUSE_US);
                __atomic_add_fetch(&r->paused_game_us, RCP_PAUSE_US, __ATOMIC_RELAXED);
                continue;
            }
            if ((took = vkb_compile_gate_try_bg()) >= 0) break;
            usleep(RCP_PAUSE_US);
            __atomic_add_fetch(&r->paused_gate_us, RCP_PAUSE_US, __ATOMIC_RELAXED);
        }
        if (r->make_delay_ms > 0) usleep((useconds_t)r->make_delay_ms * 1000);
        VkPipeline p = VK_NULL_HANDLE;
        vkb_bg_crashed = 0;
        VkResult res = kind == VKB_RCP_COMP ? r->next.vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, cc, NULL, &p)
                                            : r->next.vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, g, NULL, &p);
        vkb_compile_gate_leave(took);
        if (vkb_bg_crashed) {
            if (p) r->next.vkDestroyPipeline(d, p, NULL);
            bad_add(r, id);
            __atomic_add_fetch(&r->r_failed, 1, __ATOMIC_RELAXED);
            r->end_why = "its compile crashed the driver (contained; the entry goes in the .bad list, the replay stops for good here)";
            __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
            r->cont_perm = 1;
            VKB_WARN("recipe replay: device %u: entry %016llx crashed the compiler (contained, not counted against the game's device): "
                     "listed in %s.bad, replay stopped",
                     r->t->id, (unsigned long long)id, r->path);
            return VKB_RCP_STOP;
        }
        if (res != VK_SUCCESS || !p) {
            __atomic_add_fetch(&r->r_failed, 1, __ATOMIC_RELAXED);
            return 0;
        }
        r->next.vkDestroyPipeline(d, p, NULL);
        __atomic_add_fetch(&r->r_made, 1, __ATOMIC_RELAXED);
        pthread_mutex_lock(&r->lock);
        set_add(&r->done, id);
        set_add(&r->made_ahead, id);
        pthread_mutex_unlock(&r->lock);
        return 1;
    }
    uint64_t h = 0;
    VkResult res = VK_ERROR_INITIALIZATION_FAILED;
    switch (kind) {
    case VKB_RCP_CODE: {
        VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
        VkShaderModule m = VK_NULL_HANDLE;
        res = r->next.vkCreateShaderModule(d, &mci, NULL, &m);
        h = (uint64_t)(uintptr_t)m;
        break;
    }
    case VKB_RCP_SAMPLER: {
        VkSampler s = VK_NULL_HANDLE;
        res = r->next.vkCreateSampler(d, ci, NULL, &s);
        h = (uint64_t)(uintptr_t)s;
        break;
    }
    case VKB_RCP_SETL: {
        VkDescriptorSetLayout s = VK_NULL_HANDLE;
        res = r->next.vkCreateDescriptorSetLayout(d, ci, NULL, &s);
        h = (uint64_t)(uintptr_t)s;
        break;
    }
    case VKB_RCP_PIPEL: {
        VkPipelineLayout s = VK_NULL_HANDLE;
        res = r->next.vkCreatePipelineLayout(d, ci, NULL, &s);
        h = (uint64_t)(uintptr_t)s;
        break;
    }
    case VKB_RCP_RP: {
        VkRenderPass s = VK_NULL_HANDLE;
        res = r->next.vkCreateRenderPass(d, ci, NULL, &s);
        h = (uint64_t)(uintptr_t)s;
        break;
    }
    default:
        break;
    }
    if (res != VK_SUCCESS) return 0;
    if (h) __atomic_add_fetch(&r->r_objects, 1, __ATOMIC_RELAXED);
    return h;
}

static void rp_drop(void *u, int kind, uint64_t h)
{
    vkb_recipe *r = u;
    VkDevice d = r->t->device;
    switch (kind) {
    case VKB_RCP_CODE: r->next.vkDestroyShaderModule(d, (VkShaderModule)(uintptr_t)h, NULL); break;
    case VKB_RCP_SAMPLER: r->next.vkDestroySampler(d, (VkSampler)(uintptr_t)h, NULL); break;
    case VKB_RCP_SETL: r->next.vkDestroyDescriptorSetLayout(d, (VkDescriptorSetLayout)(uintptr_t)h, NULL); break;
    case VKB_RCP_PIPEL: r->next.vkDestroyPipelineLayout(d, (VkPipelineLayout)(uintptr_t)h, NULL); break;
    case VKB_RCP_RP: r->next.vkDestroyRenderPass(d, (VkRenderPass)(uintptr_t)h, NULL); break;
    default: break;
    }
}

typedef struct rp_thr {
    vkb_recipe *r;
    unsigned part;
} rp_thr;

static void *replay_main(void *arg)
{
    rp_thr *th = arg;
    vkb_recipe *r = th->r;
    unsigned part = th->part;
    free(th);
    vkb_cores_plain_thread(); /* never a fast core of the game's */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), r->nice_v);
    prctl(PR_SET_NAME, "vkb-recipe", 0, 0, 0);
    vkb_srv_set_current_table(r->t); /* the layers beneath find their device by it */
    vkb_srv_set_current_proc(r->t->proc);
    vkb_srv_current_cmd = "vkCreateGraphicsPipelines (recipe, ahead in the background)";
    vkb_bg_compile = 1;
    vkb_rcp_replay_ops ops = {rp_make, rp_drop, rp_want, RCP_KEEP_OBJECTS, part, (unsigned)r->nthr};
    vkb_rcp_replay_stats st;
    long made = r->rbuf ? vkb_rcp_replay_buf(r->rbuf, r->rlen, &ops, r, &st) : vkb_rcp_replay2(r->path, r->fp, &ops, r, &st);
    if (made < 0) memset(&st, 0, sizeof(st));
    struct timespec cpu;
    double my_cpu = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) == 0 ? cpu.tv_sec + cpu.tv_nsec / 1e9 : 0;
    pthread_mutex_lock(&r->lock);
    r->cpu_s += my_cpu;
    r->r_missing += st.missing;
    pthread_mutex_unlock(&r->lock);
    if (made < 0 || (st.stopped && !__atomic_load_n(&r->p2_done, __ATOMIC_ACQUIRE)))
        __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE); /* one thread stopped: all stop */
    vkb_bg_compile = 0;
    if (__atomic_sub_fetch(&r->thr_live, 1, __ATOMIC_ACQ_REL) > 0) return NULL; /* the last thread says the end */
    if (r->warm_cont && __atomic_load_n(&r->p2_done, __ATOMIC_ACQUIRE) && !stopping(r) && made >= 0) {
        /* Phase 2 ended on game-play/cap after a mid-warm hand-over: finish the remaining pipelines gently in 1 thread
         * at nice 19 yielding to the game's own compiles so the handed-over warm is never thrown away. */
        VKB_INFO("recipe replay: device %u: %llu/%llu made so far: phase 2 ended (%s), continuing gently in 1 thread "
                 "(nice 19, waits while the game compiles) to finish the handed-over warm",
                 r->t->id, (unsigned long long)__atomic_load_n(&r->r_made, __ATOMIC_RELAXED),
                 (unsigned long long)r->gfx_total, r->end_why ? r->end_why : "cap");
        pthread_mutex_lock(&glock);
        r->phase2 = 0;
        pthread_mutex_unlock(&glock);
        r->yield = 1;
        r->nice_v = 19;
        r->stop_avail_mb = 0;
        r->end_why = NULL;
        __atomic_store_n(&r->r_known, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&r->p2_done, 0, __ATOMIC_RELEASE);
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
        vkb_bg_compile = 1;
        vkb_rcp_replay_ops ops1 = {rp_make, rp_drop, rp_want, RCP_KEEP_OBJECTS, 0, 1};
        vkb_rcp_replay_stats st2;
        double cpu0 = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) == 0 ? cpu.tv_sec + cpu.tv_nsec / 1e9 : 0;
        made = r->rbuf ? vkb_rcp_replay_buf(r->rbuf, r->rlen, &ops1, r, &st2)
                       : vkb_rcp_replay2(r->path, r->fp, &ops1, r, &st2);
        if (made < 0) memset(&st2, 0, sizeof(st2));
        st = st2;
        double cpu1 = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) == 0 ? cpu.tv_sec + cpu.tv_nsec / 1e9 : 0;
        pthread_mutex_lock(&r->lock);
        if (cpu1 > cpu0) r->cpu_s += cpu1 - cpu0;
        r->r_missing += st2.missing;
        pthread_mutex_unlock(&r->lock);
        vkb_bg_compile = 0;
    }
    r->cont_fin = made < 0 || r->cont_perm || (!st.stopped && !r->end_why); /* all made, or a stop for good */
    char tail[300];
    if (made < 0) snprintf(tail, sizeof(tail), ": stopped (the file changed fingerprint)");
    else if (st.stopped || r->end_why) snprintf(tail, sizeof(tail), ": stopped (%s)", r->end_why ? r->end_why : "the device goes");
    else snprintf(tail, sizeof(tail), ": done%s", st.cut ? " (the file got shorter under the replay: what was past the cut left out)" : "");
    replay_line(r, tail);
    if (r->done_path[0]) {
        pthread_mutex_lock(&r->lock);
        ids_write(r->done_path, r->done_fp, &r->done);
        pthread_mutex_unlock(&r->lock);
    }
    __atomic_store_n(&r->finished, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* the device id of key's game when one is alive (the warm fp's program when <dir>/<key>.warm.fp says one), else 0 */
unsigned vkb_recipe_key_live(const char *dir, const char *key)
{
    unsigned id = 0;
    pthread_mutex_lock(&glock);
    for (vkb_recipe *r = all; r && !id; r = r->gnext)
        if (!r->warm && live(r) && r->t->proc && !strcmp(r->t->proc->pkey, key) && vkb_warm_fp_ok(dir, key, r->fp, NULL)) id = r->t->id;
    pthread_mutex_unlock(&glock);
    return id;
}

/* a perf window of process pid (server_perf.c, every window): phase 2 stops when the game plays. Generic rule: 2 windows
 * in a row with frames and the game's own pipeline creates under 5/s in the window (playing, not loading); a game's preset
 * VKBRIDGE_RECIPE_WORLD_RPASSES=N instead: 2 windows of >= N render passes per frame (ER's world: ~200, its menus and loads under 150). */
void vkb_recipe_perf_window(int pid, uint64_t frames, uint64_t rpasses, double secs)
{
    if (pid <= 0 || secs <= 0) return;
    pthread_mutex_lock(&glock);
    for (vkb_recipe *r = all; r; r = r->gnext) {
        if (!r->phase2 || !r->t->proc || r->t->proc->pid != pid || __atomic_load_n(&r->finished, __ATOMIC_ACQUIRE)) continue;
        uint64_t g = __atomic_load_n(&r->g_creates, __ATOMIC_RELAXED);
        double rate = (double)(g - r->world_g) / secs;
        r->world_g = g;
        int playing = r->world_rp > 0 ? frames > 0 && rpasses >= (uint64_t)r->world_rp * frames : frames > 0 && rate < 5.0;
        r->world_n = playing ? r->world_n + 1 : 0;
        if (r->world_n >= 2 && !__atomic_exchange_n(&r->world, 1, __ATOMIC_ACQ_REL))
            VKB_INFO("recipe replay: device %u: the game plays (window: %llu frames, %.1f render passes per frame, %.1f creates/s): phase 2 stops",
                     r->t->id, (unsigned long long)frames, frames ? (double)rpasses / (double)frames : 0.0, rate);
    }
    pthread_mutex_unlock(&glock);
}

static int in_done(void *u, uint64_t id)
{
    vkb_recipe *r = u;
    return set_has(&r->done, id) || set_has(&r->bad, id);
}

/* ------------------------------------------------------------------ install / stop / destroy */
static void key_name(char *out, size_t cap, const char *s)
{
    size_t o = 0;
    for (; *s && o + 1 < cap; s++) {
        char c = *s;
        out[o++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ? c : '_';
    }
    out[o] = 0;
}

/* ------------------------------------------------------------------ the GPU and translator build a recipe is for (12-01)
 * A recipe holds the create infos one translator build made on one GPU (Overwatch, a Mali-G925 tablet, 12-01: the 0.5.7
 * seed, recorded on a G720 tablet with Proton 11-11.10's own DXVK 3.1.1, matched 0 of 346 creates under DD-dxvk 3.2-nightly:
 * the G925 tablet's 483 new pipelines used 632 new shader modules and none of the seed's 3923 = other SPIR-V for every shader; its
 * replay of 2879 pipelines the game never asks for only cost CPU and memory until 'memory low' stopped it).
 *  - The translator build: DXVK and vkd3d-proton name the same engine version across builds (3.1.1 and the 3.2 nightlies:
 *    one fp), so the client hashes the DLLs the prefix gives the game (client/conn.c translator_ids; tools/recipe_xlid.py)
 *    and the fp takes that hash in. Not known (0: not Wine, an older client): the fp is the engine's alone, as before.
 *  - The GPU: in the file name, by the vendor-device the pipeline cache's files use (server_pcache.c):
 *    <key>-<fp>-<vendor>-<device>.vkrcp. The device id is the product + revision as the driver says it (Mali: G720 MC12
 *    0xc8700000, G720 MC7/MC8 0xc8700010, G925 MC11 and MC12 0xd8300010): the core count is not in it, the driver line is.
 *    The driver version is not: a driver update changes the compiles (the .vkpc starts over), not the create infos.
 *
 * A file named the way builds before 12-01 named it (<key>-<engine fp>.vkrcp: no GPU, no translator build) is used only when
 * it is known to fit: the 0.5.7 seed the app copied in (RecipeSeeds.kt; known by its last record where it lies in the seed,
 * the device's own records may follow it) on its GPU with its translator build; any other old file only while the
 * translator build is not known (the rule before 12-01: it was recorded on this device). Taken = renamed to this file's
 * name; otherwise left as it is (not opened, never written) and this GPU and build record a file of their own. */
typedef struct rcp_seed_sig {
    const char *gpu;
    uint64_t xl;     /* the translator build it was recorded with (0: any - host tests only) */
    long long off;
    uint8_t hdr[24]; /* the record header at off: kind, length, id, check */
} rcp_seed_sig;
static const rcp_seed_sig rcp_seeds[] = {
    /* steam2357570-7aeae9450388d28a.vkrcp (Overwatch, G720 tablet hero sweep 11-30, 8091 records, 139381656 bytes), DXVK = the
     * Proton 11-11.10's own (aarch64-windows d3d11.dll sha256 07d337f1..., dxgi.dll e97b7584...: recipe_xlid.py) */
    {"13b5-c8700000", 0x3dbe9a86f1837571ull, 139380192ll,
     {0x06, 0x00, 0x00, 0x00, 0x9c, 0x05, 0x00, 0x00, 0x93, 0xd5, 0xa4, 0x8f, 0xcf, 0xa8, 0xf4, 0x3a, 0xed, 0x29, 0x68, 0x9d, 0x03, 0x81, 0xbb, 0x32}},
};

static int hexbytes(const char *s, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return 0;
        out[i] = (uint8_t)v;
    }
    return 1;
}

/* the seed an old-named file is (by its signature), or NULL: a recording of this device */
static int legacy_seed(const char *path, rcp_seed_sig *out, char *gbuf, size_t gcap)
{
    rcp_seed_sig test;
    const rcp_seed_sig *sigs = rcp_seeds;
    size_t n = sizeof(rcp_seeds) / sizeof(rcp_seeds[0]);
    const char *e = vkb_srv_env("VKBRIDGE_TEST_RECIPE_SEED"); /* <gpu>:<translator hex>:<offset>:<48 hex> (host tests) */
    if (e && *e) {
        const char *c1 = strchr(e, ':'), *c2 = c1 ? strchr(c1 + 1, ':') : NULL, *c3 = c2 ? strchr(c2 + 1, ':') : NULL;
        if (!c3 || (size_t)(c1 - e) >= gcap || strlen(c3 + 1) < 48 || !hexbytes(c3 + 1, test.hdr, 24)) return 0;
        snprintf(gbuf, gcap, "%.*s", (int)(c1 - e), e);
        test.gpu = gbuf;
        test.xl = strtoull(c1 + 1, NULL, 16);
        test.off = atoll(c2 + 1);
        sigs = &test, n = 1;
    }
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    int found = 0;
    for (size_t i = 0; i < n && !found; i++) {
        uint8_t h[24];
        if (fseeko(f, (off_t)sigs[i].off, SEEK_SET) == 0 && fread(h, 1, 24, f) == 24 && !memcmp(h, sigs[i].hdr, 24)) *out = sigs[i], found = 1;
    }
    fclose(f);
    return found;
}

static void gpu_tag(vkb_srv_table *t, char *out, size_t cap)
{
    const char *e = vkb_srv_env("VKBRIDGE_TEST_RECIPE_GPU"); /* host tests: another GPU's vendor-device */
    if (e && *e) {
        snprintf(out, cap, "%s", e);
        return;
    }
    VkPhysicalDeviceProperties p;
    memset(&p, 0, sizeof(p));
    if (t->real.vkGetPhysicalDeviceProperties && t->physical) t->real.vkGetPhysicalDeviceProperties(t->physical, &p);
    snprintf(out, cap, "%04x-%04x", p.vendorID, p.deviceID);
}

/* a file of magic + u64 fp (the recipe, its .bad and .rcpdone lists) moved to another fp: from -> to, the header's fp set */
static int move_fp(const char *from, const char *to, const char *magic, uint64_t fp)
{
    FILE *f = fopen(from, "r+b");
    if (!f) return -1;
    char m[8];
    int ok = fread(m, 1, 8, f) == 8 && !memcmp(m, magic, 8) && fseeko(f, 8, SEEK_SET) == 0 && fwrite(&fp, 8, 1, f) == 1;
    ok = !fclose(f) && ok;
    return ok && !rename(from, to) ? 0 : -1;
}

/* W1: a SEED the app ships for a true first run: '<dir>/seeds/<key>-x<dxvk>.<vkd3d>-<vendor>-<device>.vkrcp' (+ '.vkrcp.dev'),
 * recorded on our own device with that GPU and translator build. Named by the translator ids themselves, so a translator update can
 * never turn a seed off without a line. path (this GPU's and build's file) missing: a seed of this GPU and build is taken (renamed
 * to path, its fp set, its .dev beside it); any other seed of the game is named on a line with the build it was made for and left
 * as it is. A warm replay (ro != NULL) only reads the seed in place: its path goes in ro. */
/* the fp in a recipe file's header (0: not a recipe) */
static uint64_t file_fp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char m[8];
    uint64_t fp = 0;
    if (fread(m, 1, 8, f) != 8 || memcmp(m, "VKBRCP01", 8) || fread(&fp, 8, 1, f) != 1) fp = 0;
    fclose(f);
    return fp;
}

/* the same GPU family = the same vendor and product (the device id's upper 16 bits: G720 c870xxxx), another revision or
 * core config. 1 the same GPU, 2 its family, 0 neither. */
static int gpu_match(const char *g, const char *gpu)
{
    if (!strcmp(g, gpu)) return 1;
    unsigned v1, d1, v2, d2;
    if (sscanf(g, "%x-%x", &v1, &d1) == 2 && sscanf(gpu, "%x-%x", &v2, &d2) == 2 && v1 == v2 && (d1 >> 16) == (d2 >> 16) && (d1 >> 16)) return 2;
    return 0;
}

/* the engine a device's SPIR-V comes from, by its OWN instance's engine name (never the tag or comm): 1 DXVK, 2 vkd3d-proton,
 * 0 none known (Wine's explorer.exe class, a native program) */
static int dev_engine(const vkb_srv_table *t)
{
    const vkb_srv_table *ein = t->is_device && t->parent ? t->parent : t;
    return ein->vkd3d ? 2 : ein->dxvk ? 1 : 0;
}

/* returns 1 a seed of this GPU taken (or found, ro), 2 one of its family, 0 none; the seed's name (no extension) in sname */
static int seed_take(vkb_srv_table *t, const char *dir, const char *key, const char *gpu, const char *path, uint64_t fp, char *ro, size_t rocap,
                     char *note, size_t cap, char *sname, size_t scap)
{
    char sd[600];
    snprintf(sd, sizeof(sd), "%s/seeds", dir);
    unsigned long long pxd = t->proc ? t->proc->xl_dxvk : 0, pxv = t->proc ? t->proc->xl_vkd3d : 0;
    /* the half of the translator id this device's SPIR-V comes from, by its OWN instance's engine name (never the tag or comm):
     * a DXVK device = d3d11/dxgi (a vkd3d update leaves its seed good), a vkd3d device = d3d12/d3d12core (its dxgi is DXVK's but
     * makes no pipeline); a device with no known engine keeps needing both halves */
    const int eng = dev_engine(t);
#define XL_OK(xd, xv) (eng == 1 ? (xd) == pxd : eng == 2 ? (xv) == pxv : ((xd) == pxd && (xv) == pxv))
    size_t kl = strlen(key);
    int got = 0;
    /* TEST switch ('do seeds only work on their own GPU?'): VKBRIDGE_RECIPE_SEED_ANY=1 takes a seed of ANY GPU in
     * a third pass, so a device of another family reads the hit share ('family seed ...: N of M creates in the recipe') */
    const char *any_e = vkb_srv_env("VKBRIDGE_RECIPE_SEED_ANY");
    const int last = any_e && !strcmp(any_e, "1") ? 3 : 2;
    for (int pass = 1; pass <= last && !got; pass++) { /* this GPU's seed first, then one of its family (then any: test) */
        DIR *d = opendir(sd);
        if (!d) return 0;
        for (struct dirent *de; (de = readdir(d));) {
            const char *nm = de->d_name;
            size_t len = strlen(nm);
            if (len < kl + 2 + 33 + 6 || strncmp(nm, key, kl) || strncmp(nm + kl, "-x", 2) || strcmp(nm + len - 6, ".vkrcp")) continue;
            unsigned long long xd, xv;
            char g[64];
            if (sscanf(nm + kl + 2, "%16llx.%16llx-%63s", &xd, &xv, g) != 3) continue;
            size_t gl = strlen(g);
            if (gl > 6 && !strcmp(g + gl - 6, ".vkrcp")) g[gl - 6] = 0;
            char from[700];
            snprintf(from, sizeof(from), "%s/%s", sd, nm);
            int gm = gpu_match(g, gpu);
            if (!gm && last == 3) gm = 3;
            if (got && gm && XL_OK(xd, xv)) continue; /* one taken already */
            if (gm != pass || !XL_OK(xd, xv)) {
                if (!ro && pass == last && (!gm || !XL_OK(xd, xv))) /* said once, in the last pass */
                    VKB_INFO("recipe: device %u: seed %s skipped: built for translator x%016llx.%016llx%s%s, this game runs x%016llx.%016llx%s%s", t->id, nm,
                             xd, xv, !gm ? " on GPU " : "", !gm ? g : "", pxd, pxv, !gm ? " on GPU " : "", !gm ? gpu : "");
                continue;
            }
            uint64_t sfp = file_fp(from);
            /* a seed recorded with compute records (VKBRIDGE_RECIPE_COMPUTE=1, format 2) or without is the same program: its fp differs
             * only in the format byte (12-17: SH2's 28 compute pipelines need a compute seed, and players run with compute off) */
            if (sfp != fp && sfp != (fp ^ RCP_FMTX)) { /* ER on a G720: another program of the game under its tag (Wine's explorer.exe makes a device) */
                if (gm == pass) /* said once, at its own pass */
                    VKB_INFO("recipe: device %u: seed %s not for this device: recorded under fp %016llx, this device's fp %016llx (another program "
                             "or engine of the game; left as it is)", t->id, nm, (unsigned long long)sfp, (unsigned long long)fp);
                continue;
            }
            if (gm == 3)
                VKB_INFO("recipe: device %u: seed %s taken from ANOTHER GPU (VKBRIDGE_RECIPE_SEED_ANY=1, a test: made on %s, this GPU %s)", t->id, nm, g, gpu);
            if (gm == 2) {
                unsigned v, dd;
                sscanf(g, "%x-%x", &v, &dd);
                VKB_INFO("recipe: device %u: seed %s taken by GPU family (vendor %04x, product %04x: made on %s, this GPU %s)", t->id, nm, v, dd >> 16, g, gpu);
            }
            if (ro) {
                snprintf(ro, rocap, "%s", from);
                snprintf(sname, scap, "%.*s", (int)(len - 6), nm);
                got = gm;
                continue;
            }
            pthread_mutex_lock(&glock);
            int ok = access(path, F_OK) && !move_fp(from, path, "VKBRCP01", fp);
            if (ok) {
                char df[720], dt[640];
                snprintf(df, sizeof(df), "%s.dev", from);
                snprintf(dt, sizeof(dt), "%s.dev", path);
                if (!access(df, F_OK) && rename(df, dt)) VKB_WARN("recipe: device %u: seed %s.dev not moved: %s", t->id, nm, strerror(errno));
            }
            pthread_mutex_unlock(&glock);
            if (ok) {
                snprintf(note, cap, "; taken from the seed %.*s%s%s", (int)(len - 6), nm,
                         eng == 1 ? " (translator: the DXVK half)" : eng == 2 ? " (translator: the vkd3d half)" : "",
                         gm == 3 ? " (another GPU: VKBRIDGE_RECIPE_SEED_ANY)" : gm == 2 ? " (GPU family)" : "");
                snprintf(sname, scap, "%.*s", (int)(len - 6), nm);
                got = gm;
            }
        }
        closedir(d);
    }
    return got;
#undef XL_OK
}

/* path (this GPU's and build's file) missing and the old-named one there: take it when it fits (note says what happened).
 * Taken: renamed with its fp set to this one's (fp), its .bad list with it (*took = 1: the caller moves the done list). */
static void adopt_legacy(const char *legacy, const char *path, const char *gpu, uint64_t xl, uint64_t fp, int *took, char *note, size_t cap)
{
    char gbuf[64];
    rcp_seed_sig sig;
    pthread_mutex_lock(&glock); /* one device at a time decides (a second one then finds path) */
    if (!access(legacy, F_OK)) {
        const char *base = strrchr(legacy, '/') ? strrchr(legacy, '/') + 1 : legacy;
        int seed = legacy_seed(legacy, &sig, gbuf, sizeof(gbuf));
        const char *why = NULL;
        if (seed && strcmp(sig.gpu, gpu)) why = "a seed recorded on another GPU";
        else if (seed && xl && sig.xl && sig.xl != xl) why = "a seed recorded with another translator build";
        else if (!seed && xl) why = "recorded before the translator build was known";
        if (why) {
            if (seed) snprintf(note, cap, "; %.200s (%s, %s %016llx) not used, left as it is", base, why, sig.gpu, (unsigned long long)sig.xl);
            else snprintf(note, cap, "; %.200s (%s) not used, left as it is", base, why);
        } else if (!access(path, F_OK)) {
            /* both: this file is already the one (taken before, or recorded) */
        } else if (!move_fp(legacy, path, "VKBRCP01", fp)) {
            char b1[640], b2[640];
            snprintf(b1, sizeof(b1), "%s.bad", legacy);
            snprintf(b2, sizeof(b2), "%s.bad", path);
            if (!access(b1, F_OK)) move_fp(b1, b2, RCP_DONE_MAGIC, fp);
            *took = 1;
            snprintf(note, cap, "; taken from %.200s (%s)", base, seed ? "the seed of this GPU and translator build" : "this device's own recording");
        } else {
            snprintf(note, cap, "; %.200s not taken (rename: %s)", base, strerror(errno));
        }
    }
    pthread_mutex_unlock(&glock);
}

#define HOOK(f, fn)                     \
    do {                                \
        if (t->dt.f) t->dt.f = (fn);    \
    } while (0)

/* The default-recorded files (a '.vkrcp.auto' mark beside each) over cap bytes together: the least recently started ones removed
 * (file, mark, .bad), never keep (the current game's). The removed names go into note. */
static void auto_evict(const char *dir, const char *keep, uint64_t cap, char *note, size_t ncap)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct ent {
        char path[600];
        time_t t;
        uint64_t size;
    } *v = NULL;
    size_t n = 0, alloc = 0;
    uint64_t total = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        size_t l = strlen(de->d_name);
        if (l <= 11 || strcmp(de->d_name + l - 11, ".vkrcp.auto")) continue;
        char mk[600], fp[600];
        if (snprintf(mk, sizeof(mk), "%s/%s", dir, de->d_name) >= (int)sizeof(mk)) continue;
        snprintf(fp, sizeof(fp), "%.*s", (int)(strlen(mk) - 5), mk);
        struct stat sm, sf;
        if (stat(mk, &sm) || stat(fp, &sf)) continue;
        total += (uint64_t)sf.st_size;
        if (!strcmp(fp, keep)) continue;
        if (n == alloc) {
            size_t na = alloc ? alloc * 2 : 16;
            struct ent *nv = realloc(v, na * sizeof(*v));
            if (!nv) break;
            v = nv, alloc = na;
        }
        snprintf(v[n].path, sizeof(v[n].path), "%s", fp);
        v[n].t = sm.st_mtime, v[n].size = (uint64_t)sf.st_size;
        n++;
    }
    closedir(d);
    size_t o = 0;
    while (total > cap) {
        size_t best = n;
        for (size_t i = 0; i < n; i++)
            if (v[i].path[0] && (best == n || v[i].t < v[best].t)) best = i;
        if (best == n) break;
        char side[640];
        unlink(v[best].path);
        snprintf(side, sizeof(side), "%s.auto", v[best].path);
        unlink(side);
        snprintf(side, sizeof(side), "%s.bad", v[best].path);
        unlink(side);
        total -= v[best].size < total ? v[best].size : total;
        const char *b = strrchr(v[best].path, '/');
        if (o < ncap) o += (size_t)snprintf(note + o, ncap - o, "%s%s", o ? ", " : "", b ? b + 1 : v[best].path);
        v[best].path[0] = 0;
    }
    free(v);
}

/* W2 S2 part 1 (12-11): the game's device create info beside its recipe ('<recipe>.dev'), so a warm replay with no game can make the
 * same device (the same rewrites run, the driver's cache entries match). Encoded with the wire's own generated encoder (common/gen): it
 * knows every struct's pointer members and the pNext chain. Taken as the client SENT it (server_instance.c encodes it right after the
 * decode, before the server changes it for the driver), so a warm replay goes through the same server path; the line says what decoded back. Written at the device's end, and only when this device made at least
 * as many pipelines as the one that wrote the file: a launcher's or an overlay's small device never replaces the game's. */
#define RCP_DEV_MAGIC1 "VKBRDEV1" /* part 1 (never shipped): the device's create info only */
#define RCP_DEV_MAGIC "VKBRDEV2"  /* + the instance's create info and the translator ids (part 2: the warm replay makes both again) */
static uint32_t chain_len(const void *p)
{
    uint32_t n = 0;
    for (const VkBaseInStructure *b = p; b && n < 256; b = b->pNext) n++;
    return n;
}
static void dev_keep(vkb_recipe *r, const void *wire, size_t len)
{
    if (!(r->dev_enc = malloc(len))) return;
    memcpy(r->dev_enc, wire, len);
    r->dev_len = len;
    vkb_arena a = {0};
    vkb_dec d;
    VkDeviceCreateInfo back;
    memset(&back, 0, sizeof(back));
    vkb_dec_init(&d, r->dev_enc, r->dev_len, &a, NULL, 0);
    vkb_dec_VkDeviceCreateInfo(&d, &back);
    uint32_t out = d.err ? 0 : chain_len(back.pNext);
    VKB_INFO("recipe: device %u: device create info kept for a warm replay (%zu bytes, as the client sent it: %u extension(s), %u pNext "
             "struct(s)%s)", r->t->id, r->dev_len, d.err ? 0 : back.enabledExtensionCount, out, d.err ? "; it did not decode: not usable" : "");
    vkb_arena_free(&a);
    const vkb_srv_table *in = r->t->parent;
    if (in && in->inst_wire && in->inst_wire_len && (r->inst_enc = malloc(in->inst_wire_len))) {
        memcpy(r->inst_enc, in->inst_wire, in->inst_wire_len);
        r->inst_len = in->inst_wire_len;
    }
}
static void dev_write(vkb_recipe *r)
{
    if (!r->dev_enc || !r->path[0]) return;
    char path[640], tmp[700];
    snprintf(path, sizeof(path), "%s.dev", r->path);
    FILE *f = fopen(path, "rb");
    if (f) {
        char magic[8];
        uint64_t had = 0;
        int ok = fread(magic, 1, 8, f) == 8 && (!memcmp(magic, RCP_DEV_MAGIC, 8) || !memcmp(magic, RCP_DEV_MAGIC1, 8)) && fread(&had, 8, 1, f) == 1;
        fclose(f);
        if (ok && had > r->g_creates) { /* a device of this game that made more pipelines wrote it */
            if (r->g_creates) utimensat(AT_FDCWD, path, NULL, 0); /* this program played last: the warm replay takes the newest (server_warm.c) */
            return;
        }
    }
    snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid());
    f = fopen(tmp, "wb");
    if (!f) return;
    uint64_t n = r->g_creates;
    uint32_t len = (uint32_t)r->dev_len, ilen = (uint32_t)r->inst_len;
    uint64_t xd = r->t->proc ? r->t->proc->xl_dxvk : 0, xv = r->t->proc ? r->t->proc->xl_vkd3d : 0;
    int ok = fwrite(RCP_DEV_MAGIC, 1, 8, f) == 8 && fwrite(&n, 8, 1, f) == 1 && fwrite(&len, 4, 1, f) == 1 && fwrite(r->dev_enc, 1, r->dev_len, f) == r->dev_len &&
             fwrite(&ilen, 4, 1, f) == 1 && (!ilen || fwrite(r->inst_enc, 1, r->inst_len, f) == r->inst_len) && fwrite(&xd, 8, 1, f) == 1 &&
             fwrite(&xv, 8, 1, f) == 1;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) unlink(tmp);
}

/* a device's recipe fingerprint (its instance's engine, the format, its translator build): one program of a game = one fp.
 * The pipeline cache (server_pcache.c) asks it at its open, before this layer's init, for the warm file's owner (vkb_warm_fp_ok). */
uint64_t vkb_recipe_dev_fp(vkb_srv_table *t)
{
    const char *cm = vkb_srv_env("VKBRIDGE_RECIPE_COMPUTE");
    const uint32_t fmt = cm && !strcmp(cm, "1") ? RCP_FMT_V2 : RCP_FMT_V1;
    uint64_t efp = (t->parent ? t->parent->engine_fp : 0) ^ ((uint64_t)fmt << 56);
    uint64_t xl = !t->parent || !t->proc ? 0 : t->parent->dxvk ? t->proc->xl_dxvk : t->parent->vkd3d ? t->proc->xl_vkd3d : 0;
    return xl ? efp ^ (xl * 0x9E3779B97F4A7C15ull) : efp;
}

void vkb_recipe_device_init(vkb_srv_table *t, const void *dev_wire, size_t dev_len)
{
    const char *e = vkb_srv_env("VKBRIDGE_RECIPE");
    const int dflt = !(e && *e); /* unset: record only by default (12-10); =0 none */
    int mode = dflt ? 2 : atoi(e);
    if (mode != 1 && mode != 2) return;
    const char *dir = vkb_pcache_dir();
    if (!dir || !t->proc || !t->proc->pkey[0]) return;
    /* a game's key only (not Steam's pre-caching); the server's own warm replay (<game>.warm, W2 S2) reads the game's recipe */
    const size_t warm_len = vkb_pkey_warm_game_len(t->proc->pkey);
    if (vkb_pkey_warm_len(t->proc->pkey) && !warm_len) return;
    if (warm_len) {
        if (!vkb_pcache_warm_game(t)) {
            VKB_WARN("recipe: device %u: a warm replay with no warm pipeline cache; no replay", t->id);
            return;
        }
        mode = 1;
    }
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateGraphicsPipelines || !dt->vkDestroyPipeline || !dt->vkCreateShaderModule || !dt->vkDestroyShaderModule ||
        !dt->vkCreateSampler || !dt->vkDestroySampler || !dt->vkCreateDescriptorSetLayout || !dt->vkDestroyDescriptorSetLayout ||
        !dt->vkCreatePipelineLayout || !dt->vkDestroyPipelineLayout || !dt->vkCreateRenderPass || !dt->vkDestroyRenderPass) {
        VKB_WARN("recipe: device %u lacks an entry point the layer wraps; no recipe", t->id);
        return;
    }
    vkb_recipe *r = calloc(1, sizeof(*r));
    if (!r) return;
    r->t = t;
    r->next = t->dt;
    r->mode = mode;
    r->warm = warm_len > 0;
    const char *tof = vkb_srv_env("VKBRIDGE_TEST_RECIPE_TAKEOVER_OPEN_FAIL");
    r->test_open_fail = tof && !strcmp(tof, "1");
    const char *md = vkb_srv_env("VKBRIDGE_TEST_RECIPE_MAKE_DELAY_MS");
    r->make_delay_ms = md && *md ? atol(md) : 0;
    r->lowmem_after = -1;
    const char *lm = vkb_srv_env("VKBRIDGE_TEST_RECIPE_LOWMEM_AFTER");
    if (lm && *lm) r->lowmem_after = atol(lm);
    const char *y = vkb_srv_env("VKBRIDGE_RECIPE_YIELD");
    r->yield = !(y && !strcmp(y, "0")) && !r->warm; /* a warm replay has no game to wait for */
    const char *bn = vkb_srv_env("VKBRIDGE_RECIPE_BURST");
    r->burst_n = bn && *bn ? (uint32_t)strtoul(bn, NULL, 10) : RCP_BURST_DEFAULT;
    const char *cm = vkb_srv_env("VKBRIDGE_RECIPE_COMPUTE");
    r->comp = cm && !strcmp(cm, "1");
    const uint32_t fmt = r->comp ? RCP_FMT_V2 : RCP_FMT_V1; /* off: the version-1 name and fingerprint, as before */
    pthread_mutex_init(&r->lock, NULL);
    char key[64], gkey[48];
    snprintf(gkey, sizeof(gkey), "%.*s", warm_len ? (int)warm_len : (int)sizeof(gkey) - 1, t->proc->pkey);
    key_name(key, sizeof(key), gkey);
    uint64_t efp = (t->parent ? t->parent->engine_fp : 0) ^ ((uint64_t)fmt << 56);
    /* the translator build (12-01): the client's hash of the DLLs of this instance's engine */
    uint64_t xl = !t->parent ? 0 : t->parent->dxvk ? t->proc->xl_dxvk : t->parent->vkd3d ? t->proc->xl_vkd3d : 0;
    r->fp = xl ? efp ^ (xl * 0x9E3779B97F4A7C15ull) : efp;
    r->dev_fp = r->fp;
    char gpu[64], legacy[600], gnote[400] = "";
    gpu_tag(t, gpu, sizeof(gpu));
    if (r->warm) vkb_warm_note_fp(dir, key, r->fp); /* only the device of this fp gets the hand-over and the warm file */
    snprintf(r->path, sizeof(r->path), "%s/%s-%016llx-%s.vkrcp", dir, key, (unsigned long long)r->fp, gpu); /* per GPU (12-01) */
    /* format version 1 (before compute records, 12-09): the same records but for the kind it lacks, under the fp of version 1
     * (another name, so a version-1 build never opens a file with compute records, which its scan would cut). This build takes
     * a version-1 file over at its first start (renamed, its fp set; its .bad list and done list with it). */
    const uint64_t v1x = (uint64_t)(fmt ^ RCP_FMT_V1) << 56; /* fp(version 1) = fp ^ v1x, efp the same; 0 with compute off (no takeover) */
    char path1[600];
    int took = 0, took1 = 0;
    snprintf(path1, sizeof(path1), "%s/%s-%016llx-%s.vkrcp", dir, key, (unsigned long long)(r->fp ^ v1x), gpu);
    pthread_mutex_lock(&glock);
    if (!r->warm && access(r->path, F_OK) && !access(path1, F_OK) && !move_fp(path1, r->path, "VKBRCP01", r->fp)) {
        char b1[640], b2[640];
        snprintf(b1, sizeof(b1), "%s.bad", path1);
        snprintf(b2, sizeof(b2), "%s.bad", r->path);
        if (!access(b1, F_OK)) move_fp(b1, b2, RCP_DONE_MAGIC, r->fp);
        took1 = 1;
        snprintf(gnote, sizeof(gnote), "; taken over from the version-1 file (no compute records yet)");
    }
    pthread_mutex_unlock(&glock);
    /* the name before 12-01 (no GPU, no translator build): written by version-1 builds (the shipped seed); a version-2 name too */
    uint64_t lefp = efp ^ v1x;
    snprintf(legacy, sizeof(legacy), "%s/%s-%016llx.vkrcp", dir, key, (unsigned long long)lefp);
    if (access(legacy, F_OK)) {
        lefp = efp;
        snprintf(legacy, sizeof(legacy), "%s/%s-%016llx.vkrcp", dir, key, (unsigned long long)efp);
    }
    if (!took1 && !r->warm) adopt_legacy(legacy, r->path, gpu, xl, r->fp, &took, gnote, sizeof(gnote));
    if (access(r->path, F_OK)) { /* no recipe of this GPU and build: a shipped seed */
        char ro[700] = "";
        int sk = seed_take(t, dir, key, gpu, r->path, r->fp, r->warm ? ro : NULL, sizeof(ro), gnote, sizeof(gnote), r->seed_name, sizeof(r->seed_name));
        if (r->warm && ro[0]) {
            snprintf(r->path, sizeof(r->path), "%s", ro), snprintf(gnote, sizeof(gnote), "; read from the seed in place");
            /* a seed recorded with compute records on (or off) is read under its own fp: the in-place read checks the header's fp
             * (the warm note above already carries this device's fp for the hand-over) */
            const uint64_t sf = file_fp(ro);
            if (sf == (r->fp ^ RCP_FMTX)) r->fp = sf;
        }
        if (sk) r->family = sk >= 2, r->phase2 = !r->warm; /* W4: a seed taken at this start replays in the game's own device */
    }
    char evicted[300] = "";
    uint64_t rcp_free = 0; /* free storage of the cache dir (MB), for the default limits */
    long total_mb = 0;
    if (dflt && !r->warm) {
        const char *tm = vkb_srv_env("VKBRIDGE_RECIPE_TOTAL_MB");
        rcp_free = rcp_free_mb(dir);
        total_mb = tm && *tm ? atol(tm) : default_total_mb(rcp_free);
        if (total_mb > 0) {
            pthread_mutex_lock(&glock);
            auto_evict(dir, r->path, (uint64_t)total_mb << 20, evicted, sizeof(evicted));
            pthread_mutex_unlock(&glock);
        }
    }
    char why[300] = "";
    uint32_t holder = 0;
    int holder_pid = 0;
    r->writer = !r->warm && claim_path(r->path, r, &holder, &holder_pid); /* a warm replay never writes the game's recipe */
    r->rec = r->writer ? vkb_rcp_open(r->path, r->fp, why, sizeof(why)) : vkb_rcp_open_ro(r->path, r->fp, why, sizeof(why));
    /* read only beside another process's writer, with an engine: it may take the recording over (take_over) */
    if (r->rec && !r->writer && !r->warm && holder_pid && holder_pid != t->proc->pid && dev_engine(t)) {
        vkb_rcp_set_pending(r->rec, (size_t)RCP_PEND_MB << 20);
        r->may_take = 1;
    }
    if (!r->rec) {
        if (r->writer) release_path(r);
        VKB_WARN("recipe: device %u: %s; no recipe", t->id, why);
        pthread_mutex_destroy(&r->lock);
        free(r);
        return;
    }
    if (dflt && r->writer && !r->warm) { /* the mark, touched at each start: the least recently started marked file goes first */
        char mk[640];
        snprintf(mk, sizeof(mk), "%s.auto", r->path);
        int fd = open(mk, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) {
            futimens(fd, NULL);
            close(fd);
        }
    }
    if (evicted[0]) VKB_INFO("recipe: device %u: over VKBRIDGE_RECIPE_TOTAL_MB, removed %s", t->id, evicted);
    const char *mx = vkb_srv_env("VKBRIDGE_RECIPE_MAX_MB");
    const uint64_t free_mb = rcp_free;
    long max_mb = mx && *mx ? atol(mx) : dflt ? default_game_mb(free_mb) : RCP_MAX_MB_DEFAULT;
    if (max_mb > 0) vkb_rcp_set_max(r->rec, r->max_bytes = (uint64_t)max_mb << 20);
    if (r->writer && !r->warm) {
        if (mx && *mx) VKB_INFO("recipe: device %u: recording limit %ld MB (VKBRIDGE_RECIPE_MAX_MB)", t->id, max_mb);
        else if (dflt)
            VKB_INFO("recipe: device %u: recording limit %ld MB, all default-recorded games' %ld MB (%llu MB free storage)", t->id, max_mb,
                     total_mb, (unsigned long long)free_mb);
    }
    vkb_rcp_stats st;
    vkb_rcp_get_stats(r->rec, &st);
    r->written0 = st.written;
    r->gfx_total = st.records[VKB_RCP_GFX] + st.records[VKB_RCP_COMP]; /* pipelines: graphics + compute */
    uint64_t recs = 0;
    for (int k = 1; k < VKB_RCP_KINDS; k++) recs += st.records[k];
    char bp[640];
    snprintf(bp, sizeof(bp), "%s.bad", r->path);
    ids_read(bp, r->fp, &r->bad);
    const char *vkpc = vkb_pcache_file(t);
    if (vkpc) snprintf(r->done_path, sizeof(r->done_path), "%s.%016llx.rcpdone", vkpc, (unsigned long long)r->fp); /* per fp too */
    if (vkpc && (took || took1) && access(r->done_path, F_OK)) { /* the taken file's done list (a warm start stays warm) */
        uint64_t ofp = took1 ? r->fp ^ v1x : lefp;
        char od[640];
        snprintf(od, sizeof(od), "%s.%016llx.rcpdone", vkpc, (unsigned long long)ofp);
        if (ofp != r->fp && !access(od, F_OK)) move_fp(od, r->done_path, RCP_DONE_MAGIC, r->fp);
    }
    /* the done list counts only where the cache started from its file (an empty start: a new driver, a removed or set-aside file) */
    r->done_fp = r->fp ^ rcp_build_hash();
    int done_other = 0;
    const char *wb = r->warm ? vkb_pcache_warm_base(t) : NULL;
    const uint64_t wkey = r->dev_fp ^ rcp_build_hash();
    uint64_t took_warm = 0;
    char wp[640], wf[600];
    if (wb) { /* a warm replay: what the game's own cache file holds (the game's done list), and what an earlier warm's files, still
               * waiting for the game's start, hold, is not made again */
        snprintf(r->wl_base, sizeof(r->wl_base), "%s", wb);
        if (vkb_pcache_warm_game_file(r->wl_base, wf, sizeof(wf) - 30)) {
            snprintf(wp, sizeof(wp), "%s.%016llx.rcpdone", wf, (unsigned long long)r->dev_fp);
            ids_read(wp, wkey, &r->in_game);
            for (size_t i = 0; i < r->in_game.cap; i++)
                if (r->in_game.k[i]) set_add(&r->done, r->in_game.k[i]);
        }
        wl_path(r->wl_base, r->dev_fp, wp, sizeof(wp));
        uint64_t h = vkb_pcache_warm_files_hash(r->wl_base);
        if (h) ids_read(wp, wkey ^ h, &r->done);
    } else if (!r->warm && r->done_path[0]) { /* the warm files this start took in: their pipelines are in the game's cache from now on,
               * though its key list cannot name them. Written at once: the files go at the next save, and a killed server writes no end */
        uint64_t h = vkb_pcache_took_warm(t, wf, sizeof(wf) - 30);
        took_warm = h;
        if (h) {
            wl_path(wf, r->dev_fp, wp, sizeof(wp));
            if (ids_read(wp, wkey ^ h, &r->done) == 1) ids_write(r->done_path, r->done_fp, &r->done);
        }
    }
    if (r->done_path[0] && !vkb_pcache_started_empty(t)) {
        done_other = ids_read(r->done_path, r->done_fp, &r->done) < 0; /* a list there, written by another build */
    }
    const int warm_cut = !r->warm && r->writer ? vkb_warm_take_cut(key, r->dev_fp, t->id) : 0;
    const uint64_t done_cnt = !r->warm && r->gfx_total
        ? vkb_rcp_count(r->rec, VKB_RCP_GFX, in_done, r) + vkb_rcp_count(r->rec, VKB_RCP_COMP, in_done, r) : 0;
    if (!r->warm && r->writer && dflt && (warm_cut || (took_warm && done_cnt < r->gfx_total)))
        r->warm_cont = 1;
    /* a stale warm (RE3 / Clair Obscur on a G720 and ASTRONEER on a G720 after a component pin change): the warm took the newest
     * '.dev', the old build's program, and warm.fp names it; the game's own program (another translator build) found its warm file
     * 'left for its own program' and its recipe 'replay off'. This device finishes its own recipe the same gentle way. Only a device
     * with a translator build and pipelines to make: never Wine's explorer.exe class (translator 0) or RE3's empty vkd3d probe. */
    uint64_t wfp = 0;
    if (!r->warm && r->writer && dflt && !r->warm_cont && xl && r->gfx_total && done_cnt < r->gfx_total &&
        !vkb_warm_fp_ok(dir, key, r->dev_fp, &wfp) && wfp && wfp != (r->dev_fp ^ RCP_FMTX))
        r->warm_cont = 1, r->stale_fp = wfp;
    /* the hand-over stays pending until a device of this fp finished it (RE4: device 48 took it and went 1 s later, the game's
     * device 52 then had 'replay off'): this device holds it, its stop gives it back unless finished */
    if (r->warm_cont) {
        snprintf(r->cut_key, sizeof(r->cut_key), "%s", key);
        r->cut_held = 1;
        if (!warm_cut) vkb_warm_cut_hold(key, r->dev_fp, t->id);
    } else if (warm_cut)
        vkb_warm_cut_end(key, r->dev_fp, t->id, 1); /* taken but not continued (VKBRIDGE_RECIPE set by hand): over */
    const char *nw = vkb_pcache_warmable(t);
    char rep[320];
    int replay = 0;
    /* threads and niceness. Warm (no game): VKBRIDGE_WARM_THREADS (4), nice 10, 1 thread under 1.5 GB MemAvailable.
     * Phase 2 (a seed taken at this start): 2 threads (VKBRIDGE_RECIPE_PHASE2_THREADS), nice 10, beside the game's compiles (the gate
     * still gives the game's compiles every slot first), until the game plays or VKBRIDGE_RECIPE_PHASE2_MAX_S (180) after its device.
     * Else as before: 1 thread, nice 19. */
    uint64_t avail_mb = vkb_memavail_kb() >> 10;
    char thr[120];
    r->nthr = 1, r->nice_v = 19;
    /* ER on a G720: phase 2 beside the load = launch->world +30 %: phase 2 off by default under
     * 10 GB of RAM (an "8 GB" device; a "12 GB" one shows 11-11.7), VKBRIDGE_RECIPE_PHASE2=1/0 (a game's preset too) decides */
    int p2_off = 0;
    if (r->phase2) {
        const char *p2 = vkb_srv_env("VKBRIDGE_RECIPE_PHASE2");
        uint64_t tot = vkb_memtotal_mb();
        p2_off = p2 && *p2 ? !strcmp(p2, "0") : tot && tot < 10240;
        if (p2_off && mode == 1 && !dflt) r->phase2 = 0, p2_off = 0; /* VKBRIDGE_RECIPE=1: the plain replay, as before (1 thread, nice 19) */
        else if (p2_off && r->warm_cont) r->phase2 = 0, p2_off = 0;  /* phase 2 stays off under 10 GB, but a handed-over warm finishes gently (1 thread, nice 19, yields) */
    }
    const int launch = r->warm && vkb_warm_launch(); /* the launch tap's request: the game's own start comes first */
    /* ER on a 12 GB G720 (phase 2 stopped at 5,445/9,593 with 1.3 GB free of 12 GB): phase 2's own memory line = a tenth
     * of RAM, at least 1024 MB (VKBRIDGE_RECIPE_PHASE2_LOW_MB per game) */
    const char *p2l = vkb_srv_env("VKBRIDGE_RECIPE_PHASE2_LOW_MB");
    const int p2_low_set = p2l && *p2l && atoll(p2l) > 0;
    uint64_t p2_low = p2_low_set ? (uint64_t)atoll(p2l) : vkb_memtotal_mb() / 10;
    if (!p2_low_set && p2_low < 1024) p2_low = 1024;
    if (r->warm || (r->phase2 && !p2_off)) {
        const char *wt = vkb_srv_env(launch ? "VKBRIDGE_WARM_LAUNCH_THREADS" : r->warm ? "VKBRIDGE_WARM_THREADS" : "VKBRIDGE_RECIPE_PHASE2_THREADS");
        int n = wt && *wt ? atoi(wt) : r->warm ? (launch ? 2 : 4) : 2;
        if (n < 1) n = 1;
        if (n > RCP_THR_MAX) n = RCP_THR_MAX;
        r->nice_v = launch ? 19 : 10;
        if (avail_mb && avail_mb < RCP_W4_LOW_MB && n > 1) {
            snprintf(thr, sizeof(thr), "1 thread (MemAvailable %llu MB, under %d)", (unsigned long long)avail_mb, RCP_W4_LOW_MB);
            n = 1;
        } else
            snprintf(thr, sizeof(thr), "%d thread%s%s", n, n == 1 ? "" : "s", launch ? " (the launch tap)" : "");
        r->nthr = n;
    }
    if (r->phase2) {
        r->yield = 0;
        r->stop_avail_mb = p2_low;
        const char *ms = vkb_srv_env("VKBRIDGE_RECIPE_PHASE2_MAX_S");
        r->max_s = ms && *ms ? atof(ms) : 180;
        const char *wr = vkb_srv_env("VKBRIDGE_RECIPE_WORLD_RPASSES");
        r->world_rp = wr && *wr ? atol(wr) : 0;
        const char *tw = vkb_srv_env("VKBRIDGE_TEST_RECIPE_WINDOW_MS");
        r->test_win_ms = tw && *tw ? atol(tw) : 0;
        const char *tr = vkb_srv_env("VKBRIDGE_TEST_RECIPE_WINDOW_RPASSES");
        r->test_win_rp = tr && *tr ? atol(tr) : 0;
    }
    if (r->warm && !r->gfx_total) snprintf(rep, sizeof(rep), "off (no pipelines in it yet)");
    else if (r->warm)
        snprintf(rep, sizeof(rep), "on (the server's own warm replay with no game: %s, nice %d, background gate; %zu listed bad)", thr, r->nice_v, r->bad.n),
            replay = 1;
    else if (r->phase2 && !r->gfx_total) snprintf(rep, sizeof(rep), "off (phase 2: no pipelines in the seed)");
    else if (r->phase2 && p2_off)
        snprintf(rep, sizeof(rep), "off (phase 2 off%s: the game's own load comes first; VKBRIDGE_RECIPE_PHASE2=1 turns it on)",
                 vkb_srv_env("VKBRIDGE_RECIPE_PHASE2") && *vkb_srv_env("VKBRIDGE_RECIPE_PHASE2") ? " (VKBRIDGE_RECIPE_PHASE2=0)" : " under 10 GB of RAM");
    else if (r->phase2 && avail_mb && avail_mb < p2_low)
        snprintf(rep, sizeof(rep), "off (phase 2: MemAvailable %llu MB, under %llu%s)", (unsigned long long)avail_mb, (unsigned long long)p2_low,
                 p2_low_set ? " (VKBRIDGE_RECIPE_PHASE2_LOW_MB)" : " (a tenth of RAM)");
    else if (r->phase2 && nw) snprintf(rep, sizeof(rep), "off (%s)", nw);
    else if (r->phase2 && vkb_rcp_count(r->rec, VKB_RCP_GFX, in_done, r) + vkb_rcp_count(r->rec, VKB_RCP_COMP, in_done, r) == r->gfx_total)
        snprintf(rep, sizeof(rep), "off (phase 2: all %llu already in the cache)", (unsigned long long)r->gfx_total);
    else if (r->phase2)
        snprintf(rep, sizeof(rep), "on (phase 2: a seed taken this start: %s, nice 10, beside the game's compiles, until the game plays%s or %.0f s; %zu listed bad)",
                 thr, r->world_rp > 0 ? " (preset: render passes per frame)" : "", r->max_s, r->bad.n),
            replay = 1;
    else if (r->warm_cont) {
        if (!r->gfx_total) snprintf(rep, sizeof(rep), "off (no pipelines in it yet)");
        else if (done_cnt == r->gfx_total) snprintf(rep, sizeof(rep), "off (all %llu already in the cache)", (unsigned long long)r->gfx_total);
        else if (nw) snprintf(rep, sizeof(rep), "off (%s)", nw);
        else if (mem_low(r) && r->lowmem_after < 0) snprintf(rep, sizeof(rep), "off (memory low)");
        else
        {
            char what[96];
            if (r->stale_fp)
                snprintf(what, sizeof(what), "the warm was another build's (fp %016llx): finishing this program's own recipe",
                         (unsigned long long)r->stale_fp);
            else
                snprintf(what, sizeof(what), "finishing handed-over warm");
            snprintf(rep, sizeof(rep), "on (%s beside the game: 1 thread, nice 19, background gate, %s; %llu of %llu already done, %zu listed bad)",
                     what, r->yield ? "waits while the game compiles" : "beside the game's compiles (VKBRIDGE_RECIPE_YIELD=0)",
                     (unsigned long long)done_cnt, (unsigned long long)r->gfx_total, r->bad.n),
                replay = 1;
        }
    } else if (mode == 2 && dflt) snprintf(rep, sizeof(rep), "off (record only by default; VKBRIDGE_RECIPE=0: no recipe)");
    else if (mode == 2) snprintf(rep, sizeof(rep), "off (VKBRIDGE_RECIPE=2: record only)");
    else if (!r->gfx_total) snprintf(rep, sizeof(rep), "off (no pipelines in it yet)");
    else if (vkb_rcp_count(r->rec, VKB_RCP_GFX, in_done, r) + vkb_rcp_count(r->rec, VKB_RCP_COMP, in_done, r) == r->gfx_total)
        snprintf(rep, sizeof(rep), "off (all %llu already in the cache)", (unsigned long long)r->gfx_total); /* a warm start: no thread, no read */
    else if (nw) snprintf(rep, sizeof(rep), "off (%s)", nw);
    else if (mem_low(r) && r->lowmem_after < 0) snprintf(rep, sizeof(rep), "off (memory low)");
    else
        snprintf(rep, sizeof(rep), "on (1 thread, nice 19, background gate, %s; %zu already done, %zu listed bad)",
                 r->yield ? "waits while the game compiles" : "beside the game's compiles (VKBRIDGE_RECIPE_YIELD=0)", r->done.n, r->bad.n),
            replay = 1;
    if (done_other) { /* W2 S1 */
        size_t l = strlen(rep);
        snprintf(rep + l, sizeof(rep) - l, "; done list from another bridge build: dropped (each entry checked against the cache)");
    }
    char torn[64] = "";
    if (st.dropped_bytes) snprintf(torn, sizeof(torn), ", a torn tail of %llu bytes cut", (unsigned long long)st.dropped_bytes);
    char ro[80] = "";
    if (r->warm) snprintf(ro, sizeof(ro), ", read only (a warm replay)");
    else if (!r->writer) snprintf(ro, sizeof(ro), ", read only (device %u records this file)", holder);
    VKB_INFO("recipe: device %u: %s: %llu records (%llu pipelines, %llu KB)%s, fp %016llx, GPU %s, translator %016llx%s%s, replay %s", t->id, r->path, (unsigned long long)recs,
             (unsigned long long)r->gfx_total, (unsigned long long)(st.bytes >> 10), torn, (unsigned long long)r->fp, gpu, (unsigned long long)xl, gnote, ro, rep);
    HOOK(vkCreateShaderModule, rc_CreateShaderModule);
    HOOK(vkDestroyShaderModule, rc_DestroyShaderModule);
    HOOK(vkCreateSampler, rc_CreateSampler);
    HOOK(vkDestroySampler, rc_DestroySampler);
    HOOK(vkCreateDescriptorSetLayout, rc_CreateDescriptorSetLayout);
    HOOK(vkDestroyDescriptorSetLayout, rc_DestroyDescriptorSetLayout);
    HOOK(vkCreatePipelineLayout, rc_CreatePipelineLayout);
    HOOK(vkDestroyPipelineLayout, rc_DestroyPipelineLayout);
    HOOK(vkCreateRenderPass, rc_CreateRenderPass);
    HOOK(vkDestroyRenderPass, rc_DestroyRenderPass);
    HOOK(vkCreateGraphicsPipelines, rc_CreateGraphicsPipelines);
    if (t->dt.vkCreateComputePipelines) t->dt.vkCreateComputePipelines = rc_CreateComputePipelines;
    if (dev_wire && dev_len && !r->warm) dev_keep(r, dev_wire, dev_len);
    t->recipe = r;
    pthread_mutex_lock(&glock);
    r->gnext = all;
    all = r;
    pthread_mutex_unlock(&glock);
    r->last_game_line = r->last_flush = r->last_replay_line = r->t_dev = now_s();
    r->replay_wanted = replay; /* the thread starts at vkb_recipe_device_start, once every layer is installed */
    if (r->cut_held && !replay && (!r->gfx_total || done_cnt == r->gfx_total)) { /* nothing left: the hand-over is over */
        vkb_warm_cut_end(r->cut_key, r->dev_fp, t->id, 1);
        r->cut_held = 0;
    }
}

void vkb_recipe_device_start(vkb_srv_table *t)
{
    vkb_recipe *r = t ? t->recipe : NULL;
    if (r && r->replay_wanted && !r->th_on) {
        r->replay_wanted = 0;
        int n = r->nthr < 1 ? 1 : r->nthr;
        /* each thread reads the file itself (pread, its own fd): no copy of it on the heap (RE4's 473 MB recipe, +470 MB anon) */
        r->nthr = n;
        __atomic_store_n(&r->thr_live, n, __ATOMIC_RELEASE);
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 4u << 20); /* as the connection threads: the compiler runs on it */
        for (int i = 0; i < n; i++) {
            rp_thr *th = malloc(sizeof(*th));
            int err = th ? 0 : ENOMEM;
            if (th) th->r = r, th->part = (unsigned)i, err = pthread_create(&r->ths[r->th_on], &at, replay_main, th);
            if (err) {
                free(th);
                VKB_WARN("recipe: device %u: replay thread %d of %d not made (%s)", t->id, i + 1, n, strerror(err));
                if (!__atomic_sub_fetch(&r->thr_live, 1, __ATOMIC_ACQ_REL)) __atomic_store_n(&r->finished, 1, __ATOMIC_RELEASE);
                __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE); /* a part missing: the others stop too (no silent hole) */
            } else
                r->th_on++;
        }
        pthread_attr_destroy(&at);
    }
}

void vkb_recipe_device_stop(vkb_srv_table *t)
{
    vkb_recipe *r = t ? t->recipe : NULL;
    if (!r || __atomic_load_n(&r->dead, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < r->th_on; i++) pthread_join(r->ths[i], NULL);
    r->th_on = 0;
    free(r->rbuf);
    r->rbuf = NULL;
    pthread_mutex_lock(&r->lock);
    if (r->g_creates) game_line(r, "");
    if (r->done_path[0]) ids_write(r->done_path, r->done_fp, &r->done);
    if (r->cut_held) { /* after the done list is written: the next device counts what this one made */
        const int fin = __atomic_load_n(&r->finished, __ATOMIC_ACQUIRE) && r->cont_fin;
        if (vkb_warm_cut_end(r->cut_key, r->dev_fp, r->t->id, fin))
            VKB_INFO("recipe replay: device %u: the handed-over warm not finished (%llu/%llu made): pending for the next device of "
                     "this program (fp %016llx)",
                     r->t->id, (unsigned long long)__atomic_load_n(&r->r_made, __ATOMIC_RELAXED), (unsigned long long)r->gfx_total,
                     (unsigned long long)r->dev_fp);
        r->cut_held = 0;
    }
    vkb_rcp_close(r->rec);
    r->rec = NULL;
    __atomic_store_n(&r->dead, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&r->lock);
    if (r->writer) release_path(r); /* after the close: its buffered records are in the file */
}

void vkb_recipe_device_destroy(vkb_srv_table *t)
{
    vkb_recipe *r = t ? t->recipe : NULL;
    if (!r) return;
    vkb_recipe_device_stop(t);
    pthread_mutex_lock(&glock);
    for (vkb_recipe **pp = &all; *pp; pp = &(*pp)->gnext)
        if (*pp == r) {
            *pp = r->gnext;
            break;
        }
    pthread_mutex_unlock(&glock);
    t->recipe = NULL;
    if (r->wl_base[0]) {
        pthread_mutex_lock(&glock);
        set_free(&wl_next.ids);
        snprintf(wl_next.base, sizeof(wl_next.base), "%s", r->wl_base);
        wl_next.fp = r->dev_fp, wl_next.done_fp = r->dev_fp ^ rcp_build_hash();
        for (size_t i = 0; i < r->done.cap; i++) /* not those only the game's own file is known to hold: it may go alone */
            if (r->done.k[i] && !set_has(&r->in_game, r->done.k[i])) set_add(&wl_next.ids, r->done.k[i]);
        pthread_mutex_unlock(&glock);
    }
    if (!r->warm) dev_write(r);
    free(r->dev_enc);
    free(r->inst_enc);
    set_free(&r->in_game);
    set_free(&r->done);
    set_free(&r->made_ahead);
    set_free(&r->bad);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

int vkb_recipe_replay_result(vkb_srv_table *t, char *summary, size_t cap, const char **why)
{
    vkb_recipe *r = t ? t->recipe : NULL;
    if (why) *why = NULL;
    if (!r) {
        snprintf(summary, cap, "no recipe for this device");
        return -1;
    }
    if (!r->th_on && !r->replay_wanted && !__atomic_load_n(&r->finished, __ATOMIC_ACQUIRE)) {
        snprintf(summary, cap, "no replay (nothing to make)");
        return -1;
    }
    if (!__atomic_load_n(&r->finished, __ATOMIC_ACQUIRE)) return 0;
    snprintf(summary, cap, "made %llu, already cached %llu, failed %llu of %llu", (unsigned long long)r->r_made, (unsigned long long)r->r_known,
             (unsigned long long)r->r_failed, (unsigned long long)r->gfx_total);
    if (why) *why = r->end_why;
    return 1;
}
