/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Buffers named by the client. Zink (OpenGL games: Project DIVA, Half-Life) makes a VkBuffer for every glBufferData orphan and
 * every staging write into a busy buffer: 44,740 vkCreateBuffer round trips in 10 s on one player's GL thread, 3.7 s of it waiting
 * (a player log, 2026-11-27). The client now names the buffer itself (VKB_BUFMAP_TAG | n, sent in *pBuffer, client/memory.c) and sends
 * the creation without waiting, as for texel buffer views (server_bvmap.c). Here the names map to the driver's buffers.
 *
 * Where a name is translated: in the generated handlers (codegen/gen_vkbridge.py emit_buf_*), after the request is decoded and
 * before the driver's call, for every VkBuffer a command takes (parameters, arrays, and the structs holding one, pointers
 * included); by the hand-written decoders that do not go through a generated handler (descriptor updates packed by the
 * client, template data, vkAllocateMemory's dedicated buffer, DRAWSIG tier 2). So every layer beneath sees driver buffers.
 * A name is never sent to the driver: one that is not in the map (or whose creation failed) becomes VK_NULL_HANDLE, logged.
 *
 * A failed creation (out of memory: nothing else can fail for a valid create info) maps the name to VK_NULL_HANDLE and logs one
 * line naming it; what uses it reaches the driver as a null buffer (the null descriptor and null vertex buffer dummies
 * of server_nulldesc.c sit beneath).
 *
 * Buffers the server named itself (the synchronous path: any client that sends no name) pass through untouched.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdlib.h>
#include <string.h>

#define BM_BUCKETS 16384

typedef struct bm_ent {
    uint64_t id;
    VkBuffer buf;
    struct bm_ent *next;
} bm_ent;

typedef struct vkb_bufmap {
    pthread_mutex_t lock;
    bm_ent *buckets[BM_BUCKETS];
    uint64_t named, live, peak, fails, translated, missing, bad_real, dups;
    int warned;
} vkb_bufmap;

static unsigned bucket(uint64_t id)
{
    id *= 0x9e3779b97f4a7c15ull;
    return (unsigned)(id >> 50) & (BM_BUCKETS - 1);
}

static vkb_bufmap *map_of(vkb_srv_call *c)
{
    return c && c->table ? c->table->bufmap : NULL;
}

/* Test and diagnostics: the names that reached a lookup without an entry (a missed decode site or a destroyed buffer). */
static void missing(vkb_bufmap *m, uint64_t id)
{
    __atomic_add_fetch(&m->missing, 1, __ATOMIC_RELAXED);
    if (__atomic_fetch_add(&m->warned, 1, __ATOMIC_RELAXED) < 20)
        VKB_ERR("client-named buffer %llx does not exist (named so far: %llu); used as null", (unsigned long long)id,
                (unsigned long long)m->named);
}

void vkb_bufmap_fix_slow(vkb_srv_call *c, VkBuffer *p)
{
    uint64_t id = (uint64_t)*p;
    vkb_bufmap *m = map_of(c);
    if (!m) {
        VKB_ERR("client-named buffer %llx on a call with no device; used as null", (unsigned long long)id);
        *p = VK_NULL_HANDLE;
        return;
    }
    pthread_mutex_lock(&m->lock);
    bm_ent *e = m->buckets[bucket(id)];
    while (e && e->id != id) e = e->next;
    VkBuffer r = e ? e->buf : VK_NULL_HANDLE;
    pthread_mutex_unlock(&m->lock);
    __atomic_add_fetch(&m->translated, 1, __ATOMIC_RELAXED);
    if (!e) missing(m, id);
    *p = r;
}

/* vkCreateBuffer, after the driver's call: name = what the client sent in *pBuffer (its name, or what it left there). */
void vkb_bufmap_created(vkb_srv_call *c, VkBuffer name, VkResult r, VkBuffer *out)
{
    uint64_t id = (uint64_t)name;
    if (((uint64_t)id & VKB_BUFMAP_MASK) != VKB_BUFMAP_TAG || !out) return;
    vkb_bufmap *m = map_of(c);
    VkBuffer real = r == VK_SUCCESS ? *out : VK_NULL_HANDLE;
    if (r != VK_SUCCESS) {
        __atomic_add_fetch(&m->fails, 1, __ATOMIC_RELAXED);
        static int told;
        if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 10)
            VKB_ERR("creating buffer %llx the client named ahead failed: %d; what uses it will get a null buffer", (unsigned long long)id, r);
    }
    if (!m) return;
    if (((uint64_t)real & VKB_BUFMAP_MASK) == VKB_BUFMAP_TAG) {
        __atomic_add_fetch(&m->bad_real, 1, __ATOMIC_RELAXED);
        VKB_ERR("the driver's buffer %llx looks like a client name (tag %llx): translated twice would lose it", (unsigned long long)(uint64_t)real,
                (unsigned long long)VKB_BUFMAP_TAG);
    }
    bm_ent *e = malloc(sizeof(*e));
    if (!e) {
        if (real && c->dt->vkDestroyBuffer && c->table) c->dt->vkDestroyBuffer(c->table->device, real, NULL);
        return;
    }
    e->id = id;
    e->buf = real;
    pthread_mutex_lock(&m->lock);
    unsigned b = bucket(id);
    /* t112: a name already live came from a client's synchronous create that sent the app's stale output variable (a client
     * before t112, client/memory.c wire_create_buffer): filing it again would give two buffers one name, the older one's commands
     * landing in the newer one. The new buffer keeps the driver's handle instead (the client then names no more on this device). */
    bm_ent *have = m->buckets[b];
    while (have && have->id != id) have = have->next;
    if (have) {
        m->dups++;
        pthread_mutex_unlock(&m->lock);
        free(e);
        static int told_dup;
        if (__atomic_fetch_add(&told_dup, 1, __ATOMIC_RELAXED) < 10)
            VKB_WARN("a create sent the live client name %llx again (a stale output variable on a synchronous create): the buffer keeps the "
                    "driver's handle %llx", (unsigned long long)id, (unsigned long long)(uint64_t)real);
        return;
    }
    vkb_rwho_buffer_named((uint64_t)real, id);
    e->next = m->buckets[b];
    m->buckets[b] = e;
    m->named++;
    if (++m->live > m->peak) m->peak = m->live;
    pthread_mutex_unlock(&m->lock);
    *out = name; /* the reply, if a sync caller wants one, carries the name back */
}

/* vkDestroyBuffer: the name leaves the map; *buffer becomes the driver's buffer. */
void vkb_bufmap_destroy(vkb_srv_call *c, VkBuffer *buffer)
{
    uint64_t id = (uint64_t)*buffer;
    if ((id & VKB_BUFMAP_MASK) != VKB_BUFMAP_TAG) return;
    vkb_bufmap *m = map_of(c);
    VkBuffer real = VK_NULL_HANDLE;
    int found = 0;
    if (m) {
        pthread_mutex_lock(&m->lock);
        for (bm_ent **pp = &m->buckets[bucket(id)]; *pp; pp = &(*pp)->next) {
            bm_ent *e = *pp;
            if (e->id != id) continue;
            *pp = e->next;
            real = e->buf;
            free(e);
            m->live--;
            found = 1;
            break;
        }
        pthread_mutex_unlock(&m->lock);
        if (!found) missing(m, id);
    }
    *buffer = real;
}

/* The same by device table, for code that reads the stream bytes itself (DRAWSIG tier 2, server_drawsig.c). */
VkBuffer vkb_bufmap_fix_table(vkb_srv_table *t, VkBuffer b)
{
    uint64_t id = (uint64_t)b;
    if ((id & VKB_BUFMAP_MASK) != VKB_BUFMAP_TAG) return b;
    vkb_bufmap *m = t ? t->bufmap : NULL;
    if (!m) return VK_NULL_HANDLE;
    pthread_mutex_lock(&m->lock);
    bm_ent *e = m->buckets[bucket(id)];
    while (e && e->id != id) e = e->next;
    VkBuffer r = e ? e->buf : VK_NULL_HANDLE;
    pthread_mutex_unlock(&m->lock);
    __atomic_add_fetch(&m->translated, 1, __ATOMIC_RELAXED);
    if (!e) missing(m, id);
    return r;
}

/* A hand-written decoder's buffer (a raw u64 from the stream). */
VkBuffer vkb_bufmap_fix_value(vkb_srv_call *c, VkBuffer b)
{
    vkb_bufmap_fix(c, &b);
    return b;
}

void vkb_bufmap_device_init(vkb_srv_table *t)
{
    vkb_bufmap *m = calloc(1, sizeof(*m));
    if (!m) return;
    pthread_mutex_init(&m->lock, NULL);
    t->bufmap = m;
}

/* Names the app left behind: the driver's buffers are destroyed by the clean-up beneath (server_children.c, by driver handle). */
void vkb_bufmap_device_destroy(vkb_srv_table *t)
{
    vkb_bufmap *m = t->bufmap;
    if (!m) return;
    uint64_t left = 0;
    for (unsigned b = 0; b < BM_BUCKETS; b++)
        for (bm_ent *e = m->buckets[b], *nx; e; e = nx) {
            nx = e->next;
            free(e);
            left++;
        }
    if (m->dups)
        VKB_INFO("device %u: %llu creates sent a live client name again (a stale output variable): those kept the driver's handle", t->id,
                 (unsigned long long)m->dups);
    if (m->named || m->missing)
        VKB_INFO("device %u: %llu buffers named by the client (%llu failed), %llu left at the end; %llu translations, tagged buffer ids that "
                 "reached a driver call as unknown names: %llu; at most %llu live at once; registry now %llu bytes (table %zu + %llu entries x 32 malloc chunk)",
                 t->id, (unsigned long long)m->named, (unsigned long long)m->fails, (unsigned long long)left,
                 (unsigned long long)m->translated, (unsigned long long)m->missing, (unsigned long long)m->peak,
                 (unsigned long long)(sizeof(*m) + left * 32), sizeof(*m), (unsigned long long)left);
    pthread_mutex_destroy(&m->lock);
    free(m);
    t->bufmap = NULL;
}
