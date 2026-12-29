/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The driver's own GPU memory, by what it is for (VK_EXT_device_memory_report).
 *
 * On Mali every page the GPU owns counts in the owner's RSS (RssFile), and the server's `mem:` line
 * tracks every VkDeviceMemory its clients and its own layers allocate ("live"). At the kills of the
 * low-memory family the server's RssFile was far above what it tracks, and what the rest is was not
 * known ( section 8): RssFile minus the "plain" class at the last line was
 * 1133 MB in  (Mali-G720, Spider-Man, 3110 MB plain) and 1689-2007 MB in  (Mali-G1-Ultra,
 * Gas Station Simulator, 3070 MB plain), against 60-155 MB before the game started; dma-heap and
 * exported memory grew by about 0.4 and 0.3 GB of that. The driver's command pools, descriptor pools,
 * pipelines (shader code), query pools and internal images all live in GPU memory the app never
 * allocated, and Mali's drivers list VK_EXT_device_memory_report (: "EXT_device_memory_report:2";
 * host/profiles/mali-r44..r56): the driver then calls back at each allocation and free of GPU memory,
 * internal ones included, with the Vulkan object type it is for.
 *
 * With VKBRIDGE_MEMREPORT=1, where the driver lists the extension and its deviceMemoryReport feature,
 * every device the server makes gets a callback that sums the driver's allocations per kind (the object type), and the `mem:`
 * line ends with them: "driver memory D MB of it the app's G MB | cmd ... desc ... pipe ... query ...
 * image ... device ... other ..., imported I MB, failed F" (only on lines of a server where a device
 * has it on). The callback only counts (a lock and a small table: no Vulkan call, as the extension
 * requires); nothing the app or the driver does changes. The app never sees the extension (codegen
 * leaves it out). Off by default: what the callback costs on a device (one locked table insert per
 * driver allocation) is not measured yet. Unset or 0, nothing is chained and nothing is asked of the
 * driver; with 1 on a driver without the extension (or its feature) one line says so and nothing
 * else changes. A vkCreateDevice that refuses it is made again without it.
 *
 * Restored from the 11-11 MEMFAM work (lost before it was committed), ported, and made opt-in.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MR_MEM, MR_CMD, MR_DESC, MR_PIPE, MR_QUERY, MR_IMAGE, MR_DEVICE, MR_OTHER, MR_N };
static const char *const mr_name[MR_N] = {"app", "cmd", "desc", "pipe", "query", "image", "device", "other"};

typedef struct {
    uint64_t id;  /* memoryObjectId; 0: empty slot */
    uint64_t size;
    uint32_t dev; /* the device's key */
    uint8_t kind; /* MR_*, or MR_N for an import */
    uint8_t dead; /* tombstone */
} mr_entry;

static struct {
    pthread_mutex_t lock;
    mr_entry *tab;
    uint32_t cap, used, dead; /* slots, live entries, tombstones */
    int64_t bytes[MR_N + 1], n[MR_N + 1]; /* [MR_N]: imported */
    uint64_t failed, failed_bytes;
    uint32_t next_key;
    int on; /* a device has the report */
} mr = {PTHREAD_MUTEX_INITIALIZER};

static int kind_of(VkObjectType t)
{
    switch (t) {
    case VK_OBJECT_TYPE_DEVICE_MEMORY: return MR_MEM;
    case VK_OBJECT_TYPE_COMMAND_POOL: case VK_OBJECT_TYPE_COMMAND_BUFFER: return MR_CMD;
    case VK_OBJECT_TYPE_DESCRIPTOR_POOL: case VK_OBJECT_TYPE_DESCRIPTOR_SET: case VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT:
    case VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE: return MR_DESC;
    case VK_OBJECT_TYPE_PIPELINE: case VK_OBJECT_TYPE_PIPELINE_CACHE: case VK_OBJECT_TYPE_SHADER_MODULE:
    case VK_OBJECT_TYPE_PIPELINE_LAYOUT: case VK_OBJECT_TYPE_RENDER_PASS: case VK_OBJECT_TYPE_FRAMEBUFFER: return MR_PIPE;
    case VK_OBJECT_TYPE_QUERY_POOL: return MR_QUERY;
    case VK_OBJECT_TYPE_IMAGE: case VK_OBJECT_TYPE_IMAGE_VIEW: case VK_OBJECT_TYPE_BUFFER: case VK_OBJECT_TYPE_BUFFER_VIEW:
    case VK_OBJECT_TYPE_SAMPLER: case VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION: return MR_IMAGE;
    case VK_OBJECT_TYPE_DEVICE: case VK_OBJECT_TYPE_QUEUE: case VK_OBJECT_TYPE_FENCE: case VK_OBJECT_TYPE_SEMAPHORE:
    case VK_OBJECT_TYPE_EVENT: case VK_OBJECT_TYPE_SWAPCHAIN_KHR: return MR_DEVICE;
    default: return MR_OTHER;
    }
}

static uint32_t slot_hash(uint64_t id, uint32_t dev)
{
    uint64_t v = id ^ ((uint64_t)dev << 48);
    v ^= v >> 31;
    v *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(v >> 32);
}

/* Under mr.lock. The slot of (id, dev), or the empty/tombstone slot it would go in when absent (found: 0). */
static mr_entry *slot_find(uint64_t id, uint32_t dev, int *found)
{
    *found = 0;
    if (!mr.cap) return NULL;
    mr_entry *tomb = NULL;
    for (uint32_t i = slot_hash(id, dev) & (mr.cap - 1), k = 0; k < mr.cap; k++, i = (i + 1) & (mr.cap - 1)) {
        mr_entry *e = &mr.tab[i];
        if (!e->id && !e->dead) return tomb ? tomb : e;
        if (e->dead) {
            if (!tomb) tomb = e;
        } else if (e->id == id && e->dev == dev) {
            *found = 1;
            return e;
        }
    }
    return tomb;
}

/* Under mr.lock: room for one more (rehashes without the tombstones). 0 when there is no memory for it. */
static int grow(void)
{
    if (mr.cap && (mr.used + mr.dead + 1) * 4 < mr.cap * 3) return 1;
    uint32_t cap = mr.cap ? mr.cap : 1024;
    while ((mr.used + 1) * 2 >= cap) cap *= 2;
    mr_entry *old = mr.tab, *nt = calloc(cap, sizeof(*nt));
    uint32_t ocap = mr.cap;
    if (!nt) return 0;
    mr.tab = nt, mr.cap = cap, mr.dead = 0;
    for (uint32_t i = 0; i < ocap; i++)
        if (old[i].id && !old[i].dead) {
            int f;
            *slot_find(old[i].id, old[i].dev, &f) = old[i];
        }
    free(old);
    return 1;
}

static void VKAPI_PTR mr_callback(const VkDeviceMemoryReportCallbackDataEXT *d, void *user)
{
    uint32_t dev = (uint32_t)(uintptr_t)user;
    if (!d) return;
    pthread_mutex_lock(&mr.lock);
    switch (d->type) {
    case VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_ALLOCATE_EXT:
    case VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_IMPORT_EXT: {
        int kind = d->type == VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_IMPORT_EXT ? MR_N : kind_of(d->objectType), f;
        if (!d->memoryObjectId || !grow()) break;
        mr_entry *e = slot_find(d->memoryObjectId, dev, &f);
        if (!e) break;
        if (f) { /* the same id again (not expected): the newer size counts */
            mr.bytes[e->kind] -= (int64_t)e->size, mr.n[e->kind]--;
        } else {
            if (e->dead) mr.dead--;
            mr.used++;
        }
        *e = (mr_entry){d->memoryObjectId, d->size, dev, (uint8_t)kind, 0};
        mr.bytes[kind] += (int64_t)d->size, mr.n[kind]++;
        break;
    }
    case VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_FREE_EXT:
    case VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_UNIMPORT_EXT: {
        int f;
        mr_entry *e = slot_find(d->memoryObjectId, dev, &f);
        if (!f) break; /* size is undefined on a free: an id never seen is not counted */
        mr.bytes[e->kind] -= (int64_t)e->size, mr.n[e->kind]--;
        e->id = 0, e->dead = 1;
        mr.used--, mr.dead++;
        break;
    }
    case VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_ALLOCATION_FAILED_EXT:
        mr.failed++, mr.failed_bytes += d->size;
        break;
    default: break;
    }
    pthread_mutex_unlock(&mr.lock);
}

/* VKBRIDGE_MEMREPORT=1 (off by default) */
int vkb_memreport_wanted(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_MEMREPORT");
    return v && *v && strcmp(v, "0") != 0;
}

/* At vkCreateDevice. driver_has: 1 the driver lists the extension and its deviceMemoryReport feature, -1 it lists the
 * extension without the feature, 0 it does not list it. Chains the callback (cb, then feat, then the old *pnext) and
 * returns the device's key; 0 when the switch is off or the driver cannot (said once per server when the switch is on). */
uint32_t vkb_memreport_chain(int driver_has, VkPhysicalDeviceDeviceMemoryReportFeaturesEXT *feat, VkDeviceDeviceMemoryReportCreateInfoEXT *cb,
                             const void **pnext)
{
    if (!vkb_memreport_wanted()) return 0;
    if (driver_has != 1 || !feat || !cb) {
        static int said;
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
            VKB_INFO("memory report: VKBRIDGE_MEMREPORT=1, but the driver %s: nothing asked for, nothing changed",
                     driver_has == -1 ? "lists VK_EXT_device_memory_report without its deviceMemoryReport feature"
                                      : "does not list VK_EXT_device_memory_report");
        return 0;
    }
    pthread_mutex_lock(&mr.lock);
    uint32_t key = ++mr.next_key;
    if (!key) key = ++mr.next_key;
    pthread_mutex_unlock(&mr.lock);
    memset(feat, 0, sizeof(*feat));
    feat->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_MEMORY_REPORT_FEATURES_EXT;
    feat->deviceMemoryReport = VK_TRUE;
    memset(cb, 0, sizeof(*cb));
    cb->sType = VK_STRUCTURE_TYPE_DEVICE_DEVICE_MEMORY_REPORT_CREATE_INFO_EXT;
    cb->pfnUserCallback = mr_callback;
    cb->pUserData = (void *)(uintptr_t)key;
    cb->pNext = feat;
    feat->pNext = (void *)*pnext;
    *pnext = cb;
    return key;
}

void vkb_memreport_device_made(uint32_t key)
{
    if (!key) return;
    pthread_mutex_lock(&mr.lock);
    int first = !mr.on;
    mr.on = 1;
    pthread_mutex_unlock(&mr.lock);
    if (first)
        VKB_INFO("memory report: the driver tells the server about its own GPU memory (VK_EXT_device_memory_report), summed by kind "
                 "at the end of the mem: lines (VKBRIDGE_MEMREPORT=1; off by default)");
}

/* After the driver's vkDestroyDevice (or a create that failed): what it did not report freed goes. */
void vkb_memreport_device_gone(uint32_t key)
{
    if (!key) return;
    pthread_mutex_lock(&mr.lock);
    int64_t left = 0, nleft = 0;
    for (uint32_t i = 0; i < mr.cap; i++) {
        mr_entry *e = &mr.tab[i];
        if (e->id && !e->dead && e->dev == key) {
            mr.bytes[e->kind] -= (int64_t)e->size, mr.n[e->kind]--;
            left += (int64_t)e->size, nleft++;
            e->id = 0, e->dead = 1;
            mr.used--, mr.dead++;
        }
    }
    pthread_mutex_unlock(&mr.lock);
    if (nleft)
        VKB_INFO("memory report: %lld allocation(s), %lld KB, not reported freed by the device's end (dropped from the counts)",
                 (long long)nleft, (long long)(left >> 10));
}

#define MRB(x) ((long long)((x) >> 20))

/* The `mem:` line's ending, "" when no device has the report. *internal: the driver's own (not the app's VkDeviceMemory), bytes. */
int vkb_memreport_line(char *out, size_t size, int64_t *internal)
{
    if (size) out[0] = 0;
    if (internal) *internal = 0;
    pthread_mutex_lock(&mr.lock);
    if (!mr.on) {
        pthread_mutex_unlock(&mr.lock);
        return 0;
    }
    int64_t all = 0;
    for (int i = 0; i < MR_N; i++) all += mr.bytes[i];
    int64_t own = all - mr.bytes[MR_MEM];
    size_t n = 0;
#define ADDM(...) n += (size_t)snprintf(out + n, n < size ? size - n : 0, __VA_ARGS__)
    ADDM(" | driver memory %lldM, the app's %lldM/%lld, the driver's own %lldM:", MRB(all), MRB(mr.bytes[MR_MEM]), (long long)mr.n[MR_MEM], MRB(own));
    for (int i = MR_CMD; i < MR_N; i++)
        if (mr.n[i]) ADDM(" %s %lldM/%lld", mr_name[i], MRB(mr.bytes[i]), (long long)mr.n[i]);
    ADDM(", imported %lldM/%lld, failed %llu (%lldM)", MRB(mr.bytes[MR_N]), (long long)mr.n[MR_N], (unsigned long long)mr.failed, MRB((int64_t)mr.failed_bytes));
#undef ADDM
    if (internal) *internal = own;
    pthread_mutex_unlock(&mr.lock);
    return 1;
}
