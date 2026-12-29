/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * What a descriptor update through a template handed the driver, for the crash line (server_crashctx.c).
 *
 * Why: player logs (Pixel 10 Pro XL, PowerVR D-Series DXT-48-1536; three installs) - Steam's web helper
 * faulted in the driver's vkUpdateDescriptorSetWithTemplate ('CONTAINED driver crash: signal 11 (address
 * 0x50) in vkbDescUpdateRaw ... pc vulkan.powervr.so+0x192420', also 0x70 and 0x90): a read near null,
 * at a different small offset each time. The line could not say what the update held: a null view (the
 * driver has robustness2, so the bridge's null-descriptor stand-ins, server_nulldesc.c, are off there),
 * a view or buffer already destroyed, or a template the driver no longer knew.
 *
 * Beneath every layer (right over the host tests' fault imitation), so it sees what the driver gets:
 * templates are recorded as they are made (their entries), image views as they are made and destroyed
 * (a ring: the newest record of a handle wins, as in server_crashctx.c), and each template update notes
 * set, template and data in thread-local memory for the call's length. The crash handler reads the notes
 * and the rings without locks. Off with VKBRIDGE_DESCREC=0.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RING 512
#define TMPL_ENT 12
#define SHOW 10 /* descriptors named one by one on the line (nulls, destroyed, unknown first) */

typedef struct {
    uint64_t handle;
    uint64_t t_ms, gone_ms;
    int32_t pid;
    uint32_t count;
    struct {
        uint32_t type, binding, element, count;
        uint64_t offset, stride;
    } e[TMPL_ENT];
} tmpl_rec;

typedef struct {
    uint64_t handle;
    uint64_t t_ms, gone_ms;
    uint64_t image;
    int32_t pid;
    uint32_t type, format;
} view_rec;

static tmpl_rec tmpls[RING];
static view_rec views[RING];
static uint32_t tmpl_n, view_n;

typedef struct {
    VkDevice device;
    PFN_vkCreateDescriptorUpdateTemplate create_tmpl;
    PFN_vkDestroyDescriptorUpdateTemplate destroy_tmpl;
    PFN_vkUpdateDescriptorSetWithTemplate update_tmpl;
    PFN_vkCreateImageView create_view;
    PFN_vkDestroyImageView destroy_view;
    PFN_vkUpdateDescriptorSets update_sets;
    /* null descriptors the driver itself got in vkUpdateDescriptorSets (the hang record's line): where the driver has
     * robustness2 the app's nulls reach it as they are (the stand-ins, server_nulldesc.c, are below no one there) */
    uint64_t nulls, descs;
    uint32_t sec[8], per_sec[8]; /* nulls per second, the last 8 seconds (sec: which second a slot holds) */
} dr_dev;

static dr_dev devs[VKB_MAX_TABLES];
static uint32_t devs_top;
static int off = -1;

/* the update in flight on this thread (0: none) */
static __thread struct {
    uint64_t set, tmpl;
    const void *data;
} cur_upd;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int cur_pid(void)
{
    const vkb_srv_proc *p = vkb_srv_current_proc();
    return p ? p->pid : 0;
}

static dr_dev *dev_of(VkDevice d)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->id < VKB_MAX_TABLES && devs[t->id].device == d && d) return &devs[t->id];
    uint32_t top = __atomic_load_n(&devs_top, __ATOMIC_ACQUIRE);
    for (uint32_t i = 1; d && i < top && i < VKB_MAX_TABLES; i++)
        if (__atomic_load_n(&devs[i].device, __ATOMIC_ACQUIRE) == d) return &devs[i];
    return NULL;
}

/* The newest record of h (copied into out): 1 if found. */
#define FIND(ring, count, h, out)                                                                       \
    ({                                                                                                  \
        int found_ = 0;                                                                                 \
        uint32_t n_ = __atomic_load_n(&(count), __ATOMIC_ACQUIRE);                                      \
        for (uint32_t k_ = 0; (h) && k_ < RING && k_ < n_ && !found_; k_++) {                           \
            uint32_t i_ = (n_ - 1 - k_) & (RING - 1);                                                   \
            if (__atomic_load_n(&(ring)[i_].handle, __ATOMIC_ACQUIRE) != (h)) continue;                 \
            *(out) = (ring)[i_];                                                                        \
            found_ = __atomic_load_n(&(ring)[i_].handle, __ATOMIC_ACQUIRE) == (h);                      \
        }                                                                                               \
        found_;                                                                                         \
    })

/* Marks the newest record of h gone (its handle may come back for a new object: that one is newer). */
#define MARK_GONE(ring, count, h)                                                                       \
    do {                                                                                                \
        uint32_t n_ = __atomic_load_n(&(count), __ATOMIC_ACQUIRE);                                      \
        for (uint32_t k_ = 0; (h) && k_ < RING && k_ < n_; k_++) {                                      \
            uint32_t i_ = (n_ - 1 - k_) & (RING - 1);                                                   \
            if (__atomic_load_n(&(ring)[i_].handle, __ATOMIC_ACQUIRE) != (h)) continue;                 \
            (ring)[i_].gone_ms = now_ms();                                                              \
            break;                                                                                      \
        }                                                                                               \
    } while (0)

static VKAPI_ATTR VkResult VKAPI_CALL dr_CreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                         const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
    dr_dev *x = dev_of(d);
    if (!x || !x->create_tmpl) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->create_tmpl(d, ci, a, out);
    if (r != VK_SUCCESS || !out || !*out) return r;
    tmpl_rec *rec = &tmpls[__atomic_fetch_add(&tmpl_n, 1, __ATOMIC_RELAXED) & (RING - 1)];
    __atomic_store_n(&rec->handle, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    rec->t_ms = now_ms();
    rec->gone_ms = 0;
    rec->pid = cur_pid();
    rec->count = ci->descriptorUpdateEntryCount;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount && i < TMPL_ENT; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &ci->pDescriptorUpdateEntries[i];
        rec->e[i].type = (uint32_t)e->descriptorType, rec->e[i].binding = e->dstBinding, rec->e[i].element = e->dstArrayElement;
        rec->e[i].count = e->descriptorCount, rec->e[i].offset = e->offset, rec->e[i].stride = e->stride;
    }
    __atomic_store_n(&rec->handle, (uint64_t)(uintptr_t)*out, __ATOMIC_RELEASE);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL dr_DestroyDescriptorUpdateTemplate(VkDevice d, VkDescriptorUpdateTemplate tmpl, const VkAllocationCallbacks *a)
{
    dr_dev *x = dev_of(d);
    if (!x || !x->destroy_tmpl) return;
    MARK_GONE(tmpls, tmpl_n, (uint64_t)(uintptr_t)tmpl);
    x->destroy_tmpl(d, tmpl, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL dr_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                         VkImageView *out)
{
    dr_dev *x = dev_of(d);
    if (!x || !x->create_view) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->create_view(d, ci, a, out);
    if (r != VK_SUCCESS || !out || !*out) return r;
    view_rec *rec = &views[__atomic_fetch_add(&view_n, 1, __ATOMIC_RELAXED) & (RING - 1)];
    __atomic_store_n(&rec->handle, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    rec->t_ms = now_ms();
    rec->gone_ms = 0;
    rec->pid = cur_pid();
    rec->image = (uint64_t)(uintptr_t)ci->image;
    rec->type = (uint32_t)ci->viewType;
    rec->format = (uint32_t)ci->format;
    __atomic_store_n(&rec->handle, (uint64_t)(uintptr_t)*out, __ATOMIC_RELEASE);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL dr_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{
    dr_dev *x = dev_of(d);
    if (!x || !x->destroy_view) return;
    MARK_GONE(views, view_n, (uint64_t)(uintptr_t)v);
    x->destroy_view(d, v, a);
}

static VKAPI_ATTR void VKAPI_CALL dr_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet set, VkDescriptorUpdateTemplate tmpl,
                                                                     const void *data)
{
    dr_dev *x = dev_of(d);
    if (!x || !x->update_tmpl) return;
    cur_upd.set = (uint64_t)(uintptr_t)set;
    cur_upd.data = data;
    __atomic_store_n(&cur_upd.tmpl, (uint64_t)(uintptr_t)tmpl, __ATOMIC_RELEASE);
    x->update_tmpl(d, set, tmpl, data);
    __atomic_store_n(&cur_upd.tmpl, 0, __ATOMIC_RELEASE);
}

/* A write's descriptors: how many are null (a view, buffer or texel view the app left VK_NULL_HANDLE) */
static uint32_t write_nulls(const VkWriteDescriptorSet *w, uint32_t *total)
{
    uint32_t n = 0, c = w->descriptorCount;
    *total += c;
    for (uint32_t i = 0; i < c; i++) {
        uint32_t ty = w->descriptorType;
        if (ty == VK_DESCRIPTOR_TYPE_SAMPLER) n += w->pImageInfo && !w->pImageInfo[i].sampler;
        else if (ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                 ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || ty == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)
            n += w->pImageInfo && !w->pImageInfo[i].imageView;
        else if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                 ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
            n += w->pBufferInfo && !w->pBufferInfo[i].buffer;
        else if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
            n += w->pTexelBufferView && !w->pTexelBufferView[i];
    }
    return n;
}

static VKAPI_ATTR void VKAPI_CALL dr_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                          const VkCopyDescriptorSet *cp)
{
    dr_dev *x = dev_of(d);
    if (!x || !x->update_sets) return;
    uint32_t nulls = 0, total = 0;
    for (uint32_t i = 0; w && i < nw; i++) nulls += write_nulls(&w[i], &total);
    __atomic_add_fetch(&x->descs, total, __ATOMIC_RELAXED);
    if (nulls) {
        __atomic_add_fetch(&x->nulls, nulls, __ATOMIC_RELAXED);
        uint32_t sec = (uint32_t)(now_ms() / 1000), k = sec & 7;
        if (__atomic_load_n(&x->sec[k], __ATOMIC_RELAXED) != sec) { /* a new second for this slot (a race loses a few counts: a log line) */
            __atomic_store_n(&x->per_sec[k], 0, __ATOMIC_RELAXED);
            __atomic_store_n(&x->sec[k], sec, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&x->per_sec[k], nulls, __ATOMIC_RELAXED);
    }
    x->update_sets(d, nw, w, nc, cp);
}

/* The hang record's line (server_lostlog.c): the null descriptors device id's driver got itself; 0 bytes when not recorded */
int vkb_descrec_nulls_line(uint32_t id, char *buf, size_t cap)
{
    if (!buf || !cap || off > 0 || !id || id >= VKB_MAX_TABLES) return 0;
    dr_dev *x = &devs[id];
    if (!x->update_sets) return 0;
    uint32_t now = (uint32_t)(now_ms() / 1000), recent = 0;
    for (int k = 0; k < 8; k++)
        if (now - __atomic_load_n(&x->sec[k], __ATOMIC_RELAXED) < 8) recent += __atomic_load_n(&x->per_sec[k], __ATOMIC_RELAXED);
    return snprintf(buf, cap, "null descriptors the driver got itself (vkUpdateDescriptorSets writes; copies and templates not counted): "
                    "%u in the last 8 s, %llu of %llu written since the device was made", recent,
                    (unsigned long long)__atomic_load_n(&x->nulls, __ATOMIC_RELAXED),
                    (unsigned long long)__atomic_load_n(&x->descs, __ATOMIC_RELAXED));
}

#define DR_HOOK(field, fn, save)                                                                     \
    do {                                                                                             \
        if (t->real.field && t->dt.field == t->real.field) {                                        \
            x->save = t->real.field;                                                                 \
            t->dt.field = t->real.field = (fn);                                                      \
        }                                                                                            \
    } while (0)

void vkb_descrec_device_init(vkb_srv_table *t)
{
    if (off < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_DESCREC"); /* device init: after the env file reload */
        off = e && *e == '0';
        if (off) VKB_INFO("descriptor update records for the crash line: off (VKBRIDGE_DESCREC=0)");
    }
    if (off || !t || !t->is_device || !t->id || t->id >= VKB_MAX_TABLES) return;
    dr_dev *x = &devs[t->id];
    __atomic_store_n(&x->device, (VkDevice)NULL, __ATOMIC_RELEASE);
    memset(x, 0, sizeof(*x));
    DR_HOOK(vkCreateDescriptorUpdateTemplate, dr_CreateDescriptorUpdateTemplate, create_tmpl);
    DR_HOOK(vkDestroyDescriptorUpdateTemplate, dr_DestroyDescriptorUpdateTemplate, destroy_tmpl);
    DR_HOOK(vkUpdateDescriptorSetWithTemplate, dr_UpdateDescriptorSetWithTemplate, update_tmpl);
    DR_HOOK(vkCreateImageView, dr_CreateImageView, create_view);
    DR_HOOK(vkDestroyImageView, dr_DestroyImageView, destroy_view);
    DR_HOOK(vkUpdateDescriptorSets, dr_UpdateDescriptorSets, update_sets);
    __atomic_store_n(&x->device, t->device, __ATOMIC_RELEASE);
    for (uint32_t top = __atomic_load_n(&devs_top, __ATOMIC_RELAXED); top <= t->id;)
        if (__atomic_compare_exchange_n(&devs_top, &top, t->id + 1, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) break;
}

void vkb_descrec_device_destroy(vkb_srv_table *t)
{
    if (t && t->id && t->id < VKB_MAX_TABLES) __atomic_store_n(&devs[t->id].device, (VkDevice)NULL, __ATOMIC_RELEASE);
}

#define ADD(...)                                                                                        \
    do {                                                                                                \
        if (n >= 0 && (size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, __VA_ARGS__);           \
    } while (0)

static int is_image(uint32_t ty)
{
    return ty == VK_DESCRIPTOR_TYPE_SAMPLER || ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
           ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || ty == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}
static int is_buffer(uint32_t ty)
{
    return ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
           ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}
static int is_texel(uint32_t ty)
{
    return ty == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
}

/* One descriptor in words; its class: 0 fine, 1 null, 2 destroyed, 3 not among the records. */
static int one(char *buf, size_t cap, uint32_t ty, const uint8_t *p, uint64_t now, int *cls)
{
    int n = 0;
    *cls = 0;
    if (is_image(ty)) {
        const VkDescriptorImageInfo *ii = (const void *)p;
        uint64_t v = (uint64_t)(uintptr_t)ii->imageView, s = (uint64_t)(uintptr_t)ii->sampler;
        if (ty == VK_DESCRIPTOR_TYPE_SAMPLER) {
            *cls = s ? 0 : 1;
            ADD("sampler %s", s ? "set" : "NULL");
            return n;
        }
        if (!v) {
            *cls = 1;
            ADD("view NULL (layout %u)", (unsigned)ii->imageLayout);
            return n;
        }
        view_rec r = {0};
        if (!FIND(views, view_n, v, &r)) {
            *cls = 3;
            ADD("view %#llx not among the last %d made", (unsigned long long)v, RING);
            return n;
        }
        if (r.gone_ms) *cls = 2;
        ADD("view %#llx of image %#llx (type %u format %u) made %llu ms ago by pid %d%s", (unsigned long long)v, (unsigned long long)r.image,
            r.type, r.format, (unsigned long long)(now - r.t_ms), r.pid, r.gone_ms ? "" : ", live");
        if (r.gone_ms) ADD(", DESTROYED %llu ms ago", (unsigned long long)(now - r.gone_ms));
        if (ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && !s) ADD(", sampler NULL");
        return n;
    }
    if (is_buffer(ty)) {
        const VkDescriptorBufferInfo *bi = (const void *)p;
        *cls = bi->buffer ? 0 : 1;
        if (bi->buffer)
            ADD("buffer %#llx offset %llu range %llu", (unsigned long long)(uintptr_t)bi->buffer, (unsigned long long)bi->offset,
                (unsigned long long)bi->range);
        else
            ADD("buffer NULL");
        return n;
    }
    if (is_texel(ty)) {
        uint64_t bv = (uint64_t)(uintptr_t) * (const VkBufferView *)p;
        *cls = bv ? 0 : 1;
        ADD("texel view %s", bv ? "set" : "NULL");
        return n;
    }
    ADD("type %u not read", ty);
    return n;
}

/* The crash line's account of the template update in flight on this thread (0 bytes when none). */
int vkb_descrec_describe(char *buf, size_t cap)
{
    int n = 0;
    uint64_t th = __atomic_load_n(&cur_upd.tmpl, __ATOMIC_ACQUIRE);
    if (!th || !cap) return 0;
    uint64_t now = now_ms();
    const uint8_t *data = cur_upd.data;
    /* said once: a contained fault jumps out of the call, which never clears its note (a later fault on this thread is not this one) */
    __atomic_store_n(&cur_upd.tmpl, 0, __ATOMIC_RELEASE);
    ADD("vkbridge-server E   descriptor update: set %#llx, template %#llx: ", (unsigned long long)cur_upd.set, (unsigned long long)th);
    tmpl_rec t = {0};
    if (!FIND(tmpls, tmpl_n, th, &t)) {
        ADD("template not among the last %d made\n", RING);
        return n < 0 ? 0 : (size_t)n >= cap ? (int)cap - 1 : n;
    }
    ADD("made %llu ms ago by pid %d, %u entr%s%s", (unsigned long long)(now - t.t_ms), t.pid, t.count, t.count == 1 ? "y" : "ies",
        t.gone_ms ? "" : "");
    if (t.gone_ms) ADD(", template DESTROYED %llu ms ago", (unsigned long long)(now - t.gone_ms));
    if (!data) {
        ADD("; no data\n");
        return n < 0 ? 0 : (size_t)n >= cap ? (int)cap - 1 : n;
    }
    /* pass 1: counts; pass 2: the notable descriptors first, then the rest, at most SHOW */
    unsigned total = 0, by[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < t.count && i < TMPL_ENT; i++)
        for (uint32_t j = 0; j < t.e[i].count && j < 4096; j++) {
            char tmp[8];
            int cls;
            if (t.e[i].type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) break;
            one(tmp, sizeof(tmp), t.e[i].type, data + t.e[i].offset + (size_t)j * t.e[i].stride, now, &cls);
            total++, by[cls]++;
        }
    ADD("; %u descriptor(s): %u null, %u destroyed view(s), %u view(s) not in the records%s\n", total, by[1], by[2], by[3],
        t.count > TMPL_ENT ? " (first entries only)" : "");
    unsigned shown = 0;
    for (int notable = 1; notable >= 0 && shown < SHOW; notable--)
        for (uint32_t i = 0; i < t.count && i < TMPL_ENT && shown < SHOW; i++)
            for (uint32_t j = 0; j < t.e[i].count && j < 4096 && shown < SHOW; j++) {
                if (t.e[i].type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
                    if (!notable && j == 0) {
                        ADD("vkbridge-server E     entry %u binding %u: inline uniform block, %u bytes\n", i, t.e[i].binding, t.e[i].count);
                        shown++;
                    }
                    break;
                }
                char d[200];
                int cls;
                one(d, sizeof(d), t.e[i].type, data + t.e[i].offset + (size_t)j * t.e[i].stride, now, &cls);
                if ((cls != 0) != notable) continue;
                ADD("vkbridge-server E     entry %u binding %u element %u (type %u): %s\n", i, t.e[i].binding, t.e[i].element + j, t.e[i].type, d);
                shown++;
            }
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int)cap - 1;
    return n;
}
