/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Pipeline recipes in the server (the file and its ids: server_recipe.c).
 * VKBRIDGE_RECIPE (per game: a built-in preset or <cache dir>/presets/<appid>.env, or
 * <cache dir>/env): 1 record + replay, 2 record only (the device test's A arm), 0 or unset off.
 *
 * Recording: this layer sits between vpreplay and async (server_instance.c), so it sees every graphics create info as it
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
 * Lines: 'recipe: device N: <file>: R records (G pipelines), replay on|off (why)' at the start; 'recipe replay: device N: X/G
 * made, K already cached, F failed, M left out, O objects made, S s CPU, paused P s for the game's compiles, Q s for the
 * compile gate: done | stopped (why) | so far' every 30 s and at its end; 'recipe game side: device N: C creates, R in the
 * recipe (B made before the ask), M not in it; recorded +A records (K KB file), recording U us per create (max X us)' every
 * 30 s and at the device's end.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_cores.h"
#include "server_recipe.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define RCP_FMT_VERSION 1u
#define RCP_LOG_PERIOD_S 30.0
#define RCP_FLUSH_S 2.0
#define RCP_APP_QUIET_NS 100000000ull /* a game create under 100 ms ago: the replay waits */
#define RCP_PAUSE_US 20000
#define RCP_ADAPT_MIN 200
#define RCP_ADAPT_PCT 10
#define RCP_KEEP_OBJECTS 256
#define RCP_MAX_MB_DEFAULT 256u
#define RCP_DONE_MAGIC "VKBRDON1"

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
    int writer;           /* this device records into path (one device per path at a time: claim_path) */
    int full_told;
    u64set done;          /* recipe pipeline ids the cache holds or that are made this session (the replay skips them) */
    u64set made_ahead;    /* made by the replay this session */
    u64set bad;           /* <recipe>.bad: crashed the compiler once */
    /* the game's side */
    uint64_t g_creates, g_in, g_before, g_not, g_refused;
    uint64_t rec_ns, rec_n, rec_max_ns;
    uint64_t written0;
    double last_game_line, last_flush;
    int app_inflight;     /* game creates in flight (atomic) */
    uint64_t last_app_ns; /* when the last one ended (atomic) */
    /* the replay */
    pthread_t th;
    int th_on;
    int stop;             /* atomic */
    uint64_t gfx_total, r_made, r_known, r_failed, r_missing, r_objects, r_bad;
    double cpu_s, paused_game_s, paused_gate_s, last_replay_line;
    const char *end_why;
    long lowmem_after;    /* VKBRIDGE_TEST_RECIPE_LOWMEM_AFTER (host tests; -1 off) */
    int replay_wanted;    /* set at init, the thread made at vkb_recipe_device_start */
    int yield;            /* VKBRIDGE_RECIPE_YIELD (1 default): wait while the game compiles; 0: compile beside it (the gate rule only) */
    struct vkb_recipe *gnext;
} vkb_recipe;

static pthread_mutex_t glock = PTHREAD_MUTEX_INITIALIZER;
static vkb_recipe *all;

/* One writer per file in this process (G720 tablet Overwatch 11-29, session 2026-11-29-120: devices 95 and 104 of one engine
 * fingerprint were alive together; each FILE had its own buffer, so a record split over two writes could land between the
 * other's and the scan at the next open cuts everything after it). The first device on a path records; one that starts
 * while it lives reads the file only (its replay works, it records nothing). Freed at the writer's stop. */
#define RCP_WRITERS 16
static struct {
    char path[600];
    const vkb_recipe *own;
} writers[RCP_WRITERS];
static int claim_path(const char *path, const vkb_recipe *r, uint32_t *holder) /* 1: r writes path */
{
    int got = 0, free_i = -1;
    pthread_mutex_lock(&glock);
    for (int i = 0; i < RCP_WRITERS; i++) {
        if (!writers[i].own) {
            if (free_i < 0) free_i = i;
        } else if (!strcmp(writers[i].path, path)) {
            if (holder) *holder = writers[i].own->t->id;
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
    char ref[48] = "";
    if (r->g_refused) snprintf(ref, sizeof(ref), " (%llu not recordable)", (unsigned long long)r->g_refused);
    VKB_INFO("recipe game side: device %u: %llu creates, %llu in the recipe (%llu made before the ask), %llu not in it%s; recorded +%llu records "
             "(%llu KB file%s), recording %.1f us per create (max %.0f us)%s",
             r->t->id, (unsigned long long)r->g_creates, (unsigned long long)r->g_in, (unsigned long long)r->g_before,
             (unsigned long long)r->g_not, ref, (unsigned long long)(st.written - r->written0), (unsigned long long)(st.bytes >> 10),
             st.full ? ", full" : "", r->rec_n ? r->rec_ns / 1e3 / r->rec_n : 0.0, r->rec_max_ns / 1e3, when);
}

static void replay_line(vkb_recipe *r, const char *tail)
{
    VKB_INFO("recipe replay: device %u: %llu/%llu made, %llu already cached, %llu failed, %llu left out, %llu objects made, %.2f s CPU, "
             "paused %.1f s for the game's compiles, %.1f s for the compile gate%s",
             r->t->id, (unsigned long long)r->r_made, (unsigned long long)r->gfx_total, (unsigned long long)r->r_known,
             (unsigned long long)r->r_failed, (unsigned long long)r->r_missing, (unsigned long long)r->r_objects, r->cpu_s, r->paused_game_s,
             r->paused_gate_s, tail);
}

/* ------------------------------------------------------------------ the done list beside the .vkpc and the .bad list */
static void ids_read(const char *path, uint64_t fp, u64set *into)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char magic[8];
    uint64_t ffp = 0, id;
    if (fread(magic, 1, 8, f) == 8 && !memcmp(magic, RCP_DONE_MAGIC, 8) && fread(&ffp, 8, 1, f) == 1 && ffp == fp)
        while (fread(&id, 8, 1, f) == 1) set_add(into, id);
    fclose(f);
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
#define REC_BEGIN(r)                                                                                                                       \
    uint64_t rt0_ = now_ns();                                                                                                              \
    pthread_mutex_lock(&(r)->lock);                                                                                                        \
    if ((r)->rec && !(r)->dead && (r)->writer) {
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

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                            VkShaderModule *out)
{
    vkb_recipe *r = R(d);
    VkResult res = r->next.vkCreateShaderModule(d, ci, a, out);
    if (res == VK_SUCCESS && live(r)) {
        REC_BEGIN(r)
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
        REC_BEGIN(r)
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
        REC_BEGIN(r)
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
        REC_BEGIN(r)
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
        REC_BEGIN(r)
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

static VKAPI_ATTR VkResult VKAPI_CALL rc_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                                                 const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                                 VkPipeline *out)
{
    vkb_recipe *r = R(d);
    if (live(r)) {
        /* recorded before the driver call: the replay sees at once that the game asked for it (it never makes it then) */
        REC_BEGIN(r)
        for (uint32_t i = 0; i < n; i++) {
            uint64_t id = 0;
            int k = vkb_rcp_gfx(r->rec, &ci[i], &id);
            r->g_creates++;
            if (k < 0) {
                r->g_refused++, r->g_not++;
                continue;
            }
            if (vkb_rcp_loaded(r->rec, id)) {
                r->g_in++;
                if (set_has(&r->made_ahead, id)) r->g_before++;
            } else
                r->g_not++;
            set_add(&r->done, id);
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
    vkb_recipe *r = R(d); /* not recorded (graphics only for now): seen only as the game compiling */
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
    if (vkb_mem_low()) return 1;
    uint64_t avail = vkb_memavail_kb(), total = vkb_memtotal_mb() << 10;
    return avail && total && avail < total / 8;
}

static int stopping(vkb_recipe *r) { return __atomic_load_n(&r->stop, __ATOMIC_ACQUIRE); }

/* 1 make it, 0 skip it, -1 stop */
static int rp_want(void *u, uint64_t id)
{
    vkb_recipe *r = u;
    if (stopping(r)) return -1;
    if (mem_low(r)) {
        r->end_why = "memory low";
        return -1;
    }
    const char *nw = vkb_pcache_warmable(r->t);
    if (nw) {
        r->end_why = nw;
        return -1;
    }
    pthread_mutex_lock(&r->lock);
    int done = set_has(&r->done, id), bad = set_has(&r->bad, id);
    uint64_t c = r->g_creates, in = r->g_in;
    pthread_mutex_unlock(&r->lock);
    if (c >= RCP_ADAPT_MIN && in * 100 < c * RCP_ADAPT_PCT) {
        r->end_why = "the game's pipelines are not in this recipe (under 10 % of its first 200): another build or other content";
        return -1;
    }
    if (bad) {
        r->r_bad++;
        return 0;
    }
    if (done) {
        r->r_known++;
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
    if (kind == VKB_RCP_GFX) {
        const VkGraphicsPipelineCreateInfo *g = ci;
        if (vkb_pcache_known(r->t, g) == 1) { /* in the cache already (from an earlier session): nothing to compile */
            r->r_known++;
            pthread_mutex_lock(&r->lock);
            set_add(&r->done, id);
            pthread_mutex_unlock(&r->lock);
            return 1;
        }
        int took;
        for (;;) {
            if (stopping(r)) return VKB_RCP_STOP;
            if (mem_low(r)) {
                r->end_why = "memory low";
                return VKB_RCP_STOP;
            }
            pthread_mutex_lock(&r->lock);
            int asked = set_has(&r->done, id); /* the game asked for it meanwhile: its own create compiles it */
            pthread_mutex_unlock(&r->lock);
            if (asked) {
                r->r_known++;
                return 1;
            }
            uint64_t last = __atomic_load_n(&r->last_app_ns, __ATOMIC_ACQUIRE);
            if (r->yield && (__atomic_load_n(&r->app_inflight, __ATOMIC_ACQUIRE) > 0 || (last && now_ns() - last < RCP_APP_QUIET_NS))) {
                usleep(RCP_PAUSE_US);
                r->paused_game_s += RCP_PAUSE_US / 1e6;
                continue;
            }
            if ((took = vkb_compile_gate_try_bg()) >= 0) break;
            usleep(RCP_PAUSE_US);
            r->paused_gate_s += RCP_PAUSE_US / 1e6;
        }
        VkPipeline p = VK_NULL_HANDLE;
        vkb_bg_crashed = 0;
        VkResult res = r->next.vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, g, NULL, &p);
        vkb_compile_gate_leave(took);
        if (vkb_bg_crashed) {
            if (p) r->next.vkDestroyPipeline(d, p, NULL);
            bad_add(r, id);
            r->r_failed++;
            r->end_why = "its compile crashed the driver (contained; the entry goes in the .bad list, the replay stops for good here)";
            VKB_WARN("recipe replay: device %u: entry %016llx crashed the compiler (contained, not counted against the game's device): "
                     "listed in %s.bad, replay stopped",
                     r->t->id, (unsigned long long)id, r->path);
            return VKB_RCP_STOP;
        }
        if (res != VK_SUCCESS || !p) {
            r->r_failed++;
            return 0;
        }
        r->next.vkDestroyPipeline(d, p, NULL);
        r->r_made++;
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
    if (h) r->r_objects++;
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

static void *replay_main(void *arg)
{
    vkb_recipe *r = arg;
    vkb_cores_plain_thread(); /* never a fast core of the game's */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
    prctl(PR_SET_NAME, "vkb-recipe", 0, 0, 0);
    vkb_srv_set_current_table(r->t); /* the layers beneath find their device by it */
    vkb_srv_set_current_proc(r->t->proc);
    vkb_srv_current_cmd = "vkCreateGraphicsPipelines (recipe, ahead in the background)";
    vkb_bg_compile = 1;
    vkb_rcp_replay_ops ops = {rp_make, rp_drop, rp_want, RCP_KEEP_OBJECTS};
    vkb_rcp_replay_stats st;
    long made = vkb_rcp_replay2(r->path, r->fp, &ops, r, &st);
    struct timespec cpu;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) == 0) r->cpu_s = cpu.tv_sec + cpu.tv_nsec / 1e9;
    r->r_missing = st.missing;
    char tail[300];
    if (made < 0) snprintf(tail, sizeof(tail), ": stopped (the file changed fingerprint)");
    else if (st.stopped || r->end_why) snprintf(tail, sizeof(tail), ": stopped (%s)", r->end_why ? r->end_why : "the device goes");
    else snprintf(tail, sizeof(tail), ": done");
    replay_line(r, tail);
    if (r->done_path[0]) {
        pthread_mutex_lock(&r->lock);
        ids_write(r->done_path, r->fp, &r->done);
        pthread_mutex_unlock(&r->lock);
    }
    vkb_bg_compile = 0;
    return NULL;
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

void vkb_recipe_device_init(vkb_srv_table *t)
{
    const char *e = vkb_srv_env("VKBRIDGE_RECIPE");
    int mode = e && *e ? atoi(e) : 0;
    if (mode != 1 && mode != 2) return;
    const char *dir = vkb_pcache_dir();
    if (!dir || !t->proc || !t->proc->pkey[0] || strchr(t->proc->pkey, '.')) return; /* a game's key only (not Steam's pre-caching) */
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
    r->lowmem_after = -1;
    const char *lm = vkb_srv_env("VKBRIDGE_TEST_RECIPE_LOWMEM_AFTER");
    if (lm && *lm) r->lowmem_after = atol(lm);
    const char *y = vkb_srv_env("VKBRIDGE_RECIPE_YIELD");
    r->yield = !(y && !strcmp(y, "0"));
    pthread_mutex_init(&r->lock, NULL);
    char key[64];
    key_name(key, sizeof(key), t->proc->pkey);
    uint64_t efp = (t->parent ? t->parent->engine_fp : 0) ^ ((uint64_t)RCP_FMT_VERSION << 56);
    /* the translator build (12-01): the client's hash of the DLLs of this instance's engine */
    uint64_t xl = !t->parent ? 0 : t->parent->dxvk ? t->proc->xl_dxvk : t->parent->vkd3d ? t->proc->xl_vkd3d : 0;
    r->fp = xl ? efp ^ (xl * 0x9E3779B97F4A7C15ull) : efp;
    char gpu[64], legacy[600], gnote[400] = "";
    gpu_tag(t, gpu, sizeof(gpu));
    snprintf(r->path, sizeof(r->path), "%s/%s-%016llx-%s.vkrcp", dir, key, (unsigned long long)r->fp, gpu); /* per GPU (12-01) */
    snprintf(legacy, sizeof(legacy), "%s/%s-%016llx.vkrcp", dir, key, (unsigned long long)efp);
    int took = 0;
    adopt_legacy(legacy, r->path, gpu, xl, r->fp, &took, gnote, sizeof(gnote));
    char why[300] = "";
    uint32_t holder = 0;
    r->writer = claim_path(r->path, r, &holder);
    r->rec = r->writer ? vkb_rcp_open(r->path, r->fp, why, sizeof(why)) : vkb_rcp_open_ro(r->path, r->fp, why, sizeof(why));
    if (!r->rec) {
        if (r->writer) release_path(r);
        VKB_WARN("recipe: device %u: %s; no recipe", t->id, why);
        pthread_mutex_destroy(&r->lock);
        free(r);
        return;
    }
    const char *mx = vkb_srv_env("VKBRIDGE_RECIPE_MAX_MB");
    long max_mb = mx && *mx ? atol(mx) : RCP_MAX_MB_DEFAULT;
    if (max_mb > 0) vkb_rcp_set_max(r->rec, (uint64_t)max_mb << 20);
    vkb_rcp_stats st;
    vkb_rcp_get_stats(r->rec, &st);
    r->written0 = st.written;
    r->gfx_total = st.records[VKB_RCP_GFX];
    uint64_t recs = 0;
    for (int k = 1; k < VKB_RCP_KINDS; k++) recs += st.records[k];
    char bp[640];
    snprintf(bp, sizeof(bp), "%s.bad", r->path);
    ids_read(bp, r->fp, &r->bad);
    const char *vkpc = vkb_pcache_file(t);
    if (vkpc) snprintf(r->done_path, sizeof(r->done_path), "%s.%016llx.rcpdone", vkpc, (unsigned long long)r->fp); /* per fp too */
    if (vkpc && took && r->fp != efp && access(r->done_path, F_OK)) { /* the taken file's done list (a warm start stays warm) */
        char od[640];
        snprintf(od, sizeof(od), "%s.%016llx.rcpdone", vkpc, (unsigned long long)efp);
        if (!access(od, F_OK)) move_fp(od, r->done_path, RCP_DONE_MAGIC, r->fp);
    }
    /* the done list counts only where the cache started from its file (an empty start: a new driver, a removed or set-aside file) */
    if (r->done_path[0] && !vkb_pcache_started_empty(t)) ids_read(r->done_path, r->fp, &r->done);
    const char *nw = vkb_pcache_warmable(t);
    char rep[200];
    int replay = 0;
    if (mode == 2) snprintf(rep, sizeof(rep), "off (VKBRIDGE_RECIPE=2: record only)");
    else if (!r->gfx_total) snprintf(rep, sizeof(rep), "off (no pipelines in it yet)");
    else if (vkb_rcp_count(r->rec, VKB_RCP_GFX, in_done, r) == r->gfx_total)
        snprintf(rep, sizeof(rep), "off (all %llu already in the cache)", (unsigned long long)r->gfx_total); /* a warm start: no thread, no read */
    else if (nw) snprintf(rep, sizeof(rep), "off (%s)", nw);
    else if (mem_low(r) && r->lowmem_after < 0) snprintf(rep, sizeof(rep), "off (memory low)");
    else
        snprintf(rep, sizeof(rep), "on (1 thread, nice 19, background gate, %s; %zu already done, %zu listed bad)",
                 r->yield ? "waits while the game compiles" : "beside the game's compiles (VKBRIDGE_RECIPE_YIELD=0)", r->done.n, r->bad.n),
            replay = 1;
    char torn[64] = "";
    if (st.dropped_bytes) snprintf(torn, sizeof(torn), ", a torn tail of %llu bytes cut", (unsigned long long)st.dropped_bytes);
    char ro[80] = "";
    if (!r->writer) snprintf(ro, sizeof(ro), ", read only (device %u records this file)", holder);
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
    t->recipe = r;
    pthread_mutex_lock(&glock);
    r->gnext = all;
    all = r;
    pthread_mutex_unlock(&glock);
    r->last_game_line = r->last_flush = r->last_replay_line = now_s();
    r->replay_wanted = replay; /* the thread starts at vkb_recipe_device_start, once every layer is installed */
}

void vkb_recipe_device_start(vkb_srv_table *t)
{
    vkb_recipe *r = t ? t->recipe : NULL;
    if (r && r->replay_wanted && !r->th_on) {
        r->replay_wanted = 0;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 4u << 20); /* as the connection threads: the compiler runs on it */
        int err = pthread_create(&r->th, &at, replay_main, r);
        pthread_attr_destroy(&at);
        if (err) VKB_WARN("recipe: device %u: no replay thread (%s)", t->id, strerror(err));
        else r->th_on = 1;
    }
}

void vkb_recipe_device_stop(vkb_srv_table *t)
{
    vkb_recipe *r = t ? t->recipe : NULL;
    if (!r || __atomic_load_n(&r->dead, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&r->stop, 1, __ATOMIC_RELEASE);
    if (r->th_on) {
        pthread_join(r->th, NULL);
        r->th_on = 0;
    }
    pthread_mutex_lock(&r->lock);
    if (r->g_creates) game_line(r, "");
    if (r->done_path[0]) ids_write(r->done_path, r->fp, &r->done);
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
    set_free(&r->done);
    set_free(&r->made_ahead);
    set_free(&r->bad);
    pthread_mutex_destroy(&r->lock);
    free(r);
}
