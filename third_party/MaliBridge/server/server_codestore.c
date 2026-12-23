/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * One copy of each distinct shader module code in the server (RAM batch 1). Every layer that keeps a module's
 * SPIR-V past vkCreateShaderModule - the compile guard (fallbacks, the stuck-spirv dump), the emulation store (clip/cull
 * distance, divisor, dual-source and vertex-format variants), pipekeep (vb_bake and vidyn variants), spvfix's last
 * modules (failed-pipeline dumps) and the bottom layer that makes the driver's modules only while a pipeline is made
 * (server_lazymod.c) - holds a counted reference to an entry here instead of a copy of its own. Entries are found by
 * content: a 64-bit hash of the words, then the size, then a compare of every byte (a hash match alone never makes two
 * codes one). One store for the whole server, so the 7-14 replayer processes of one Steam pre-cache, each with a device
 * of its own, share the code they have in common.
 * Before: a module kept alive cost its code once per layer that keeps it (2-3 x on every Mali and PowerVR, clip
 * emulation keeps all of them) plus the driver's own module (~1.5 x on the G925); players' pre-caches held 5-31 k
 * modules alive ('shader 13461/1438M', 'shader 20048/550M').
 * VKBRIDGE_SHARED_CODE=0 (server-wide, read once): every reference is a copy of its own again (the old memory use),
 * still counted here. VKBRIDGE_TEST_CODE_HASH=1 (host tests): every code's hash is the same value, so only the full
 * compare tells codes apart.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct vkb_code {
    struct vkb_code *next; /* the hash bucket's chain */
    uint64_t hash;
    uint32_t refs;    /* under cs_lock */
    uint32_t primary; /* the first entry of its content (unique bytes count it); copies (VKBRIDGE_SHARED_CODE=0) are not */
    size_t size;
    uint32_t code[];
};

static pthread_mutex_t cs_lock = PTHREAD_MUTEX_INITIALIZER;
static vkb_code **cs_bucket;
static size_t cs_nbucket, cs_count;
static uint64_t cs_held, cs_unique, cs_refs; /* bytes of every entry, of the distinct contents, references */
static int cs_mode = -1;                     /* -1 not read; bit 0: shared, bit 1: test hash */

static int mode(void)
{
    int m = __atomic_load_n(&cs_mode, __ATOMIC_ACQUIRE);
    if (m >= 0) return m;
    const char *s = vkb_srv_env_global("VKBRIDGE_SHARED_CODE"), *h = vkb_srv_env_global("VKBRIDGE_TEST_CODE_HASH");
    m = (s && !strcmp(s, "0") ? 0 : 1) | (h && *h && strcmp(h, "0") ? 2 : 0);
    int expect = -1;
    if (__atomic_compare_exchange_n(&cs_mode, &expect, m, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (m & 2) VKB_WARN("test: every shader code's hash in the code store is the same value (VKBRIDGE_TEST_CODE_HASH)");
        if (!(m & 1)) VKB_INFO("shader code: a copy per holder (VKBRIDGE_SHARED_CODE=0)");
        return m;
    }
    return expect;
}

int vkb_code_shared(void) { return mode() & 1; }

/* 64-bit multiply-xor over 8-byte words (a few GB/s: ~5 us for 30 KB), the tail by bytes */
static uint64_t code_hash(const uint32_t *code, size_t size)
{
    if (mode() & 2) return 0x7e57c0de7e57c0deull;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ size;
    const uint8_t *p = (const uint8_t *)code;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ (w * 0xff51afd7ed558ccdull)) * 0xc4ceb9fe1a85ec53ull;
        h ^= h >> 29;
    }
    for (; i < size; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h ^ (h >> 32);
}

/* Under cs_lock: the entry with this content (the primary one), or NULL. */
static vkb_code *find_locked(uint64_t h, const uint32_t *code, size_t size)
{
    if (!cs_nbucket) return NULL;
    for (vkb_code *e = cs_bucket[h & (cs_nbucket - 1)]; e; e = e->next)
        if (e->hash == h && e->size == size && e->primary && !memcmp(e->code, code, size)) return e;
    return NULL;
}

static void grow_locked(void)
{
    size_t n = cs_nbucket ? cs_nbucket * 2 : 4096;
    vkb_code **b = calloc(n, sizeof(*b));
    if (!b) return; /* longer chains, still correct */
    for (size_t i = 0; i < cs_nbucket; i++)
        for (vkb_code *e = cs_bucket[i], *nx; e; e = nx) {
            nx = e->next;
            e->next = b[e->hash & (n - 1)];
            b[e->hash & (n - 1)] = e;
        }
    free(cs_bucket);
    cs_bucket = b;
    cs_nbucket = n;
}

vkb_code *vkb_code_put(const uint32_t *code, size_t size)
{
    if (!code || !size) return NULL;
    int m = mode();
    if (m & 1) {
        /* the shader code memo's copy pinned for this call (server_spvmemo.c): its entry, no pass over the code */
        vkb_code *pinned = vkb_spv_memo_blob(code, size);
        if (pinned) return pinned;
    }
    uint64_t h = code_hash(code, size);
    pthread_mutex_lock(&cs_lock);
    vkb_code *have = find_locked(h, code, size);
    if (have && (m & 1)) {
        have->refs++;
        cs_refs++;
        pthread_mutex_unlock(&cs_lock);
        return have;
    }
    pthread_mutex_unlock(&cs_lock);
    vkb_code *e = malloc(sizeof(*e) + size);
    if (!e) return NULL;
    memcpy(e->code, code, size);
    e->hash = h;
    e->size = size;
    e->refs = 1;
    pthread_mutex_lock(&cs_lock);
    have = find_locked(h, code, size); /* again: another thread may have put it meanwhile */
    if (have && (m & 1)) {
        have->refs++;
        cs_refs++;
        pthread_mutex_unlock(&cs_lock);
        free(e);
        return have;
    }
    if (cs_count + 1 > cs_nbucket) grow_locked();
    e->primary = !have;
    e->next = cs_bucket[h & (cs_nbucket - 1)];
    cs_bucket[h & (cs_nbucket - 1)] = e;
    cs_count++;
    cs_held += size;
    if (e->primary) cs_unique += size;
    cs_refs++;
    pthread_mutex_unlock(&cs_lock);
    return e;
}

vkb_code *vkb_code_ref(vkb_code *c)
{
    if (!c) return NULL;
    pthread_mutex_lock(&cs_lock);
    c->refs++;
    cs_refs++;
    pthread_mutex_unlock(&cs_lock);
    return c;
}

void vkb_code_unref(vkb_code *c)
{
    if (!c) return;
    pthread_mutex_lock(&cs_lock);
    cs_refs--;
    if (--c->refs) {
        pthread_mutex_unlock(&cs_lock);
        return;
    }
    vkb_code **pp = &cs_bucket[c->hash & (cs_nbucket - 1)];
    while (*pp && *pp != c) pp = &(*pp)->next;
    if (*pp) *pp = c->next;
    cs_count--;
    cs_held -= c->size;
    if (c->primary) {
        /* a copy of the same content (VKBRIDGE_SHARED_CODE=0) takes its place as the one counted unique */
        vkb_code *o = cs_bucket[c->hash & (cs_nbucket - 1)];
        while (o && !(o->hash == c->hash && o->size == c->size && !memcmp(o->code, c->code, c->size))) o = o->next;
        if (o) o->primary = 1;
        else cs_unique -= c->size;
    }
    pthread_mutex_unlock(&cs_lock);
    free(c);
}

const uint32_t *vkb_code_words(const vkb_code *c) { return c ? c->code : NULL; }
size_t vkb_code_size(const vkb_code *c) { return c ? c->size : 0; }

void vkb_code_stats(uint64_t *held, uint64_t *unique, uint64_t *refs)
{
    pthread_mutex_lock(&cs_lock);
    *held = cs_held;
    *unique = cs_unique;
    *refs = cs_refs;
    pthread_mutex_unlock(&cs_lock);
}
