/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * vkbQueryAhead: a late query pool's read, sent with no reply (client/query.c ahead_send, VKBRIDGE_QUERY_AHEAD=1, off by default).
 * device, pool (u64), first, count (u32), memory (u64: the client's query-mirror slab), offset (u64: bytes, query first's answer
 * slot in it), then count u32 gens (0 = not wanted). Run in the process's order of requests (after the host resets the client
 * queued before it), so every query of the range is initialized when it is read. One vkGetQueryPoolResults of the range (64-bit,
 * availability, no WAIT: never a wait here); for each available wanted query its slot {gen, value} is written by the CPU: gen 0,
 * the value, then the gen (release) - a seqlock the client reads between two loads of the gen, and takes only for the query's
 * current use (its gen now). The GPU never writes these slots (the mirror's value[] words are a separate range).
 *
 * Why: Ghostrunner on a Mali-G925 tablet (12-10, query batch on): UE4's render thread still waited 3.0-3.8 s of every 10 s on
 * 10-23k late-pool reads that went to the server one round trip each (0.33 ms a call, the handler 8 us of it).
 * A request whose memory has no server CPU view or whose range is out of the memory is refused and logged once; the client's reads then stay not ready in the mirror until its own rules ask the server.
 */
#include "vkb_server.h"
#include "gen/vkb_gen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define QA_MAX 512u /* the client sends at most a 256-query block plus 16 */

static uint64_t qa_reads, qa_written, qa_refused;

void vkb_sv_vkbQueryAhead(vkb_srv_call *c)
{
    VkDevice device = (VkDevice)(uintptr_t)vkb_dec_u64(&c->d);
    VkQueryPool pool = (VkQueryPool)(uintptr_t)vkb_dec_u64(&c->d);
    uint32_t first = vkb_dec_u32(&c->d), n = vkb_dec_u32(&c->d);
    VkDeviceMemory mem = (VkDeviceMemory)(uintptr_t)vkb_dec_u64(&c->d);
    uint64_t off = vkb_dec_u64(&c->d);
    vkb_srv_table *t = c->table;
    if (c->d.err || !t || !t->is_device || t->device != device || !pool || !n || n > QA_MAX) {
        vkb_srv_bad_message(c);
        return;
    }
    uint32_t gen[QA_MAX];
    for (uint32_t i = 0; i < n; i++) gen[i] = vkb_dec_u32(&c->d);
    if (c->d.err) {
        vkb_srv_bad_message(c);
        return;
    }
    VkDeviceSize size = 0;
    int driver_map = 0;
    uint8_t *base = vkb_mem_cpu_view(t, mem, &size, NULL, &driver_map);
    /* The server's own mapping is the same memory the client maps (host tests: the driver's allocation exported; devices: shared
     * pages or the same): the client puts the slab only in a type the memory self-test found coherent from both sides
     * (info.coherent_types, client/query.c slab_make), so plain CPU stores here are what the client reads. */
    (void)driver_map;
    if (!base || off > size || (uint64_t)n * 16 > size - off) {
        if (__atomic_fetch_add(&qa_refused, 1, __ATOMIC_RELAXED) == 0)
            VKB_WARN("query ahead: device %u: a read sent ahead names memory the server cannot write (%s, offset %llu, %u "
                     "queries, size %llu): refused (logged once)", t->id, base ? "out of range" : "no CPU view",
                     (unsigned long long)off, n, (unsigned long long)size);
        return;
    }
    const vkb_dispatch *dt = c->dt;
    uint64_t tmp[2 * QA_MAX];
    VkResult r = dt->vkGetQueryPoolResults(device, pool, first, n, (size_t)n * 16, tmp, 16,
                                           VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    uint64_t reads = __atomic_add_fetch(&qa_reads, 1, __ATOMIC_RELAXED);
    if (reads == 1) VKB_INFO("query ahead: device %u: first late-pool read sent ahead by the client (no reply)", t->id);
    if (r != VK_SUCCESS && r != VK_NOT_READY) return;
    uint64_t *slot = (uint64_t *)(base + off);
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!gen[i] || !tmp[2 * i + 1]) continue;
        uint64_t *a = slot + 2 * (size_t)i;
        if (__atomic_load_n(&a[0], __ATOMIC_RELAXED) == gen[i]) continue; /* already written for this use: the value is final */
        __atomic_store_n(&a[0], 0, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&a[1], tmp[2 * i], __ATOMIC_RELAXED);
        __atomic_store_n(&a[0], (uint64_t)gen[i], __ATOMIC_RELEASE);
        w++;
    }
    uint64_t total = __atomic_add_fetch(&qa_written, w, __ATOMIC_RELAXED);
    if ((reads & (reads - 1)) == 0 && reads >= 1024)
        VKB_INFO("query ahead: device %u: %llu reads sent ahead so far, %llu answers written", t->id, (unsigned long long)reads,
                 (unsigned long long)total);
}
