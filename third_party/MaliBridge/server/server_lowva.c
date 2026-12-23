/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * VKBRIDGE_RE8VA (server_lowva.h, spirv_lowva.h): the counters of near-zero raw-address writes, per module.
 * Off by default: without the switch nothing here runs (vkb_lowva_create returns NULL and no module is
 * touched). The counter buffer is made at the first module with a raw-address write (the device then has
 * bufferDeviceAddress on: the module needs it), with the driver's own entry points (not the app's memory).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_lowva.h"
#include "spirv_lowva.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define SLOTS 1024 /* slot 0: modules past the table, together */
#define SHOWN 8    /* modules named per line */

typedef struct vkb_lowva {
    vkb_srv_table *t;
    int guard;
    uint64_t limit;
    unsigned period_s;
    int int64;                 /* shaderInt64: Int64 may be added to a module that has none */
    pthread_mutex_t lock;
    int made;                  /* 1 the buffer is there, -1 it could not be made */
    VkBuffer buf;
    VkDeviceMemory mem;
    int coherent;
    volatile uint32_t *cnt;    /* mapped: SLOTS counters */
    VkDeviceAddress va;
    uint64_t hash[SLOTS];
    unsigned nslots;           /* used, slot 0 included */
    uint32_t told[SLOTS];      /* the counts at the last line */
    unsigned long modules, stores, atomics, copies, left, refused, named;
    pthread_t thread;
    int thread_on, stop;
    pthread_cond_t cond;
} vkb_lowva;

static const char *limit_text(const vkb_lowva *l, char *b, size_t n)
{
    if (l->limit == 0x100000ull) snprintf(b, n, "1 MB");
    else snprintf(b, n, "0x%llx", (unsigned long long)l->limit);
    return b;
}

static int make_buffer(vkb_lowva *l)
{
    vkb_srv_table *t = l->t;
    vkb_dispatch *r = &t->real;
    if (!r->vkCreateBuffer || !r->vkAllocateMemory || !r->vkBindBufferMemory || !r->vkMapMemory || !r->vkGetBufferDeviceAddress ||
        !r->vkGetBufferMemoryRequirements || !r->vkGetPhysicalDeviceMemoryProperties)
        return -1;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, SLOTS * 4,
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_SHARING_MODE_EXCLUSIVE, 0,
                             NULL};
    if (r->vkCreateBuffer(t->device, &bi, NULL, &l->buf) != VK_SUCCESS) return -1;
    VkMemoryRequirements req;
    r->vkGetBufferMemoryRequirements(t->device, l->buf, &req);
    VkPhysicalDeviceMemoryProperties mp;
    r->vkGetPhysicalDeviceMemoryProperties(t->physical, &mp);
    uint32_t type = UINT32_MAX;
    for (int pass = 0; pass < 2 && type == UINT32_MAX; pass++)
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
            VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags,
                                  w = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | (pass ? 0 : VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if ((req.memoryTypeBits & (1u << i)) && (f & w) == w && !(f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) {
                type = i;
                l->coherent = (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
                break;
            }
        }
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, req.size, type};
    void *p = NULL;
    if (type == UINT32_MAX || r->vkAllocateMemory(t->device, &ai, NULL, &l->mem) != VK_SUCCESS) goto fail;
    if (r->vkBindBufferMemory(t->device, l->buf, l->mem, 0) != VK_SUCCESS) goto fail;
    if (r->vkMapMemory(t->device, l->mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) goto fail;
    memset(p, 0, SLOTS * 4);
    if (!l->coherent && r->vkFlushMappedMemoryRanges) {
        VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, l->mem, 0, VK_WHOLE_SIZE};
        r->vkFlushMappedMemoryRanges(t->device, 1, &mr);
    }
    VkBufferDeviceAddressInfo da = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, l->buf};
    l->va = r->vkGetBufferDeviceAddress(t->device, &da);
    if (!l->va) goto fail;
    l->cnt = p;
    return 1;
fail:
    if (p) r->vkUnmapMemory(t->device, l->mem);
    if (l->buf) r->vkDestroyBuffer(t->device, l->buf, NULL);
    if (l->mem) r->vkFreeMemory(t->device, l->mem, NULL);
    l->buf = VK_NULL_HANDLE, l->mem = VK_NULL_HANDLE;
    return -1;
}

static void read_counts(vkb_lowva *l, uint32_t *v)
{
    if (!l->coherent && l->t->real.vkInvalidateMappedMemoryRanges) {
        VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, l->mem, 0, VK_WHOLE_SIZE};
        l->t->real.vkInvalidateMappedMemoryRanges(l->t->device, 1, &mr);
    }
    for (unsigned i = 0; i < SLOTS; i++) v[i] = __atomic_load_n(&l->cnt[i], __ATOMIC_RELAXED);
}

/* "N (module h-X, M; ...)" of the counts d[], biggest first; returns N */
static uint64_t say_modules(vkb_lowva *l, const uint32_t *d, unsigned n, char *b, size_t cap)
{
    uint64_t sum = 0;
    unsigned idx[SLOTS], k = 0;
    for (unsigned i = 0; i < n; i++)
        if (d[i]) sum += d[i], idx[k++] = i;
    for (unsigned a = 0; a < k; a++) /* selection of the biggest SHOWN */
        for (unsigned c = a + 1; c < k && a < SHOWN; c++)
            if (d[idx[c]] > d[idx[a]]) {
                unsigned x = idx[a];
                idx[a] = idx[c], idx[c] = x;
            }
    size_t o = (size_t)snprintf(b, cap, "%llu", (unsigned long long)sum);
    for (unsigned a = 0; a < k && a < SHOWN && o < cap; a++) {
        if (idx[a]) o += (size_t)snprintf(b + o, cap - o, "%smodule h-%016llx, %u", a ? "; " : " (", (unsigned long long)l->hash[idx[a]], d[idx[a]]);
        else o += (size_t)snprintf(b + o, cap - o, "%smodules past the table, %u", a ? "; " : " (", d[idx[a]]);
    }
    if (k > SHOWN && o < cap) o += (size_t)snprintf(b + o, cap - o, "; %u more module(s)", k - SHOWN);
    if (k && o < cap) snprintf(b + o, cap - o, ")");
    return sum;
}

static void period_line(vkb_lowva *l)
{
    uint32_t v[SLOTS], d[SLOTS];
    char b[1024], lt[32];
    read_counts(l, v);
    int any = 0;
    for (unsigned i = 0; i < SLOTS; i++) {
        d[i] = v[i] - l->told[i];
        any |= d[i] != 0;
        l->told[i] = v[i];
    }
    if (!any) return;
    say_modules(l, d, l->nslots, b, sizeof(b));
    VKB_INFO("device %u: raw-address writes below %s (last %u s, %s): %s", l->t->id, limit_text(l, lt, sizeof(lt)), l->period_s,
             l->guard ? "guard: skipped" : "count: done anyway", b);
}

static void *watch(void *arg)
{
    vkb_lowva *l = arg;
    pthread_mutex_lock(&l->lock);
    while (!l->stop) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += l->period_s;
        while (!l->stop && pthread_cond_timedwait(&l->cond, &l->lock, &ts) == 0) {
        }
        if (l->stop) break;
        period_line(l);
    }
    pthread_mutex_unlock(&l->lock);
    return NULL;
}

vkb_lowva *vkb_lowva_create(vkb_srv_table *t)
{
    const char *env = vkb_srv_env("VKBRIDGE_RE8VA");
    if (!env || !*env || !strcmp(env, "0") || !strcasecmp(env, "off")) return NULL;
    int guard = !strcasecmp(env, "guard");
    if (!guard && strcasecmp(env, "count")) {
        VKB_WARN("device %u: VKBRIDGE_RE8VA=%s is neither count nor guard: off", t->id, env);
        return NULL;
    }
    vkb_lowva *l = calloc(1, sizeof(*l));
    if (!l) return NULL;
    l->t = t;
    l->guard = guard;
    const char *lim = vkb_srv_env("VKBRIDGE_RE8VA_LIMIT"), *per = vkb_srv_env("VKBRIDGE_RE8VA_PERIOD_S");
    l->limit = lim && *lim ? strtoull(lim, NULL, 0) : 0x100000ull;
    l->period_s = per && *per && atoi(per) > 0 ? (unsigned)atoi(per) : 10;
    VkPhysicalDeviceFeatures pf;
    memset(&pf, 0, sizeof(pf));
    if (t->real.vkGetPhysicalDeviceFeatures) t->real.vkGetPhysicalDeviceFeatures(t->physical, &pf);
    l->int64 = pf.shaderInt64 != 0;
    l->nslots = 1;
    pthread_mutex_init(&l->lock, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&l->cond, &ca);
    pthread_condattr_destroy(&ca);
    char lt[32];
    VKB_INFO("device %u: re8va %s (VKBRIDGE_RE8VA=%s): writes through raw device addresses below %s %s, counted per module (a line every "
             "%u s while they change)%s",
             t->id, guard ? "guard" : "count", env, limit_text(l, lt, sizeof(lt)), guard ? "skipped" : "done anyway", l->period_s,
             l->int64 ? "" : "; no shaderInt64: only modules with 64-bit integers of their own are tested");
    return l;
}

uint32_t *vkb_lowva_rewrite(vkb_lowva *l, const uint32_t *code, size_t size, uint64_t app_hash, size_t *out_size)
{
    if (!l || !vkb_spv_lowva_writes(code, size)) return NULL;
    pthread_mutex_lock(&l->lock);
    if (!l->made) {
        l->made = make_buffer(l);
        if (l->made < 0)
            VKB_WARN("device %u: re8va: the counter buffer could not be made (no buffer device address?): no module tested", l->t->id);
        else
            VKB_INFO("device %u: re8va: counters at device address 0x%llx (%u slots)", l->t->id, (unsigned long long)l->va, SLOTS);
    }
    if (l->made < 0) {
        pthread_mutex_unlock(&l->lock);
        return NULL;
    }
    unsigned slot = 0;
    for (unsigned i = 1; i < l->nslots; i++)
        if (l->hash[i] == app_hash) slot = i;
    if (!slot && l->nslots < SLOTS) slot = l->nslots++, l->hash[slot] = app_hash;
    if (!l->thread_on && pthread_create(&l->thread, NULL, watch, l) == 0) l->thread_on = 1;
    pthread_mutex_unlock(&l->lock);
    uint32_t *out = NULL;
    vkb_lowva_stats st;
    const char *why = NULL;
    int r = vkb_spv_lowva(code, size, l->va + 4ull * slot, l->limit, l->guard, l->int64, &out, out_size, &st, &why);
    if (r <= 0) {
        if (r < 0) {
            unsigned long n = __atomic_fetch_add(&l->refused, 1, __ATOMIC_RELAXED);
            if (n < 8) VKB_WARN("device %u: re8va: module h-%016llx left as it is (%s)", l->t->id, (unsigned long long)app_hash, why);
        }
        return NULL;
    }
    __atomic_add_fetch(&l->modules, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&l->stores, st.stores, __ATOMIC_RELAXED);
    __atomic_add_fetch(&l->atomics, st.atomics, __ATOMIC_RELAXED);
    __atomic_add_fetch(&l->copies, st.copies, __ATOMIC_RELAXED);
    __atomic_add_fetch(&l->left, st.left, __ATOMIC_RELAXED);
    if (__atomic_fetch_add(&l->named, 1, __ATOMIC_RELAXED) < 64)
        VKB_INFO("device %u: re8va: module h-%016llx: %u store(s), %u atomic(s), %u copy(ies) tested, %u left (in loop headers); slot %u",
                 l->t->id, (unsigned long long)app_hash, st.stores, st.atomics, st.copies, st.left, slot);
    return out;
}

void vkb_lowva_destroy(vkb_lowva *l)
{
    if (!l) return;
    if (l->thread_on) {
        pthread_mutex_lock(&l->lock);
        l->stop = 1;
        pthread_cond_broadcast(&l->cond);
        pthread_mutex_unlock(&l->lock);
        pthread_join(l->thread, NULL);
    }
    vkb_srv_table *t = l->t;
    char b[1024], lt[32];
    if (l->made > 0) {
        uint32_t v[SLOTS];
        read_counts(l, v);
        say_modules(l, v, l->nslots, b, sizeof(b));
    } else {
        snprintf(b, sizeof(b), "none counted (no counter buffer)");
    }
    VKB_INFO("device %u: re8va %s: raw-address writes below %s in all: %s; %lu module(s) tested (%lu store(s), %lu atomic(s), %lu "
             "copy(ies)), %lu write(s) left in loop headers, %lu module(s) not rewritten",
             t->id, l->guard ? "guard" : "count", limit_text(l, lt, sizeof(lt)), b, l->modules, l->stores, l->atomics, l->copies, l->left,
             l->refused);
    if (l->made > 0) {
        t->real.vkUnmapMemory(t->device, l->mem);
        t->real.vkDestroyBuffer(t->device, l->buf, NULL);
        t->real.vkFreeMemory(t->device, l->mem, NULL);
    }
    pthread_cond_destroy(&l->cond);
    pthread_mutex_destroy(&l->lock);
    free(l);
}
