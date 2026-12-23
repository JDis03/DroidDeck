/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * VKBRIDGE_SSBO_ALIGN: a lower minStorageBufferOffsetAlignment for the clients, where the driver was seen to honour it.
 *
 * Mali reports minStorageBufferOffsetAlignment 64. DXVK (dxvk_device.cpp determineShaderOptions, dxvk_shader_ir.cpp:
 * useTypedForRaw = a > 16, useTypedForStructured = a > 4, minStructureAlignment = a) then compiles every raw buffer and
 * every structured buffer whose stride is not a multiple of 64 as an R32 texel buffer: one 2-cycle texel fetch per dword
 * on Mali instead of merged storage-buffer loads (NieR's light culling: malioc LS 38 -> 27 with storage buffers). With 16
 * reported, raw buffers and structured buffers with stride % 16 == 0 stay storage buffers - and DXVK binds them at
 * slice offset + FirstElement * stride: multiples of 16 that need not be multiples of 64, which the driver's limit does
 * not allow. Once DXVK has compiled its shaders (at vkCreateDevice, from the limit) nothing can take that back, so the
 * lower value is reported only where the hardware was seen to honour such offsets: the startup probe ssbo_align
 * (server_probe.c) binds storage buffers at 16-, 32- and 48-byte (and 4-, 8-, 12-byte) offsets past a 256-byte boundary in
 * every way the bridge passes them on (a descriptor set write, an update template, a push descriptor, a dynamic offset),
 * with reads, writes, an atomic, the array length, nothing written outside the range and robust reads past it giving 0.
 * Descriptor offsets then reach the driver as the app gave them (no work on the frame path for correctness). Alternatives
 * were shader rebasing, aliased buffers and shadow copies.
 *
 * The switch, VKBRIDGE_SSBO_ALIGN=<4|8|16|32> (unset or 0: off; the environment, <cache dir>/env or a game's preset):
 *   - off: nothing of this file is installed; the driver's value goes to the clients as before.
 *   - on: the clients' vkGetPhysicalDeviceProperties(2) answer max(asked, what the probe proved: 16, or 4 when its
 *     4-byte case passed too) where that is below the driver's value and the probe passed on this driver build; else the
 *     driver's value, and one line says why ("the ssbo_align probe has not run", "did not pass (fail: ...)"). Decided once
 *     per instance at its first query (a probe that ends later changes the next process, never a running one).
 *     The bridge's own users of the limit (BC emulation, polygon emulation) read the driver's.
 *   - with the lower value in force on a device: storage buffers the app binds at offsets the driver's value does not
 *     allow are counted (set writes, templates, push descriptors, dynamic offsets; and those not even aligned to ours):
 *     "ssbo align: device N: ... in the last 10 s" when the counts moved (at most every 10 s, only after such a bind) and
 *     "... over its life" at vkDestroyDevice. Counting is lock-free (atomics only on such a bind; template and layout
 *     records in a bounded lock-free table: a lookup that misses counts nothing).
 *
 * Test seams (host; the server's environment): VKBRIDGE_TEST_SSBO_DRIVER_ALIGN=64 - the driver's value as everything
 * above it sees it, the instance's own table included (lavapipe says 16: the clients get 64 with the switch off too, as on Mali); VKBRIDGE_TEST_SSBO_ALIGN_IMITATE=<g>
 * (server_probe.c) - the probe's binds land at the offset rounded down to g. host/ssbo16_test.sh.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ the switch and the seams */

/* 0: off or not a power of two in 4..256 */
static uint32_t parse_align(const char *v)
{
    if (!v || !*v) return 0;
    char *end = NULL;
    unsigned long a = strtoul(v, &end, 10);
    if (!end || *end || a < 4 || a > 256 || (a & (a - 1))) return 0;
    return (uint32_t)a;
}

uint32_t vkb_ssbo_test_driver_align(void)
{
    uint32_t a = parse_align(getenv("VKBRIDGE_TEST_SSBO_DRIVER_ALIGN"));
    return a;
}

uint32_t vkb_ssbo_driver_align(uint32_t real)
{
    uint32_t s = vkb_ssbo_test_driver_align();
    return s > real ? s : real;
}

/* Asked server-wide (the environment, <cache dir>/env) or in any game's preset file: the probe runs then. */
int vkb_ssbo_wanted_anywhere(void)
{
    if (parse_align(vkb_srv_env_global("VKBRIDGE_SSBO_ALIGN"))) return 1;
    const char *dir = vkb_pcache_dir();
    if (!dir) return 0;
    char path[700];
    snprintf(path, sizeof(path), "%s/presets", dir);
    DIR *d = opendir(path);
    if (!d) return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".env")) continue;
        char f[1000];
        snprintf(f, sizeof(f), "%s/%s", path, e->d_name);
        FILE *fp = fopen(f, "r");
        if (!fp) continue;
        char line[256];
        while (!found && fgets(line, sizeof(line), fp)) {
            const char *k = "VKBRIDGE_SSBO_ALIGN=";
            if (strncmp(line, k, strlen(k))) continue;
            char *v = line + strlen(k);
            v[strcspn(v, "\r\n \t#")] = 0;
            found = parse_align(v) != 0;
        }
        fclose(fp);
    }
    closedir(d);
    return found;
}

/* ------------------------------------------------------------------ the instance: what the clients are shown */

typedef struct vkb_ssbo_inst {
    uint32_t asked;          /* VKBRIDGE_SSBO_ALIGN; 0: only the seam is installed */
    char src[48];            /* where it came from */
    PFN_vkGetPhysicalDeviceProperties seam_p1, p1;   /* beneath the seam, beneath the switch */
    PFN_vkGetPhysicalDeviceProperties2 seam_p2, p2;
    int latched;             /* atomic: 0 until the first query, then 1 + the probe's state then (-1, 0, 1) */
    uint32_t failed;         /* the probe's failed cases then */
    char why[VKB_SSBO_DETAIL];
    int told;                /* atomic: the line said */
    VkPhysicalDevice pd;     /* the last physical device it was lowered for, and the values (vkb_ssbo_device_init) */
    uint32_t drv, ours;
} vkb_ssbo_inst;

static vkb_ssbo_inst *inst_of(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->is_device) t = t->parent;
    return t ? t->ssbo_inst : NULL;
}

/* The driver's queries beneath the seam: the same for every instance (a server thread without a table calls them too) */
static PFN_vkGetPhysicalDeviceProperties seam_g1;
static PFN_vkGetPhysicalDeviceProperties2 seam_g2;

static VKAPI_ATTR void VKAPI_CALL seam_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p)
{
    vkb_ssbo_inst *s = inst_of();
    PFN_vkGetPhysicalDeviceProperties f = s && s->seam_p1 ? s->seam_p1 : __atomic_load_n(&seam_g1, __ATOMIC_ACQUIRE);
    if (!f) return;
    f(pd, p);
    p->limits.minStorageBufferOffsetAlignment = vkb_ssbo_driver_align((uint32_t)p->limits.minStorageBufferOffsetAlignment);
}

static VKAPI_ATTR void VKAPI_CALL seam_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p)
{
    vkb_ssbo_inst *s = inst_of();
    PFN_vkGetPhysicalDeviceProperties2 f = s && s->seam_p2 ? s->seam_p2 : __atomic_load_n(&seam_g2, __ATOMIC_ACQUIRE);
    if (!f) return;
    f(pd, p);
    VkPhysicalDeviceLimits *l = &p->properties.limits;
    l->minStorageBufferOffsetAlignment = vkb_ssbo_driver_align((uint32_t)l->minStorageBufferOffsetAlignment);
}

/* The value to report for a driver value drv: lower than drv, or 0 (keep drv; why says why) */
static uint32_t decide(vkb_srv_table *t, vkb_ssbo_inst *s, uint32_t drv)
{
    if (s->asked >= drv) return 0;
    int l = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
    if (!l) {
        /* the first query: the probe's state now holds for this instance */
        char detail[VKB_SSBO_DETAIL];
        uint32_t failed = 0;
        int st = vkb_probe_ssbo_align(&failed, detail, sizeof(detail));
        pthread_mutex_lock(&t->lock);
        if (!s->latched) {
            s->failed = failed;
            snprintf(s->why, sizeof(s->why), "%s", detail);
            __atomic_store_n(&s->latched, st + 2, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&t->lock);
        l = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
    }
    if (l != 3) return 0;
    uint32_t proved = (s->failed & VKB_SSBO_CASE_SET4) ? 16u : 4u;
    uint32_t v = s->asked > proved ? s->asked : proved;
    return v < drv ? v : 0;
}

static void lower(vkb_srv_table *t, VkPhysicalDevice pd, VkPhysicalDeviceLimits *l)
{
    vkb_ssbo_inst *s = t->ssbo_inst;
    uint32_t drv = (uint32_t)l->minStorageBufferOffsetAlignment;
    uint32_t v = decide(t, s, drv);
    if (v) {
        l->minStorageBufferOffsetAlignment = v;
        s->pd = pd, s->drv = drv;
        __atomic_store_n(&s->ours, v, __ATOMIC_RELEASE);
    }
    if (__atomic_exchange_n(&s->told, 1, __ATOMIC_ACQ_REL)) return;
    if (v)
        VKB_INFO("ssbo align: minStorageBufferOffsetAlignment %u reported (the driver's %u; VKBRIDGE_SSBO_ALIGN=%u from %s; the ssbo_align "
                 "probe passed: %s): DXVK keeps raw and structured buffers as storage buffers",
                 v, drv, s->asked, s->src, s->why);
    else if (s->asked >= drv)
        VKB_INFO("ssbo align: VKBRIDGE_SSBO_ALIGN=%u from %s: the driver's %u is not larger; nothing changed", s->asked, s->src, drv);
    else {
        int l2 = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
        if (l2 == 3)
            VKB_WARN("ssbo align: VKBRIDGE_SSBO_ALIGN=%u asked, the driver's %u kept: the ssbo_align probe proved only 16-byte offsets (%s)",
                     s->asked, drv, s->why);
        else
            VKB_WARN("ssbo align: VKBRIDGE_SSBO_ALIGN=%u asked, the driver's %u kept: the ssbo_align probe %s (%s); it runs at the server's "
                     "start when the switch is in the environment, <cache dir>/env or a preset file, and its result is kept per driver build",
                     s->asked, drv, l2 == 2 ? "has not run" : "did not pass", s->why);
    }
}

static VKAPI_ATTR void VKAPI_CALL ssbo_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->is_device) t = t->parent;
    if (!t || !t->ssbo_inst || !t->ssbo_inst->p1) return;
    t->ssbo_inst->p1(pd, p);
    lower(t, pd, &p->limits);
}

static VKAPI_ATTR void VKAPI_CALL ssbo_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->is_device) t = t->parent;
    if (!t || !t->ssbo_inst || !t->ssbo_inst->p2) return;
    t->ssbo_inst->p2(pd, p);
    lower(t, pd, &p->properties.limits);
}

static vkb_ssbo_inst *inst_new(vkb_srv_table *t)
{
    if (!t->ssbo_inst) t->ssbo_inst = calloc(1, sizeof(vkb_ssbo_inst));
    return t->ssbo_inst;
}

/* Beneath every layer that answers the property queries (right after the driver's table is taken) */
void vkb_ssbo_seam_install(vkb_srv_table *t)
{
    if (!vkb_ssbo_test_driver_align()) return;
    vkb_ssbo_inst *s = inst_new(t);
    if (!s) return;
    /* in place of the driver's own (t->real): the layers that query it directly (the promotion's, the emulations') see it too */
    if (t->real.vkGetPhysicalDeviceProperties) {
        s->seam_p1 = t->real.vkGetPhysicalDeviceProperties;
        __atomic_store_n(&seam_g1, s->seam_p1, __ATOMIC_RELEASE);
        if (t->dt.vkGetPhysicalDeviceProperties == t->real.vkGetPhysicalDeviceProperties) t->dt.vkGetPhysicalDeviceProperties = seam_GetPhysicalDeviceProperties;
        t->real.vkGetPhysicalDeviceProperties = seam_GetPhysicalDeviceProperties;
    }
    if (t->real.vkGetPhysicalDeviceProperties2) {
        s->seam_p2 = t->real.vkGetPhysicalDeviceProperties2;
        __atomic_store_n(&seam_g2, s->seam_p2, __ATOMIC_RELEASE);
        if (t->dt.vkGetPhysicalDeviceProperties2 == t->real.vkGetPhysicalDeviceProperties2) t->dt.vkGetPhysicalDeviceProperties2 = seam_GetPhysicalDeviceProperties2;
        t->real.vkGetPhysicalDeviceProperties2 = seam_GetPhysicalDeviceProperties2;
    }
    VKB_INFO("ssbo align: the driver's minStorageBufferOffsetAlignment taken as at least %u (test seam VKBRIDGE_TEST_SSBO_DRIVER_ALIGN)",
             vkb_ssbo_test_driver_align());
}

/* Over every other layer's property queries (last at vkCreateInstance) */
void vkb_ssbo_instance_install(vkb_srv_table *t)
{
    int src = 0;
    const char *v = vkb_srv_env_src("VKBRIDGE_SSBO_ALIGN", &src);
    uint32_t a = parse_align(v);
    if (!a) {
        if (v && *v && strcmp(v, "0")) VKB_WARN("ssbo align: VKBRIDGE_SSBO_ALIGN=%s is not one of 4, 8, 16, 32 ... 256; off", v);
        return;
    }
    vkb_ssbo_inst *s = inst_new(t);
    if (!s) return;
    s->asked = a;
    snprintf(s->src, sizeof(s->src), "%s", vkb_env_src_name(src));
    if (t->dt.vkGetPhysicalDeviceProperties) s->p1 = t->dt.vkGetPhysicalDeviceProperties, t->dt.vkGetPhysicalDeviceProperties = ssbo_GetPhysicalDeviceProperties;
    if (t->dt.vkGetPhysicalDeviceProperties2)
        s->p2 = t->dt.vkGetPhysicalDeviceProperties2, t->dt.vkGetPhysicalDeviceProperties2 = ssbo_GetPhysicalDeviceProperties2;
}

void vkb_ssbo_instance_destroy(vkb_srv_table *t)
{
    free(t->ssbo_inst);
    t->ssbo_inst = NULL;
}

/* ------------------------------------------------------------------ the device: binds counted */

/* A bounded lock-free table of handle -> record. A record is made at the handle's creation and freed at its destruction
 * (never while in use: Vulkan's rules); readers compare keys and read the value only for their own key. */
#define SMAP_SLOTS 8192u
#define SMAP_PROBE 64u
#define SMAP_TOMB (~(uint64_t)0)

typedef struct sslot {
    uint64_t key;
    void *val;
} sslot;

static unsigned smap_h(uint64_t k) { return (unsigned)((k * 0x9e3779b97f4a7c15ull) >> 40) & (SMAP_SLOTS - 1); }

static int smap_put(sslot *m, uint64_t key, void *val)
{
    if (!key || key == SMAP_TOMB) return 0;
    unsigned h = smap_h(key);
    for (unsigned i = 0; i < SMAP_PROBE; i++) {
        sslot *s = &m[(h + i) & (SMAP_SLOTS - 1)];
        uint64_t k = __atomic_load_n(&s->key, __ATOMIC_ACQUIRE);
        if ((k == 0 || k == SMAP_TOMB) && __atomic_compare_exchange_n(&s->key, &k, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s->val, val, __ATOMIC_RELEASE);
            return 1;
        }
    }
    return 0;
}

static void *smap_get(sslot *m, uint64_t key)
{
    unsigned h = smap_h(key);
    for (unsigned i = 0; i < SMAP_PROBE; i++) {
        sslot *s = &m[(h + i) & (SMAP_SLOTS - 1)];
        uint64_t k = __atomic_load_n(&s->key, __ATOMIC_ACQUIRE);
        if (k == key) return __atomic_load_n(&s->val, __ATOMIC_ACQUIRE);
        if (!k) return NULL;
    }
    return NULL;
}

static void *smap_del(sslot *m, uint64_t key)
{
    unsigned h = smap_h(key);
    for (unsigned i = 0; i < SMAP_PROBE; i++) {
        sslot *s = &m[(h + i) & (SMAP_SLOTS - 1)];
        uint64_t k = __atomic_load_n(&s->key, __ATOMIC_ACQUIRE);
        if (k == key) {
            void *v = __atomic_exchange_n(&s->val, NULL, __ATOMIC_ACQ_REL);
            __atomic_store_n(&s->key, SMAP_TOMB, __ATOMIC_RELEASE);
            return v;
        }
        if (!k) return NULL;
    }
    return NULL;
}

static void smap_free_all(sslot *m)
{
    for (unsigned i = 0; i < SMAP_SLOTS; i++) free(m[i].val), m[i].val = NULL, m[i].key = 0;
}

/* A template's storage-buffer entries (offsets into its data as the server gets it: the client packs it) */
typedef struct tmpl_rec {
    uint32_t n;
    struct {
        uint32_t offset, stride, count;
    } e[];
} tmpl_rec;

/* A set layout's dynamic descriptors in binding order (1: storage, 0: uniform); only layouts with dynamic descriptors */
typedef struct dyn_rec {
    uint32_t n, any_storage;
    uint8_t storage[];
} dyn_rec;

/* A pipeline layout's sets' dynamic descriptors; only layouts with a dynamic storage buffer */
typedef struct pl_rec {
    uint32_t nsets;
    uint32_t first[33]; /* set i's dynamic descriptors are flags[first[i] .. first[i + 1]) */
    uint8_t flags[];
} pl_rec;

enum { K_SET, K_TMPL, K_PUSH, K_DYN, K_COUNT };
static const char *const k_name[K_COUNT] = {"sets", "templates", "pushes", "dynamic"};

typedef struct vkb_ssbo_dev {
    vkb_srv_table *t;
    uint32_t drv, ours;
    PFN_vkUpdateDescriptorSets update;
    PFN_vkUpdateDescriptorSetWithTemplate update_template;
    PFN_vkCreateDescriptorUpdateTemplate create_template;
    PFN_vkDestroyDescriptorUpdateTemplate destroy_template;
    PFN_vkCmdPushDescriptorSet push;
    PFN_vkCmdPushDescriptorSet2 push2;
    PFN_vkCmdPushDescriptorSetWithTemplate push_template;
    PFN_vkCreateDescriptorSetLayout create_dsl;
    PFN_vkDestroyDescriptorSetLayout destroy_dsl;
    PFN_vkCreatePipelineLayout create_pl;
    PFN_vkDestroyPipelineLayout destroy_pl;
    PFN_vkCmdBindDescriptorSets bind;
    PFN_vkCmdBindDescriptorSets2 bind2;
    sslot templates[SMAP_SLOTS], dsls[SMAP_SLOTS], pls[SMAP_SLOTS];
    uint64_t n[K_COUNT], below; /* atomic: binds at offsets the driver does not allow; of all of them, those not aligned to ours */
    uint64_t shown[K_COUNT], shown_below; /* the last line's (its writer only) */
    uint64_t last_ns;           /* atomic: the last line's time (0: none yet) */
    int first_told;             /* atomic */
} vkb_ssbo_dev;

static vkb_ssbo_dev *dev_of(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t ? t->ssbo_dev : NULL;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void totals(vkb_ssbo_dev *d, const char *when, uint64_t *base, uint64_t base_below)
{
    uint64_t n[K_COUNT], all = 0, below = __atomic_load_n(&d->below, __ATOMIC_RELAXED) - base_below;
    for (int k = 0; k < K_COUNT; k++) n[k] = __atomic_load_n(&d->n[k], __ATOMIC_RELAXED) - (base ? base[k] : 0), all += n[k];
    VKB_INFO("ssbo align: device %u: storage buffers bound at offsets the driver's %u does not allow, %s: %llu (%s %llu, %s %llu, %s %llu, "
             "%s %llu); not aligned to %u either: %llu",
             d->t->id, d->drv, when, (unsigned long long)all, k_name[0], (unsigned long long)n[0], k_name[1], (unsigned long long)n[1],
             k_name[2], (unsigned long long)n[2], k_name[3], (unsigned long long)n[3], d->ours, (unsigned long long)below);
}

/* A bind at offset off of kind k; cheap unless off is one the driver does not allow */
static inline void note(vkb_ssbo_dev *d, int k, VkDeviceSize off)
{
    if (!(off & (d->drv - 1))) return;
    __atomic_fetch_add(&d->n[k], 1, __ATOMIC_RELAXED);
    if (off & (d->ours - 1)) __atomic_fetch_add(&d->below, 1, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&d->first_told, 1, __ATOMIC_RELAXED))
        VKB_INFO("ssbo align: device %u: the first storage buffer bound at an offset the driver's %u does not allow: %llu (%s)", d->t->id,
                 d->drv, (unsigned long long)off, k_name[k]);
    uint64_t now = now_ns(), last = __atomic_load_n(&d->last_ns, __ATOMIC_RELAXED);
    if (!last) {
        __atomic_compare_exchange_n(&d->last_ns, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return;
    }
    if (now - last < 10000000000ull || !__atomic_compare_exchange_n(&d->last_ns, &last, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    /* this thread won the window: its line, and the counts it showed */
    uint64_t snap[K_COUNT];
    for (int i = 0; i < K_COUNT; i++) snap[i] = __atomic_load_n(&d->n[i], __ATOMIC_RELAXED);
    uint64_t snap_below = __atomic_load_n(&d->below, __ATOMIC_RELAXED);
    char when[48];
    snprintf(when, sizeof(when), "in the last %.0f s", (double)(now - last) / 1e9);
    totals(d, when, d->shown, d->shown_below);
    memcpy(d->shown, snap, sizeof(snap));
    d->shown_below = snap_below;
}

static int is_ssbo(VkDescriptorType ty) { return ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC; }

static void note_writes(vkb_ssbo_dev *d, int k, uint32_t nw, const VkWriteDescriptorSet *w)
{
    for (uint32_t i = 0; i < nw; i++)
        if (is_ssbo(w[i].descriptorType) && w[i].pBufferInfo)
            for (uint32_t j = 0; j < w[i].descriptorCount; j++) note(d, k, w[i].pBufferInfo[j].offset);
}

static void note_template(vkb_ssbo_dev *d, int k, VkDescriptorUpdateTemplate tmpl, const void *data)
{
    const tmpl_rec *r = data ? smap_get(d->templates, (uint64_t)tmpl) : NULL;
    for (uint32_t i = 0; r && i < r->n; i++)
        for (uint32_t j = 0; j < r->e[i].count; j++)
            note(d, k, ((const VkDescriptorBufferInfo *)((const uint8_t *)data + r->e[i].offset + (size_t)j * r->e[i].stride))->offset);
}

static void note_dynamic(vkb_ssbo_dev *d, VkPipelineLayout layout, uint32_t first, uint32_t count, uint32_t ndyn, const uint32_t *dyn)
{
    const pl_rec *r = ndyn && dyn ? smap_get(d->pls, (uint64_t)layout) : NULL;
    if (!r) return;
    uint32_t idx = 0;
    for (uint32_t s = first; s < first + count && s < r->nsets && idx < ndyn; s++)
        for (uint32_t j = r->first[s]; j < r->first[s + 1] && idx < ndyn; j++, idx++)
            if (r->flags[j]) note(d, K_DYN, dyn[idx]);
}

static VKAPI_ATTR void VKAPI_CALL sb_UpdateDescriptorSets(VkDevice device, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                          const VkCopyDescriptorSet *cp)
{
    vkb_ssbo_dev *d = dev_of();
    note_writes(d, K_SET, nw, w);
    d->update(device, nw, w, nc, cp);
}

static VKAPI_ATTR void VKAPI_CALL sb_UpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate tmpl,
                                                                     const void *data)
{
    vkb_ssbo_dev *d = dev_of();
    note_template(d, K_TMPL, tmpl, data);
    d->update_template(device, set, tmpl, data);
}

static VKAPI_ATTR VkResult VKAPI_CALL sb_CreateDescriptorUpdateTemplate(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                        const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
    vkb_ssbo_dev *d = dev_of();
    VkResult r = d->create_template(device, ci, a, out);
    if (r != VK_SUCCESS) return r;
    uint32_t n = 0;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; i++) n += is_ssbo(ci->pDescriptorUpdateEntries[i].descriptorType);
    if (!n) return r;
    tmpl_rec *t = malloc(sizeof(*t) + n * sizeof(t->e[0]));
    if (!t) return r;
    t->n = 0;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &ci->pDescriptorUpdateEntries[i];
        if (!is_ssbo(e->descriptorType)) continue;
        t->e[t->n].offset = (uint32_t)e->offset, t->e[t->n].stride = (uint32_t)e->stride, t->e[t->n].count = e->descriptorCount;
        t->n++;
    }
    if (!smap_put(d->templates, (uint64_t)*out, t)) free(t);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL sb_DestroyDescriptorUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate tmpl, const VkAllocationCallbacks *a)
{
    vkb_ssbo_dev *d = dev_of();
    if (tmpl) free(smap_del(d->templates, (uint64_t)tmpl));
    d->destroy_template(device, tmpl, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL sb_CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *ci,
                                                                   const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
    vkb_ssbo_dev *d = dev_of();
    VkResult r = d->create_dsl(device, ci, a, out);
    if (r != VK_SUCCESS) return r;
    uint32_t n = 0, storage = 0;
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        VkDescriptorType ty = ci->pBindings[i].descriptorType;
        if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) n += ci->pBindings[i].descriptorCount;
        storage |= ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC && ci->pBindings[i].descriptorCount;
    }
    if (!n || n > 4096) return r;
    dyn_rec *rec = malloc(sizeof(*rec) + n);
    if (!rec) return r;
    /* dynamic offsets go in binding-number order */
    rec->n = 0;
    rec->any_storage = storage;
    uint32_t prev = 0;
    int any = 0;
    for (;;) {
        const VkDescriptorSetLayoutBinding *next = NULL;
        for (uint32_t i = 0; i < ci->bindingCount; i++) {
            const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
            if ((any && b->binding <= prev) || (next && b->binding >= next->binding)) continue;
            next = b;
        }
        if (!next) break;
        prev = next->binding, any = 1;
        if (next->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || next->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
            for (uint32_t j = 0; j < next->descriptorCount; j++) rec->storage[rec->n++] = next->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    }
    if (!smap_put(d->dsls, (uint64_t)*out, rec)) free(rec);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL sb_DestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout l, const VkAllocationCallbacks *a)
{
    vkb_ssbo_dev *d = dev_of();
    if (l) free(smap_del(d->dsls, (uint64_t)l));
    d->destroy_dsl(device, l, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL sb_CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a,
                                                              VkPipelineLayout *out)
{
    vkb_ssbo_dev *d = dev_of();
    VkResult r = d->create_pl(device, ci, a, out);
    if (r != VK_SUCCESS || ci->setLayoutCount > 32) return r;
    /* only a layout with a set layout holding a dynamic storage buffer gets a record */
    uint32_t total = 0;
    int any = 0;
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) {
        const dyn_rec *s = ci->pSetLayouts[i] ? smap_get(d->dsls, (uint64_t)ci->pSetLayouts[i]) : NULL;
        if (s) total += s->n, any |= s->any_storage != 0;
    }
    if (!any) return r;
    pl_rec *p = malloc(sizeof(*p) + total);
    if (!p) return r;
    p->nsets = ci->setLayoutCount;
    uint32_t at = 0;
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) {
        p->first[i] = at;
        const dyn_rec *s = ci->pSetLayouts[i] ? smap_get(d->dsls, (uint64_t)ci->pSetLayouts[i]) : NULL;
        if (s) memcpy(p->flags + at, s->storage, s->n), at += s->n;
    }
    p->first[ci->setLayoutCount] = at;
    if (!smap_put(d->pls, (uint64_t)*out, p)) free(p);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL sb_DestroyPipelineLayout(VkDevice device, VkPipelineLayout l, const VkAllocationCallbacks *a)
{
    vkb_ssbo_dev *d = dev_of();
    if (l) free(smap_del(d->pls, (uint64_t)l));
    d->destroy_pl(device, l, a);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set,
                                                          uint32_t nw, const VkWriteDescriptorSet *w)
{
    vkb_ssbo_dev *d = dev_of();
    note_writes(d, K_PUSH, nw, w);
    d->push(cb, bp, layout, set, nw, w);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdPushDescriptorSet2(VkCommandBuffer cb, const VkPushDescriptorSetInfo *info)
{
    vkb_ssbo_dev *d = dev_of();
    note_writes(d, K_PUSH, info->descriptorWriteCount, info->pDescriptorWrites);
    d->push2(cb, info);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate tmpl, VkPipelineLayout layout,
                                                                      uint32_t set, const void *data)
{
    vkb_ssbo_dev *d = dev_of();
    note_template(d, K_PUSH, tmpl, data);
    d->push_template(cb, tmpl, layout, set, data);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first,
                                                           uint32_t count, const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
    vkb_ssbo_dev *d = dev_of();
    if (ndyn) note_dynamic(d, layout, first, count, ndyn, dyn);
    d->bind(cb, bp, layout, first, count, sets, ndyn, dyn);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info)
{
    vkb_ssbo_dev *d = dev_of();
    if (info->dynamicOffsetCount) note_dynamic(d, info->layout, info->firstSet, info->descriptorSetCount, info->dynamicOffsetCount, info->pDynamicOffsets);
    d->bind2(cb, info);
}

/* Over the layers that see descriptors (after server_bvmap.c): only where this device's instance reported a lower value
 * for this physical device */
void vkb_ssbo_device_init(vkb_srv_table *t)
{
    vkb_ssbo_inst *s = t->parent ? t->parent->ssbo_inst : NULL;
    uint32_t ours = s ? __atomic_load_n(&s->ours, __ATOMIC_ACQUIRE) : 0;
    if (!ours || s->pd != t->physical || s->drv <= ours) return;
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkUpdateDescriptorSets || !dt->vkCreateDescriptorSetLayout || !dt->vkCreatePipelineLayout || !dt->vkCmdBindDescriptorSets) return;
    vkb_ssbo_dev *d = calloc(1, sizeof(*d));
    if (!d) return;
    d->t = t;
    d->drv = s->drv;
    d->ours = ours;
    d->update = dt->vkUpdateDescriptorSets;
    dt->vkUpdateDescriptorSets = sb_UpdateDescriptorSets;
    if (dt->vkUpdateDescriptorSetWithTemplate && dt->vkCreateDescriptorUpdateTemplate && dt->vkDestroyDescriptorUpdateTemplate) {
        d->update_template = dt->vkUpdateDescriptorSetWithTemplate;
        d->create_template = dt->vkCreateDescriptorUpdateTemplate;
        d->destroy_template = dt->vkDestroyDescriptorUpdateTemplate;
        d->push_template = dt->vkCmdPushDescriptorSetWithTemplate;
        dt->vkUpdateDescriptorSetWithTemplate = sb_UpdateDescriptorSetWithTemplate;
        dt->vkCreateDescriptorUpdateTemplate = sb_CreateDescriptorUpdateTemplate;
        dt->vkDestroyDescriptorUpdateTemplate = sb_DestroyDescriptorUpdateTemplate;
        if (d->push_template) dt->vkCmdPushDescriptorSetWithTemplate = sb_CmdPushDescriptorSetWithTemplate;
    }
    d->push = dt->vkCmdPushDescriptorSet;
    d->push2 = dt->vkCmdPushDescriptorSet2;
    if (d->push) dt->vkCmdPushDescriptorSet = sb_CmdPushDescriptorSet;
    if (d->push2) dt->vkCmdPushDescriptorSet2 = sb_CmdPushDescriptorSet2;
    if (dt->vkDestroyDescriptorSetLayout && dt->vkDestroyPipelineLayout) {
        d->create_dsl = dt->vkCreateDescriptorSetLayout;
        d->destroy_dsl = dt->vkDestroyDescriptorSetLayout;
        d->create_pl = dt->vkCreatePipelineLayout;
        d->destroy_pl = dt->vkDestroyPipelineLayout;
        d->bind = dt->vkCmdBindDescriptorSets;
        d->bind2 = dt->vkCmdBindDescriptorSets2;
        dt->vkCreateDescriptorSetLayout = sb_CreateDescriptorSetLayout;
        dt->vkDestroyDescriptorSetLayout = sb_DestroyDescriptorSetLayout;
        dt->vkCreatePipelineLayout = sb_CreatePipelineLayout;
        dt->vkDestroyPipelineLayout = sb_DestroyPipelineLayout;
        dt->vkCmdBindDescriptorSets = sb_CmdBindDescriptorSets;
        if (d->bind2) dt->vkCmdBindDescriptorSets2 = sb_CmdBindDescriptorSets2;
    }
    t->ssbo_dev = d;
    VKB_INFO("ssbo align: device %u: minStorageBufferOffsetAlignment %u in force (the driver's %u): storage buffers bound at offsets the "
             "driver does not allow are counted",
             t->id, ours, d->drv);
}

void vkb_ssbo_device_destroy(vkb_srv_table *t)
{
    vkb_ssbo_dev *d = t->ssbo_dev;
    if (!d) return;
    totals(d, "over its life", NULL, 0);
    vkb_dispatch *dt = &t->dt;
#define SB_UNHOOK(field, mine, saved)                                                                                                      \
    do {                                                                                                                                   \
        if (dt->field == mine) dt->field = d->saved;                                                                                       \
    } while (0)
    SB_UNHOOK(vkUpdateDescriptorSets, sb_UpdateDescriptorSets, update);
    SB_UNHOOK(vkUpdateDescriptorSetWithTemplate, sb_UpdateDescriptorSetWithTemplate, update_template);
    SB_UNHOOK(vkCreateDescriptorUpdateTemplate, sb_CreateDescriptorUpdateTemplate, create_template);
    SB_UNHOOK(vkDestroyDescriptorUpdateTemplate, sb_DestroyDescriptorUpdateTemplate, destroy_template);
    SB_UNHOOK(vkCmdPushDescriptorSetWithTemplate, sb_CmdPushDescriptorSetWithTemplate, push_template);
    SB_UNHOOK(vkCmdPushDescriptorSet, sb_CmdPushDescriptorSet, push);
    SB_UNHOOK(vkCmdPushDescriptorSet2, sb_CmdPushDescriptorSet2, push2);
    SB_UNHOOK(vkCreateDescriptorSetLayout, sb_CreateDescriptorSetLayout, create_dsl);
    SB_UNHOOK(vkDestroyDescriptorSetLayout, sb_DestroyDescriptorSetLayout, destroy_dsl);
    SB_UNHOOK(vkCreatePipelineLayout, sb_CreatePipelineLayout, create_pl);
    SB_UNHOOK(vkDestroyPipelineLayout, sb_DestroyPipelineLayout, destroy_pl);
    SB_UNHOOK(vkCmdBindDescriptorSets, sb_CmdBindDescriptorSets, bind);
    SB_UNHOOK(vkCmdBindDescriptorSets2, sb_CmdBindDescriptorSets2, bind2);
#undef SB_UNHOOK
    smap_free_all(d->templates);
    smap_free_all(d->dsls);
    smap_free_all(d->pls);
    t->ssbo_dev = NULL;
    free(d);
}
