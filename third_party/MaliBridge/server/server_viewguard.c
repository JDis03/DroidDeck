/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * Image views in template updates checked against the views the driver made (PowerVR).
 *
 * Why: player logs, Pixel 10 family (PowerVR D-Series; 13 uploads 11-10..12-13): Steam's web helper (Chromium -> ANGLE -> Mesa Zink
 * -> the bridge) lost its device again and again: 'CONTAINED driver crash: signal 11 (address 0x50) in vkbDescUpdateRaw ...
 * vulkan.powervr.so+0x192420', and the update recorder (server_descrec.c) said what the driver was handed every time: a one-entry
 * template, binding 128 (Zink's fragment sampler 0), a combined image sampler whose view was 0x20 (also 0x60, 0x70, 0x90, once a
 * stale pointer) 'not among the last 512 made'; the fault address is that value + 0x30. The client copies the app's template data
 * as it is (client/descriptor.c), so the view comes from Zink's own data; PowerVR reads through it. Mali never takes this path.
 *
 * Here, on PowerVR (or VKBRIDGE_VIEWGUARD=1; =0 off): every image view the driver makes and destroys is kept in a set, every
 * template's entries are kept, and a template update whose image descriptor names a view not in the set gets VK_NULL_HANDLE in
 * its place (a copy of the data is changed, never the caller's): robustness2's nullDescriptor, which PowerVR has and Zink turns
 * on, reads it as black. The first such view per device is named in a WARN line, the count when the device goes.
 *
 * Installed directly beneath the update recorder with its hook (both the dispatch and the 'real' table), so it sees every view
 * the server itself makes as well; if any of its calls was already taken by a layer it would not see beneath, it stays off
 * for that device (a view it never saw made would be taken for a bad one).
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "viewguard_set.h"

typedef struct vg_tmpl {
    uint64_t handle;
    uint32_t count;
    size_t span; /* bytes of app data the entries reach */
    int has_image;
    VkDescriptorUpdateTemplateEntry *e;
    struct vg_tmpl *next;
} vg_tmpl;

#define VG_TBUCKETS 256

typedef struct {
    VkDevice device;
    int on;
    pthread_mutex_t lock;
    vg_set views;
    vg_tmpl *tmpls[VG_TBUCKETS];
    uint64_t fixed, said;
    PFN_vkCreateImageView create_view;
    PFN_vkDestroyImageView destroy_view;
    PFN_vkCreateDescriptorUpdateTemplate create_tmpl;
    PFN_vkDestroyDescriptorUpdateTemplate destroy_tmpl;
    PFN_vkUpdateDescriptorSetWithTemplate update_tmpl;
} vg_dev;

static vg_dev vdevs[VKB_MAX_TABLES];
static uint32_t vdevs_top;

static vg_dev *vg_of(VkDevice d)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->id < VKB_MAX_TABLES && vdevs[t->id].device == d && d) return &vdevs[t->id];
    uint32_t top = __atomic_load_n(&vdevs_top, __ATOMIC_ACQUIRE);
    for (uint32_t i = 1; d && i < top && i < VKB_MAX_TABLES; i++)
        if (__atomic_load_n(&vdevs[i].device, __ATOMIC_ACQUIRE) == d) return &vdevs[i];
    return NULL;
}

static int vg_image_type(VkDescriptorType ty)
{
    return ty == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
           ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || ty == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

static size_t vg_elem(VkDescriptorType ty)
{
    switch (ty) {
    case VK_DESCRIPTOR_TYPE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
        return sizeof(VkDescriptorImageInfo);
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
        return sizeof(VkDescriptorBufferInfo);
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        return sizeof(VkBufferView);
    case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK:
        return 1;
    case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
        return sizeof(uint64_t);
    default:
        return 16; /* unknown kinds: generous, the span is only for the copy */
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL vg_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                         VkImageView *out)
{
    vg_dev *x = vg_of(d);
    if (!x || !x->create_view) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->create_view(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && x->on) {
        pthread_mutex_lock(&x->lock);
        if (!vg_set_add(&x->views, (uint64_t)(uintptr_t)*out)) x->on = 0; /* out of memory: stop judging (never a false 'bad') */
        pthread_mutex_unlock(&x->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL vg_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{
    vg_dev *x = vg_of(d);
    if (!x || !x->destroy_view) return;
    if (v) {
        pthread_mutex_lock(&x->lock);
        vg_set_del(&x->views, (uint64_t)(uintptr_t)v);
        pthread_mutex_unlock(&x->lock);
    }
    x->destroy_view(d, v, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL vg_CreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                         const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
    vg_dev *x = vg_of(d);
    if (!x || !x->create_tmpl) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->create_tmpl(d, ci, a, out);
    if (r != VK_SUCCESS || !out || !*out || !x->on) return r;
    vg_tmpl *t = calloc(1, sizeof(*t));
    uint32_t n = ci->descriptorUpdateEntryCount;
    if (t) t->e = calloc(n ? n : 1, sizeof(*t->e));
    if (!t || !t->e) {
        free(t);
        x->on = 0;
        return r;
    }
    t->handle = (uint64_t)(uintptr_t)*out;
    t->count = n;
    for (uint32_t i = 0; i < n; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &ci->pDescriptorUpdateEntries[i];
        t->e[i] = *e;
        if (vg_image_type(e->descriptorType) && e->descriptorCount) t->has_image = 1;
        size_t end = e->descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK
                         ? e->offset + e->descriptorCount
                         : (e->descriptorCount ? e->offset + (size_t)(e->descriptorCount - 1) * e->stride + vg_elem(e->descriptorType) : 0);
        if (end > t->span) t->span = end;
    }
    pthread_mutex_lock(&x->lock);
    vg_tmpl **b = &x->tmpls[(t->handle >> 4) % VG_TBUCKETS];
    t->next = *b;
    *b = t;
    pthread_mutex_unlock(&x->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL vg_DestroyDescriptorUpdateTemplate(VkDevice d, VkDescriptorUpdateTemplate tmpl,
                                                                      const VkAllocationCallbacks *a)
{
    vg_dev *x = vg_of(d);
    if (!x || !x->destroy_tmpl) return;
    if (tmpl) {
        uint64_t h = (uint64_t)(uintptr_t)tmpl;
        pthread_mutex_lock(&x->lock);
        for (vg_tmpl **p = &x->tmpls[(h >> 4) % VG_TBUCKETS]; *p; p = &(*p)->next)
            if ((*p)->handle == h) {
                vg_tmpl *t = *p;
                *p = t->next;
                free(t->e);
                free(t);
                break;
            }
        pthread_mutex_unlock(&x->lock);
    }
    x->destroy_tmpl(d, tmpl, a);
}

static __thread uint8_t *vg_copy;
static __thread size_t vg_copy_cap;

static VKAPI_ATTR void VKAPI_CALL vg_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet set, VkDescriptorUpdateTemplate tmpl,
                                                                     const void *data)
{
    vg_dev *x = vg_of(d);
    if (!x || !x->update_tmpl) return;
    const void *use = data;
    if (x->on && data && tmpl) {
        uint64_t h = (uint64_t)(uintptr_t)tmpl;
        pthread_mutex_lock(&x->lock);
        vg_tmpl *t = x->tmpls[(h >> 4) % VG_TBUCKETS];
        while (t && t->handle != h) t = t->next;
        for (uint32_t i = 0; t && t->has_image && i < t->count; i++) {
            const VkDescriptorUpdateTemplateEntry *e = &t->e[i];
            if (!vg_image_type(e->descriptorType)) continue;
            for (uint32_t j = 0; j < e->descriptorCount; j++) {
                size_t at = e->offset + (size_t)j * e->stride + offsetof(VkDescriptorImageInfo, imageView);
                uint64_t v;
                memcpy(&v, (const uint8_t *)use + at, sizeof(v));
                if (!v || vg_set_has(&x->views, v)) continue;
                if (use == data) { /* first bad one: work on a copy */
                    if (vg_copy_cap < t->span) {
                        uint8_t *p = realloc(vg_copy, t->span);
                        if (!p) goto out;
                        vg_copy = p, vg_copy_cap = t->span;
                    }
                    memcpy(vg_copy, data, t->span);
                    use = vg_copy;
                }
                memset(vg_copy + at, 0, sizeof(uint64_t));
                if (!x->fixed++) x->said = v;
                if (x->fixed == 1)
                    VKB_WARN("device %u: a template update named image view 0x%llx (binding %u, element %u), which the driver never "
                             "made or already destroyed: written as a null descriptor, here and from now on (PowerVR faults reading "
                             "it; VKBRIDGE_VIEWGUARD=0: off)",
                             (unsigned)(x - vdevs), (unsigned long long)v, e->dstBinding, e->dstArrayElement + j);
            }
        }
    out:
        pthread_mutex_unlock(&x->lock);
    }
    x->update_tmpl(d, set, tmpl, use);
}

#define VG_HOOK(field, fn, save)                \
    do {                                        \
        x->save = t->real.field;                \
        t->dt.field = t->real.field = (fn);     \
    } while (0)

void vkb_viewguard_device_init(vkb_srv_table *t)
{
    if (!t || !t->is_device || !t->id || t->id >= VKB_MAX_TABLES) return;
    const char *e = vkb_srv_env("VKBRIDGE_VIEWGUARD");
    int want;
    if (e && *e) want = *e != '0';
    else {
        if (!t->real.vkGetPhysicalDeviceProperties) return;
        VkPhysicalDeviceProperties p;
        t->real.vkGetPhysicalDeviceProperties(t->physical, &p);
        want = p.vendorID == 0x1010;
    }
    if (!want) return;
    /* only where nothing above took these calls yet: else a view made above this layer would never be seen */
    if (!t->real.vkCreateImageView || t->dt.vkCreateImageView != t->real.vkCreateImageView || !t->real.vkDestroyImageView ||
        t->dt.vkDestroyImageView != t->real.vkDestroyImageView || !t->real.vkCreateDescriptorUpdateTemplate ||
        t->dt.vkCreateDescriptorUpdateTemplate != t->real.vkCreateDescriptorUpdateTemplate ||
        !t->real.vkDestroyDescriptorUpdateTemplate ||
        t->dt.vkDestroyDescriptorUpdateTemplate != t->real.vkDestroyDescriptorUpdateTemplate ||
        !t->real.vkUpdateDescriptorSetWithTemplate ||
        t->dt.vkUpdateDescriptorSetWithTemplate != t->real.vkUpdateDescriptorSetWithTemplate) {
        VKB_INFO("device %u: template image views not checked (a layer above already took a view or template call)", t->id);
        return;
    }
    vg_dev *x = &vdevs[t->id];
    __atomic_store_n(&x->device, (VkDevice)NULL, __ATOMIC_RELEASE);
    memset(x, 0, sizeof(*x));
    pthread_mutex_init(&x->lock, NULL);
    x->on = 1;
    VG_HOOK(vkCreateImageView, vg_CreateImageView, create_view);
    VG_HOOK(vkDestroyImageView, vg_DestroyImageView, destroy_view);
    VG_HOOK(vkCreateDescriptorUpdateTemplate, vg_CreateDescriptorUpdateTemplate, create_tmpl);
    VG_HOOK(vkDestroyDescriptorUpdateTemplate, vg_DestroyDescriptorUpdateTemplate, destroy_tmpl);
    VG_HOOK(vkUpdateDescriptorSetWithTemplate, vg_UpdateDescriptorSetWithTemplate, update_tmpl);
    __atomic_store_n(&x->device, t->device, __ATOMIC_RELEASE);
    for (uint32_t top = __atomic_load_n(&vdevs_top, __ATOMIC_RELAXED); top <= t->id;)
        if (__atomic_compare_exchange_n(&vdevs_top, &top, t->id + 1, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) break;
    VKB_INFO("device %u (pid %d): image views in template updates checked against the driver's live views (PowerVR; "
             "VKBRIDGE_VIEWGUARD=0: off)",
             t->id, t->proc ? t->proc->pid : 0);
}

void vkb_viewguard_device_destroy(vkb_srv_table *t)
{
    if (!t || !t->id || t->id >= VKB_MAX_TABLES) return;
    vg_dev *x = &vdevs[t->id];
    if (!__atomic_load_n(&x->device, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&x->device, (VkDevice)NULL, __ATOMIC_RELEASE);
    pthread_mutex_lock(&x->lock);
    if (x->fixed)
        VKB_INFO("device %u: %llu image view(s) in template updates were not the driver's (first 0x%llx): written as null descriptors",
                 t->id, (unsigned long long)x->fixed, (unsigned long long)x->said);
    vg_set_free(&x->views);
    for (int b = 0; b < VG_TBUCKETS; b++)
        while (x->tmpls[b]) {
            vg_tmpl *n = x->tmpls[b]->next;
            free(x->tmpls[b]->e);
            free(x->tmpls[b]);
            x->tmpls[b] = n;
        }
    pthread_mutex_unlock(&x->lock);
}
