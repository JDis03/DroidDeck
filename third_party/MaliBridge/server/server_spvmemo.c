/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The shader code memo (PSOREPEAT): what the server's layers work out from a
 * module's code at vkCreateShaderModule, kept per distinct code, so a module made again from code seen before costs a
 * compare instead of the scans. RE Village re-creates ~600-750 known modules a second while the camera turns; each create
 * was 2.5-4 ms of the PSO thread's round trip on a Mali-G925 tablet, ~95 % of it server work at the create (host, Mali's gaps
 * imitated: 0.98 ms for a real 160 KB module, 1.98 ms for 336 KB): the clip/cull check's full parse (one allocation per
 * instruction), byte-wise FNV-1a passes (the compile guard, the bitwise erratum, the pipeline cache's module key), the bitwise
 * erratum's scan and the code store's hash.
 *
 * A layer right beneath spvfix (so every layer below it, the emulations, the errata, the guard and the bottom's code
 * references, sees it) finds the incoming code's entry - a fast hash of the words, then the size, then a compare of every byte
 * with the entry's own copy (the code store's blob, vkb_code_put: one copy per distinct code; a hash match alone never makes
 * two codes one) - and hands the layers below that copy in place of the request's bytes, the entry "pinned" for the call on
 * this thread. A layer asks vkb_spv_memo_at(code, size): the entry when `code` IS a pinned copy (a pointer compare, no pass
 * over the code), else NULL and it works as before. Answers are kept in slots, each under a parameter (the device's flags
 * the answer depends on: another parameter is another answer); an answer that is new code (the clip demotion, the bitwise
 * rewrite) is an entry of its own, linked by id and pinned when handed out, so the layers below find their answers too.
 *
 * Bounded: at most VKBRIDGE_SPV_MEMO_MB (default 32) MB of code kept by entries; past that the least recently used entries
 * not pinned are dropped (their code goes with its last reference). OFF by default: VKBRIDGE_SPV_MEMO=1 turns it on (read at each
 * vkCreateDevice); unset or VKBRIDGE_SPV_MEMO=0 leaves
 * the layer out: no entry is pinned, every layer scans as before. VKBRIDGE_TEST_SPV_MEMO_COLLIDE=1 (host tests): every code's
 * hash is the same value, so only the compare tells codes apart. One line per device says what is on; a count line at the
 * 256th, 512th, 1024th... lookup (hits show within a game's first minute) and at a device's end.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define SM_VAL 64
#define SM_BUCKETS 4096 /* power of two */
#define PINS_MAX 32

typedef struct {
    uint8_t known;
    uint32_t len;
    uint64_t param;
    uint64_t link_key, link_id; /* new code: the entry of it (0: none) */
    uint8_t val[SM_VAL];
} sm_slot;

struct vkb_spv_memo {
    struct vkb_spv_memo *next;           /* bucket chain */
    struct vkb_spv_memo *older, *newer;  /* LRU (table entries) */
    uint64_t key, id;
    size_t size;
    vkb_code *blob;
    uint32_t refs; /* the table's one + pins */
    int in_table;
    int fnv_known;
    uint64_t fnv;
    sm_slot slot[VKB_SM_COUNT];
};

static pthread_mutex_t sm_lock = PTHREAD_MUTEX_INITIALIZER;
static vkb_spv_memo *sm_bucket[SM_BUCKETS];
static vkb_spv_memo *sm_newest, *sm_oldest;
static uint64_t sm_bytes, sm_count, sm_next_id = 1;
static uint64_t sm_lookups, sm_found, sm_new, sm_dropped, sm_answers, sm_answered;
static uint64_t sm_cap = 32ull << 20;
static int sm_collide = -1;

static __thread struct {
    vkb_spv_memo *e[PINS_MAX];
    int n;
} pins;

static PFN_vkCreateShaderModule sm_next[VKB_MAX_TABLES];
static uint8_t sm_state[VKB_MAX_TABLES]; /* 1 on, 2 off (VKBRIDGE_SPV_MEMO=0), for the device-end line */
static uint64_t sm_prescans;             /* the clip check's header pre-scans (atomic; server_emu_shader.c) */

static uint64_t sm_hash(const uint32_t *code, size_t size)
{
    if (sm_collide > 0) return 0x5eed5eed5eed5eedull;
    /* four independent multiply lanes over 32-byte strides (no lane waits on another's multiply), the rest by words */
    const uint8_t *p = (const uint8_t *)code;
    uint64_t a = 0x9E3779B97F4A7C15ull ^ size, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    size_t i = 0;
    for (; i + 32 <= size; i += 32) {
        uint64_t w[4];
        memcpy(w, p + i, 32);
        a = (a ^ w[0]) * 0xff51afd7ed558ccdull, a ^= a >> 31;
        b = (b ^ w[1]) * 0xc4ceb9fe1a85ec53ull, b ^= b >> 29;
        c = (c ^ w[2]) * 0xff51afd7ed558ccdull, c ^= c >> 33;
        d = (d ^ w[3]) * 0xc4ceb9fe1a85ec53ull, d ^= d >> 27;
    }
    for (; i + 4 <= size; i += 4) {
        uint32_t w;
        memcpy(&w, p + i, 4);
        a = (a ^ w) * 0x100000001b3ull;
    }
    for (; i < size; i++) a = (a ^ p[i]) * 0x100000001b3ull;
    uint64_t h = a ^ (b * 0x9E3779B97F4A7C15ull) ^ (c * 0xC2B2AE3D27D4EB4Full) ^ (d * 0x165667B19E3779F9ull);
    h ^= h >> 32;
    return h ? h : 1;
}

/* ------------------------------------------------------------------ the table (sm_lock held) */

static void lru_unlink(vkb_spv_memo *e)
{
    if (e->older) e->older->newer = e->newer;
    else sm_oldest = e->newer;
    if (e->newer) e->newer->older = e->older;
    else sm_newest = e->older;
    e->older = e->newer = NULL;
}

static void lru_front(vkb_spv_memo *e)
{
    e->older = sm_newest, e->newer = NULL;
    if (sm_newest) sm_newest->newer = e;
    sm_newest = e;
    if (!sm_oldest) sm_oldest = e;
}

static void entry_free(vkb_spv_memo *e)
{
    vkb_code_unref(e->blob); /* the code store's lock only: never takes sm_lock */
    free(e);
}

/* one reference less; the entry goes with its last (never in the table then) */
static void unref_locked(vkb_spv_memo *e)
{
    if (--e->refs == 0) entry_free(e);
}

static void table_drop_locked(vkb_spv_memo *e)
{
    vkb_spv_memo **pp = &sm_bucket[e->key & (SM_BUCKETS - 1)];
    while (*pp && *pp != e) pp = &(*pp)->next;
    if (*pp) *pp = e->next;
    e->next = NULL;
    lru_unlink(e);
    e->in_table = 0;
    sm_bytes -= e->size;
    sm_count--;
    unref_locked(e);
}

static void trim_locked(void)
{
    for (vkb_spv_memo *e = sm_oldest; e && sm_bytes > sm_cap;) {
        vkb_spv_memo *n = e->newer;
        if (e->refs == 1) { /* not pinned by any call */
            table_drop_locked(e);
            sm_dropped++;
        }
        e = n;
    }
}

static vkb_spv_memo *find_locked(uint64_t key, const uint32_t *code, size_t size)
{
    for (vkb_spv_memo *e = sm_bucket[key & (SM_BUCKETS - 1)]; e; e = e->next)
        if (e->key == key && e->size == size && !memcmp(vkb_code_words(e->blob), code, size)) return e;
    return NULL;
}

static vkb_spv_memo *find_id_locked(uint64_t key, uint64_t id)
{
    for (vkb_spv_memo *e = sm_bucket[key & (SM_BUCKETS - 1)]; e; e = e->next)
        if (e->id == id) return e;
    return NULL;
}

static void pin_locked(vkb_spv_memo *e)
{
    e->refs++;
    if (pins.n < PINS_MAX) pins.e[pins.n++] = e;
    else e->refs--; /* (never: a create pins a handful) not pinned, found by nobody */
}

static void line_locked(const char *when)
{
    VKB_INFO("SPV memo%s: %llu lookups, %llu found, %llu new; %llu entries (%.1f of %llu MB of code), %llu dropped at the cap; "
             "%llu answers kept, %llu given; %llu clip header pre-scans", when, (unsigned long long)sm_lookups, (unsigned long long)sm_found,
             (unsigned long long)sm_new, (unsigned long long)sm_count, sm_bytes / 1048576.0, (unsigned long long)(sm_cap >> 20),
             (unsigned long long)sm_dropped, (unsigned long long)sm_answers, (unsigned long long)sm_answered,
             (unsigned long long)__atomic_load_n(&sm_prescans, __ATOMIC_RELAXED));
}

/* The entry with this content, pinned for the running call (made when new). NULL: out of memory. */
static vkb_spv_memo *lookup_pin(const uint32_t *code, size_t size)
{
    uint64_t key = sm_hash(code, size);
    pthread_mutex_lock(&sm_lock);
    uint64_t n = ++sm_lookups;
    if (n >= 256 && !(n & (n - 1))) line_locked(""); /* the 256th, 512th, 1024th... lookup: hits show in a game's first minute */
    vkb_spv_memo *e = find_locked(key, code, size);
    if (e) {
        sm_found++;
        lru_unlink(e);
        lru_front(e);
        pin_locked(e);
        pthread_mutex_unlock(&sm_lock);
        return e;
    }
    pthread_mutex_unlock(&sm_lock);
    vkb_code *blob = vkb_code_put(code, size); /* the code store's copy (shared with every holder of the same code) */
    vkb_spv_memo *ne = blob ? calloc(1, sizeof(*ne)) : NULL;
    if (!ne) {
        vkb_code_unref(blob);
        return NULL;
    }
    ne->key = key, ne->size = size, ne->blob = blob, ne->refs = 1, ne->in_table = 1;
    pthread_mutex_lock(&sm_lock);
    if ((e = find_locked(key, code, size))) { /* another thread made it meanwhile */
        sm_found++;
        pin_locked(e);
        pthread_mutex_unlock(&sm_lock);
        entry_free(ne);
        return e;
    }
    ne->id = sm_next_id++;
    ne->next = sm_bucket[key & (SM_BUCKETS - 1)];
    sm_bucket[key & (SM_BUCKETS - 1)] = ne;
    lru_front(ne);
    sm_bytes += size;
    sm_count++;
    sm_new++;
    pin_locked(ne);
    trim_locked();
    pthread_mutex_unlock(&sm_lock);
    return ne;
}

static void unpin_to(int keep)
{
    if (pins.n <= keep) return;
    pthread_mutex_lock(&sm_lock);
    while (pins.n > keep) unref_locked(pins.e[--pins.n]);
    pthread_mutex_unlock(&sm_lock);
}

/* ------------------------------------------------------------------ what the layers ask */

vkb_spv_memo *vkb_spv_memo_at(const void *code, size_t size)
{
    for (int i = pins.n - 1; i >= 0; i--)
        if (vkb_code_words(pins.e[i]->blob) == code && pins.e[i]->size == size) return pins.e[i];
    return NULL;
}

vkb_code *vkb_spv_memo_blob(const void *code, size_t size)
{
    vkb_spv_memo *e = code ? vkb_spv_memo_at(code, size) : NULL;
    return e ? vkb_code_ref(e->blob) : NULL;
}

int vkb_spv_memo_fnv(const void *code, size_t size, uint64_t *v)
{
    vkb_spv_memo *e = code ? vkb_spv_memo_at(code, size) : NULL;
    if (!e || !__atomic_load_n(&e->fnv_known, __ATOMIC_ACQUIRE)) return 0;
    *v = e->fnv;
    return 1;
}

void vkb_spv_memo_fnv_put(const void *code, size_t size, uint64_t v)
{
    vkb_spv_memo *e = code ? vkb_spv_memo_at(code, size) : NULL;
    if (!e) return;
    e->fnv = v; /* the same value from every thread that works it out */
    __atomic_store_n(&e->fnv_known, 1, __ATOMIC_RELEASE);
}

int vkb_spv_memo_get(vkb_spv_memo *m, unsigned slot, uint64_t param, void *val, size_t len, const uint32_t **code, size_t *size)
{
    if (!m || slot >= VKB_SM_COUNT || len > SM_VAL) return 0;
    if (code) *code = NULL, *size = 0;
    pthread_mutex_lock(&sm_lock);
    sm_slot *s = &m->slot[slot];
    int ok = s->known && s->param == param && s->len == len;
    if (ok && s->link_id) {
        vkb_spv_memo *l = find_id_locked(s->link_key, s->link_id);
        if (l && code) {
            pin_locked(l);
            *code = vkb_code_words(l->blob);
            *size = l->size;
        } else {
            ok = 0; /* its new code was dropped at the cap (or not asked for): worked out again */
        }
    }
    if (ok) {
        memcpy(val, s->val, len);
        sm_answered++;
    }
    pthread_mutex_unlock(&sm_lock);
    return ok;
}

const uint32_t *vkb_spv_memo_set(vkb_spv_memo *m, unsigned slot, uint64_t param, const void *val, size_t len, const uint32_t *code,
                                 size_t size)
{
    if (!m || slot >= VKB_SM_COUNT || len > SM_VAL) return NULL;
    vkb_spv_memo *l = code && size ? lookup_pin(code, size) : NULL; /* the new code's own entry, pinned for this call */
    pthread_mutex_lock(&sm_lock);
    sm_slot *s = &m->slot[slot];
    s->known = 1, s->param = param, s->len = (uint32_t)len;
    memcpy(s->val, val, len);
    s->link_key = l ? l->key : 0, s->link_id = l ? l->id : 0;
    sm_answers++;
    pthread_mutex_unlock(&sm_lock);
    return l ? vkb_code_words(l->blob) : NULL;
}

/* ------------------------------------------------------------------ the layer */

static VKAPI_ATTR VkResult VKAPI_CALL sm_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                            VkShaderModule *out)
{
    vkb_srv_table *t = vkb_srv_current_table();
    PFN_vkCreateShaderModule next = t && t->id < VKB_MAX_TABLES ? sm_next[t->id] : NULL;
    if (!next)
        for (uint32_t i = 0; i < VKB_MAX_TABLES && !next; i++) next = sm_next[i];
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    if (!ci || !ci->pCode || ci->codeSize < 20 || (ci->codeSize & 3) || ci->codeSize > sm_cap / 4) return next(device, ci, a, out);
    int keep = pins.n;
    vkb_spv_memo *e = lookup_pin(ci->pCode, ci->codeSize);
    if (!e) return next(device, ci, a, out);
    VkShaderModuleCreateInfo c = *ci;
    c.pCode = vkb_code_words(e->blob); /* the same bytes, the entry's own copy: the layers beneath find their answers by it */
    VkResult r = next(device, &c, a, out);
    unpin_to(keep);
    return r;
}

/* 1 when the running request's device has the memo on (its layer installed): the memo's paths in the layers (the clip check's
 * header pre-scan too) are taken only then; with VKBRIDGE_SPV_MEMO=0 every layer does exactly what it did before the memo */
int vkb_spvmemo_on(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < VKB_MAX_TABLES && sm_next[t->id] != NULL;
}

void vkb_spvmemo_note_prescan(void) { __atomic_add_fetch(&sm_prescans, 1, __ATOMIC_RELAXED); }

void vkb_spvmemo_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !t->dt.vkCreateShaderModule) return;
    const char *v = vkb_srv_env("VKBRIDGE_SPV_MEMO");
    if (v && !strcmp(v, "0")) {
        sm_state[t->id] = 2;
        VKB_INFO("SPV memo: off (VKBRIDGE_SPV_MEMO=0) on device %u: every module's code scanned at each create, exactly as before "
                 "(no memo lookups, no clip header pre-scan)", t->id);
        return;
    }
    /* off by default until its device A/B (a perf default ships only after a device A/B on the current build) */
    if (!(v && !strcmp(v, "1"))) {
        sm_state[t->id] = 2;
        VKB_INFO("SPV memo: off by default on device %u (VKBRIDGE_SPV_MEMO=1 turns it on): every module's code scanned at each "
                 "create, exactly as before", t->id);
        return;
    }
    sm_state[t->id] = 1;
    const char *mb = vkb_srv_env("VKBRIDGE_SPV_MEMO_MB");
    const char *col = vkb_srv_env("VKBRIDGE_TEST_SPV_MEMO_COLLIDE");
    pthread_mutex_lock(&sm_lock);
    if (mb && atoi(mb) > 0) sm_cap = (uint64_t)atoi(mb) << 20;
    if (sm_collide < 0) sm_collide = col && *col && strcmp(col, "0") ? 1 : 0;
    pthread_mutex_unlock(&sm_lock);
    sm_next[t->id] = t->dt.vkCreateShaderModule;
    t->dt.vkCreateShaderModule = sm_CreateShaderModule;
    VKB_INFO("SPV memo: on for device %u - what the layers work out from a module's code (the clip/cull check, the bitwise "
             "erratum, the code's hash) kept per distinct code, at most %llu MB of code (VKBRIDGE_SPV_MEMO=0 turns it off)%s",
             t->id, (unsigned long long)(sm_cap >> 20), sm_collide > 0 ? "; test: every code's memo hash the same (VKBRIDGE_TEST_SPV_MEMO_COLLIDE)" : "");
}

void vkb_spvmemo_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !sm_state[t->id]) return;
    sm_next[t->id] = NULL;
    sm_state[t->id] = 0;
    pthread_mutex_lock(&sm_lock);
    line_locked(" (a device's end)");
    pthread_mutex_unlock(&sm_lock);
}
