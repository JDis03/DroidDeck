/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * Arm B mode 3 and the 'dispatch hashes' lines (RE Village's title flicker on the Mali-G925): arm B mode 1
 * (a global barrier after every compute dispatch, server_conn.c) cut the flicker ~20x in one start at ~-6 % fps; which dispatches need
 * it is the next question. On when <cache dir>/env (or the environment, presets) names VKBRIDGE_DISPATCH_BARRIER at all (=0 included)
 * or VKBRIDGE_DISPATCH_BARRIER_HASHES, for the devices VKBRIDGE_DISPATCH_BARRIER_PROC lets through:
 *   - the device's vkCreateShaderModule / vkCreateComputePipelines (outermost but the report layers: the client's own handles) record
 *     each module's code hash (vkb_spv_app_hash, the 'h-%016llx' every other line prints) and each compute pipeline's stage hash
 *     (a module given in the stage's pNext is hashed there);
 *   - the replay (server_conn.c) counts each dispatch on its pipeline's hash and, in mode 3, adds the barrier only after dispatches
 *     whose hash is in VKBRIDGE_DISPATCH_BARRIER_HASHES (comma list, h-xxxxxxxxxxxxxxxx or bare hex);
 *   - every VKBRIDGE_DISPATCH_STATS_S seconds (default 10; 0: only at the end) a line names the top 20 hashes by dispatches in that
 *     window as h-<hash>=<dispatches>/<barriers after them>, and at the device's end the same 'in all' plus one count line per listed hash.
 * Both switches are live (server_live.c): <cache dir>/live flips them within a launch, taken at each recording's start.
 * Memory when on: 6 MiB of handle maps + 4096 counters a device; off: nothing installed.
 * RE Village flicker (11-22): each module also gets its shape key (spirv_shapekey.h, 'k-%016llx'), printed next to the h- name in the summary
 * lines as h-<hash>(k-<key>)=..., and a list entry may name either (k- matches every module of that shape); VKBRIDGE_CHAIN_PROBE also
 * arms the records (server_chainprobe.c) and is handed each new module's code (it saves the listed ones once). */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "spirv_shapekey.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAP_BITS_MOD 18  /* module handles seen (handles are reused: the newest code wins) */
#define MAP_BITS_PIPE 16 /* compute pipeline handles */
#define SLOTS 4096       /* distinct compute hashes counted per device */
#define TOP 20

typedef struct {
    uint64_t k, v;
} kv;
typedef struct {
    kv *e;
    unsigned bits, n;
    int full_said;
} hmap;

struct vkb_dish_slot {
    uint64_t hash, key;      /* h- (code) and k- (shape) */
    uint64_t n, b;           /* dispatches, barriers added after them */
    uint64_t n_last, b_last; /* at the last summary */
};
typedef struct {
    vkb_dish_slot s[SLOTS];
    uint32_t used;
    int full_said;
    uint64_t last_ns, period_ns;
    int ticking;
    PFN_vkCreateShaderModule next_mod;
    PFN_vkCreateComputePipelines next_comp;
} dish_dev;

struct vkb_dish_set {
    const char *src;
    uint32_t n;
    uint64_t h[64];
    uint8_t is_key[64]; /* 1: a k- entry (shape key), 0: an h- entry */
};

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static hmap mods, pipes, keys; /* keys: h- -> k- */
static dish_dev *devs[VKB_MAX_TABLES];

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static unsigned mix(uint64_t k, unsigned bits)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (unsigned)(k & ((1u << bits) - 1));
}

/* lk held */
static void map_put(hmap *m, uint64_t k, uint64_t v, const char *what)
{
    if (!m->e || !k) return;
    unsigned mask = (1u << m->bits) - 1;
    for (unsigned i = mix(k, m->bits), j = 0; j < 64; j++, i = (i + 1) & mask) {
        if (m->e[i].k == k) {
            m->e[i].v = v;
            return;
        }
        if (!m->e[i].k) {
            if (m->n >= (mask + 1) / 4 * 3) break;
            m->e[i].k = k, m->e[i].v = v, m->n++;
            return;
        }
    }
    if (!m->full_said++) VKB_WARN("dispatch hashes: the %s table is full (%u); later ones count as h-0000000000000000", what, m->n);
}

static uint64_t map_get(const hmap *m, uint64_t k)
{
    if (!m->e || !k) return 0;
    unsigned mask = (1u << m->bits) - 1;
    for (unsigned i = mix(k, m->bits), j = 0; j < 64; j++, i = (i + 1) & mask) {
        if (m->e[i].k == k) return m->e[i].v;
        if (!m->e[i].k) return 0;
    }
    return 0;
}

/* the calling request's table (a device's creates come through its own connection's handlers) */
static dish_dev *dev_of(VkDevice d)
{
    vkb_srv_table *t = vkb_srv_current_table();
    dish_dev *x = t && t->id < VKB_MAX_TABLES ? devs[t->id] : NULL;
    return x && t->device == d ? x : NULL;
}
static dish_dev *dev_any(VkDevice d, PFN_vkVoidFunction *next, int comp)
{
    dish_dev *x = dev_of(d);
    if (x) return x;
    /* not the current request's device (a bridge thread): the device's own record */
    pthread_mutex_lock(&lk);
    for (uint32_t i = 0; i < VKB_MAX_TABLES && !x; i++) {
        vkb_srv_table *t = devs[i] ? vkb_table_get(i) : NULL;
        if (t && t->device == d) x = devs[i];
    }
    pthread_mutex_unlock(&lk);
    (void)next, (void)comp;
    return x;
}

static VKAPI_ATTR VkResult VKAPI_CALL dh_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                           VkShaderModule *out)
{
    dish_dev *x = dev_any(d, NULL, 0);
    if (!x) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->next_mod(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci && ci->pCode) {
        uint64_t h = vkb_spv_app_hash(ci->pCode, ci->codeSize), k = vkb_spv_shape_key(ci->pCode, ci->codeSize);
        pthread_mutex_lock(&lk);
        map_put(&mods, (uint64_t)(uintptr_t)*out, h, "module");
        if (h && k) map_put(&keys, h, k, "key");
        pthread_mutex_unlock(&lk);
        vkb_cprobe_module(h, k, ci->pCode, ci->codeSize);
    }
    return r;
}

static uint64_t stage_hash(const VkPipelineShaderStageCreateInfo *st)
{
    if (st->module) {
        pthread_mutex_lock(&lk);
        uint64_t h = map_get(&mods, (uint64_t)(uintptr_t)st->module);
        pthread_mutex_unlock(&lk);
        return h;
    }
    for (const VkBaseInStructure *p = st->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *m = (const VkShaderModuleCreateInfo *)p;
            if (!m->pCode) return 0;
            uint64_t h = vkb_spv_app_hash(m->pCode, m->codeSize), k = vkb_spv_shape_key(m->pCode, m->codeSize);
            pthread_mutex_lock(&lk);
            if (h && k) map_put(&keys, h, k, "key");
            pthread_mutex_unlock(&lk);
            vkb_cprobe_module(h, k, m->pCode, m->codeSize);
            return h;
        }
    return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL dh_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                               const VkAllocationCallbacks *a, VkPipeline *out)
{
    dish_dev *x = dev_any(d, NULL, 1);
    if (!x) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->next_comp(d, c, n, ci, a, out);
    if (r >= 0 && out)
        for (uint32_t i = 0; i < n; i++) {
            if (!out[i]) continue;
            uint64_t h = stage_hash(&ci[i].stage);
            pthread_mutex_lock(&lk);
            map_put(&pipes, (uint64_t)(uintptr_t)out[i], h ? h : 1, "pipeline"); /* 1: made, module unknown */
            pthread_mutex_unlock(&lk);
        }
    return r;
}

int vkb_dish_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return 0;
    const char *v = vkb_srv_env("VKBRIDGE_DISPATCH_BARRIER"), *hs = vkb_srv_env("VKBRIDGE_DISPATCH_BARRIER_HASHES");
    const char *pn = vkb_srv_env("VKBRIDGE_DISPATCH_BARRIER_PROC");
    const char *cp = vkb_srv_env("VKBRIDGE_CHAIN_PROBE");
    if (!(v && *v) && !(hs && *hs) && !(cp && *cp && strcmp(cp, "0"))) return 0;
    if (pn && *pn && !(t->proc && !strcmp(t->proc->comm, pn))) return 0;
    if (!t->dt.vkCreateShaderModule || !t->dt.vkCreateComputePipelines) return 0;
    pthread_mutex_lock(&lk);
    if (!mods.e) {
        mods.bits = MAP_BITS_MOD, mods.e = calloc((size_t)1 << MAP_BITS_MOD, sizeof(kv));
        pipes.bits = MAP_BITS_PIPE, pipes.e = calloc((size_t)1 << MAP_BITS_PIPE, sizeof(kv));
        keys.bits = MAP_BITS_PIPE, keys.e = calloc((size_t)1 << MAP_BITS_PIPE, sizeof(kv));
    }
    pthread_mutex_unlock(&lk);
    dish_dev *x = calloc(1, sizeof(*x));
    if (!x || !mods.e || !pipes.e || !keys.e) {
        free(x);
        VKB_WARN("dispatch hashes: device %u: out of memory; off", t->id);
        return 0;
    }
    const char *ps = vkb_srv_env("VKBRIDGE_DISPATCH_STATS_S");
    double p = ps && *ps ? atof(ps) : 10.0;
    x->period_ns = p > 0 ? (uint64_t)(p * 1e9) : 0;
    x->last_ns = now_ns();
    x->next_mod = t->dt.vkCreateShaderModule;
    x->next_comp = t->dt.vkCreateComputePipelines;
    devs[t->id] = x;
    t->dt.vkCreateShaderModule = dh_CreateShaderModule;
    t->dt.vkCreateComputePipelines = dh_CreateComputePipelines;
    vkb_live_start(); /* VKBRIDGE_DISPATCH_BARRIER(_HASHES) from <cache dir>/live within the launch */
    VKB_INFO("dispatch hashes: device %u (%s): compute dispatches counted by module hash, a line every %.1f s and at the end; "
             "VKBRIDGE_DISPATCH_BARRIER and _HASHES live from <cache dir>/live (taken at each recording's start)",
             t->id, t->proc ? t->proc->comm : "?", p > 0 ? p : 0.0);
    return 1;
}

vkb_dish_slot *vkb_dish_slot_for(vkb_srv_table *t, uint64_t pipeline)
{
    dish_dev *x = t && t->id < VKB_MAX_TABLES ? devs[t->id] : NULL;
    if (!x) return NULL;
    pthread_mutex_lock(&lk);
    uint64_t h = map_get(&pipes, pipeline);
    if (h == 1) h = 0;
    vkb_dish_slot *s = NULL;
    for (uint32_t i = 0; i < x->used; i++)
        if (x->s[i].hash == h) {
            s = &x->s[i];
            break;
        }
    if (!s && x->used < SLOTS) {
        s = &x->s[x->used];
        s->hash = h;
        s->key = h ? map_get(&keys, h) : 0;
        __atomic_store_n(&x->used, x->used + 1, __ATOMIC_RELEASE);
    }
    if (!s && !x->full_said++) VKB_WARN("dispatch hashes: device %u: more than %d compute hashes; later ones not counted", t->id, SLOTS);
    pthread_mutex_unlock(&lk);
    return s;
}

uint64_t vkb_dish_slot_hash(const vkb_dish_slot *s) { return s ? s->hash : 0; }
uint64_t vkb_dish_slot_key(const vkb_dish_slot *s) { return s ? s->key : 0; }

void vkb_dish_count(vkb_dish_slot *s, int barrier)
{
    if (!s) return;
    __atomic_add_fetch(&s->n, 1, __ATOMIC_RELAXED);
    if (barrier) __atomic_add_fetch(&s->b, 1, __ATOMIC_RELAXED);
}

static uint64_t parse_hash(const char **pp, uint8_t *is_key)
{
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    *is_key = (p[0] == 'k' || p[0] == 'K') && p[1] == '-';
    if (((p[0] == 'h' || p[0] == 'H') && p[1] == '-') || *is_key) p += 2;
    else if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint64_t v = 0;
    int nd = 0;
    for (;; p++, nd++) {
        char c = *p;
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) break;
        v = v << 4 | (uint64_t)d;
    }
    while (*p && *p != ',') p++;
    if (*p == ',') p++;
    *pp = p;
    return nd ? v : 0;
}

static const vkb_dish_set *volatile cur_set;

const vkb_dish_set *vkb_dish_set_now(const char *env_list)
{
    const char *src = vkb_live_str(VKB_LIVES_DISPATCH_BARRIER_HASHES);
    if (!src) src = env_list;
    if (!src) return NULL;
    const vkb_dish_set *s = __atomic_load_n(&cur_set, __ATOMIC_ACQUIRE);
    if (s && s->src == src) return s;
    pthread_mutex_lock(&lk);
    s = __atomic_load_n(&cur_set, __ATOMIC_ACQUIRE);
    if (!s || s->src != src) {
        vkb_dish_set *n = calloc(1, sizeof(*n)); /* the old set stays allocated: a replay may hold it (a few per launch) */
        if (n) {
            n->src = src;
            char said[1200];
            int o = 0;
            said[0] = 0;
            for (const char *p = src; *p && n->n < 64;) {
                uint8_t isk = 0;
                uint64_t h = parse_hash(&p, &isk);
                if (!h) continue;
                n->is_key[n->n] = isk;
                n->h[n->n++] = h;
                if (o < (int)sizeof(said) - 24)
                    o += snprintf(said + o, sizeof(said) - (size_t)o, "%s%c-%016llx", o ? "," : "", isk ? 'k' : 'h', (unsigned long long)h);
            }
            VKB_INFO("dispatch barrier: hash list (modes 3/4/10-12) now %u: %s", n->n, n->n ? said : "(none)");
            __atomic_store_n(&cur_set, n, __ATOMIC_RELEASE);
            s = n;
        }
    }
    pthread_mutex_unlock(&lk);
    return s;
}

int vkb_dish_set_has(const vkb_dish_set *set, uint64_t hash)
{
    if (!set || !hash) return 0;
    for (uint32_t i = 0; i < set->n; i++)
        if (!set->is_key[i] && set->h[i] == hash) return 1;
    return 0;
}

/* an h- entry naming the slot's code, or a k- entry naming its shape */
int vkb_dish_set_has_slot(const vkb_dish_set *set, const vkb_dish_slot *s)
{
    if (!set || !s) return 0;
    for (uint32_t i = 0; i < set->n; i++)
        if (set->is_key[i] ? (s->key && set->h[i] == s->key) : (s->hash && set->h[i] == s->hash)) return 1;
    return 0;
}

/* the summary line: window = since the last one (and moves the marks), else in all */
static pthread_mutex_t sum_lk = PTHREAD_MUTEX_INITIALIZER;
static uint64_t dn[SLOTS], db[SLOTS];
static uint32_t idx[SLOTS];
static void summary(uint32_t id, dish_dev *x, int window, double secs)
{
    pthread_mutex_lock(&sum_lk);
    uint32_t used = __atomic_load_n(&x->used, __ATOMIC_ACQUIRE);
    uint64_t tot = 0;
    uint32_t ran = 0;
    for (uint32_t i = 0; i < used; i++) {
        uint64_t n = __atomic_load_n(&x->s[i].n, __ATOMIC_RELAXED), b = __atomic_load_n(&x->s[i].b, __ATOMIC_RELAXED);
        dn[i] = window ? n - x->s[i].n_last : n;
        db[i] = window ? b - x->s[i].b_last : b;
        if (window) x->s[i].n_last = n, x->s[i].b_last = b;
        tot += dn[i];
        if (dn[i]) idx[ran++] = i;
    }
    /* top TOP by dispatches (partial selection) */
    uint32_t k = ran < TOP ? ran : TOP;
    for (uint32_t a = 0; a < k; a++) {
        uint32_t m = a;
        for (uint32_t c = a + 1; c < ran; c++)
            if (dn[idx[c]] > dn[idx[m]]) m = c;
        uint32_t tmp = idx[a];
        idx[a] = idx[m], idx[m] = tmp;
    }
    char line[2400];
    int o = 0;
    for (uint32_t a = 0; a < k && o < (int)sizeof(line) - 80; a++)
        o += snprintf(line + o, sizeof(line) - (size_t)o, " h-%016llx(k-%016llx)=%llu/%llu", (unsigned long long)x->s[idx[a]].hash,
                      (unsigned long long)x->s[idx[a]].key, (unsigned long long)dn[idx[a]], (unsigned long long)db[idx[a]]);
    if (window)
        VKB_INFO("dispatch hashes: device %u: last %.1f s: %llu dispatches, %u hashes; top:%s", id, secs, (unsigned long long)tot, ran,
                 ran ? line : " (none)");
    else
        VKB_INFO("dispatch hashes: device %u: in all: %llu dispatches, %u hashes; top:%s", id, (unsigned long long)tot, ran, ran ? line : " (none)");
    pthread_mutex_unlock(&sum_lk);
}

void vkb_dish_tick(vkb_srv_table *t)
{
    dish_dev *x = t && t->id < VKB_MAX_TABLES ? devs[t->id] : NULL;
    if (!x || !x->period_ns) return;
    uint64_t now = now_ns(), last = __atomic_load_n(&x->last_ns, __ATOMIC_RELAXED);
    if (now - last < x->period_ns) return;
    if (__atomic_exchange_n(&x->ticking, 1, __ATOMIC_ACQUIRE)) return;
    if (__atomic_compare_exchange_n(&x->last_ns, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) summary(t->id, x, 1, (now - last) / 1e9);
    __atomic_store_n(&x->ticking, 0, __ATOMIC_RELEASE);
}

void vkb_dish_device_destroy(vkb_srv_table *t)
{
    dish_dev *x = t && t->id < VKB_MAX_TABLES ? devs[t->id] : NULL;
    if (!x) return;
    while (__atomic_exchange_n(&x->ticking, 1, __ATOMIC_ACQUIRE)) {
    }
    summary(t->id, x, 0, 0);
    const vkb_dish_set *set = vkb_dish_set_now(vkb_srv_env("VKBRIDGE_DISPATCH_BARRIER_HASHES"));
    for (uint32_t j = 0; set && j < set->n; j++) {
        uint64_t n = 0, b = 0;
        for (uint32_t i = 0; i < x->used; i++)
            if (set->is_key[j] ? x->s[i].key == set->h[j] : x->s[i].hash == set->h[j]) n += x->s[i].n, b += x->s[i].b;
        VKB_INFO("dispatch barrier: device %u: %c-%016llx: %llu dispatches, %llu barriers after them", t->id, set->is_key[j] ? 'k' : 'h',
                 (unsigned long long)set->h[j], (unsigned long long)n, (unsigned long long)b);
    }
    devs[t->id] = NULL; /* the wrappers stay installed on a table going away; nothing calls them after this */
    free(x);
}
