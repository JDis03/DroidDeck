/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * mtk_leak_reset: MediaTek's GPU memory-leak tracker inside some Mali drivers faults our server (12-03).
 *
 * MediaTek builds of libGLES_mali.so carry a leak tracker (properties debug.gpu.leak_threshold_mb, default 2048,
 * debug.gpu.mmud_wl). One process-wide pointer names the tracker of the NEWEST driver context: every vkCreateDevice
 * points it at its own, every vkDestroyDevice (of any device) sets it to NULL. Once the named context has allocated
 * past the threshold, every driver allocation finds its histogram by (object - array start) / 48 / bucket. In some
 * builds that index is clamped only from above with a SIGNED compare ('cmp w8,#0x3a; csel x8,xzr,x9,gt'), so the
 * object of an OLDER context (a pointer below the newest context's array) gives an index near 2^32 and the driver
 * reads (and, if the word is non-zero, writes) about 8 GB past its own data: SEGV_ACCERR in
 * [anon:scudo:primary_reserve]. A normal app has one context; our server holds every program's device in one
 * process, so it happens there: a G615 MC6 phone (r44p1-01eac0, POCO X6 Pro OS3.0.10.0) faulted at
 * libGLES_mali.so+0xa177bc in vkQueueSubmit2, vkAllocateMemory, vkBindBufferMemory and vkCreateImageView, each time
 * while the server's memory crossed about 2 GB (gamescope's import while RE2's newer device climbed past it).
 * Fixed builds compare unsigned ('csel ... hi', the Tab S10+'s r44p1-01eac0 build): nothing to do there.
 *
 * The fix: right after a device is made, one throwaway device is made and destroyed on the same GPU. Its
 * destroy sets the tracker pointer to NULL, and the faulting check returns at once while it is NULL (the tracker
 * only feeds MediaTek's debug log). Shown on a fixed-build tablet: vkCreateDevice sets the pointer, any
 * vkDestroyDevice clears it (read-only probe, 12-03).
 *
 * Which drivers: the loaded libGLES_mali.so's file is read once (its executable segment) for the check's instruction words with
 * the signed compare; found = buggy. VKBRIDGE_MTKLEAK_RESET=0/1 overrides. Cost: one device create + destroy per
 * device create (a few ms when a program starts), nothing per frame, nothing on other drivers.
 *
 * Host: VKBRIDGE_TEST_MTKLEAK=imitate puts the bug's model beneath every layer (newest device pointer set by each
 * driver-level create, cleared by each destroy; an allocation by another device while the newest holds over
 * VKBRIDGE_TEST_MTKLEAK_MB (64) fails as the fault, logged), so a test shows it red without the reset and green with it.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <fcntl.h>
#include <link.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* the check's words with the per-build offsets left out (0 = any): sub, asr, mul, adrp, ldrsw, sdiv, and, cmp, csel(gt) */
static const uint32_t sig[] = {0xcb080008u, 0x9344fd08u, 0x9b097d08u, 0, 0, 0x9ac90d08u, 0x92407d09u, 0x7100e91fu, 0x9a89c3e8u};
#define SIG_N (sizeof(sig) / sizeof(*sig))
#define CSEL_FIXED 0x9a8983e8u /* the same csel with an unsigned compare (fixed builds) */

static int scan_state; /* 0 not read, 1 signed (buggy), 2 unsigned (fixed), 3 neither found / no such driver */
static pthread_once_t scan_once = PTHREAD_ONCE_INIT;

static int scan_range(const uint32_t *w, size_t n)
{
    int fixed = 0;
    for (size_t i = 0; i + SIG_N <= n; i++) {
        if (w[i] != sig[0] || w[i + 1] != sig[1] || w[i + 2] != sig[2] || w[i + 5] != sig[5] || w[i + 6] != sig[6] || w[i + 7] != sig[7]) continue;
        if (w[i + 8] == sig[8]) return 1;
        if (w[i + 8] == CSEL_FIXED) fixed = 1;
    }
    return fixed ? 2 : 3;
}

/* The driver's executable segment read from its FILE (never from memory: a phone may map code execute-only), in
 * 1 MB pieces that overlap by the signature's length */
static int scan_file_seg(int fd, off_t off, size_t len)
{
    enum { CH = 1 << 20, OV = (int)SIG_N * 4 };
    uint32_t *buf = malloc(CH + OV);
    if (!buf) return 3;
    int best = 3;
    for (size_t pos = 0; pos < len; pos += CH) {
        size_t want = len - pos < (size_t)(CH + OV) ? len - pos : (size_t)(CH + OV);
        ssize_t got = pread(fd, buf, want, off + (off_t)pos);
        if (got <= 0) break;
        int r = scan_range(buf, (size_t)got / 4);
        if (r < best) best = r;
        if (best == 1) break;
    }
    free(buf);
    return best;
}

static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    int *res = data;
    /* the Mali driver as loaded: libGLES_mali.so itself or the hw/vulkan.*.so link to it (open follows the link) */
    const char *nm = info->dlpi_name;
    if (!nm || !(strstr(nm, "libGLES_mali") || strstr(nm, "/hw/vulkan."))) return 0;
    int fd = open(nm, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int best = *res;
    for (int k = 0; k < info->dlpi_phnum; k++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[k];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        int r = scan_file_seg(fd, (off_t)ph->p_offset, ph->p_filesz);
        if (r < best) best = r;
    }
    close(fd);
    *res = best;
    return 0; /* every candidate library: the lowest answer wins (1 signed, 2 fixed, 3 neither) */
}

static void scan(void)
{
    int r = 3;
    const char *f = getenv("VKBRIDGE_TEST_MTKLEAK_SCAN"); /* host: a file of instruction words read in place of the driver */
    if (f && *f) {
        int fd = open(f, O_RDONLY | O_CLOEXEC);
        struct stat st;
        if (fd >= 0 && !fstat(fd, &st)) r = scan_file_seg(fd, 0, (size_t)st.st_size);
        if (fd >= 0) close(fd);
    } else
        dl_iterate_phdr(phdr_cb, &r);
    scan_state = r;
}

/* ---- host imitation of the bug (VKBRIDGE_TEST_MTKLEAK=imitate) ---- */
static int imi = -1;
static pthread_mutex_t imi_lock = PTHREAD_MUTEX_INITIALIZER;
static VkDevice imi_newest;
static uint64_t imi_newest_bytes, imi_threshold, imi_faults;
static PFN_vkAllocateMemory imi_next; /* the driver's (one driver per server; installed before the table has its id) */

static int imitating(void)
{
    if (imi < 0) {
        const char *e = getenv("VKBRIDGE_TEST_MTKLEAK");
        imi = e && !strcmp(e, "imitate");
        const char *m = getenv("VKBRIDGE_TEST_MTKLEAK_MB");
        imi_threshold = (uint64_t)(m && *m ? strtoul(m, NULL, 10) : 64) << 20;
    }
    return imi;
}

static void imi_made(VkDevice d)
{
    if (!imitating()) return;
    pthread_mutex_lock(&imi_lock);
    imi_newest = d, imi_newest_bytes = 0;
    pthread_mutex_unlock(&imi_lock);
}

void vkb_mtkleak_device_gone(VkDevice d)
{
    (void)d;
    if (!imitating()) return;
    pthread_mutex_lock(&imi_lock);
    imi_newest = VK_NULL_HANDLE, imi_newest_bytes = 0;
    pthread_mutex_unlock(&imi_lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL imi_AllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a,
                                                         VkDeviceMemory *m)
{
    vkb_srv_table *t = vkb_srv_current_table();
    uint32_t id = t ? t->id : 0;
    PFN_vkAllocateMemory next = __atomic_load_n(&imi_next, __ATOMIC_ACQUIRE);
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&imi_lock);
    int fault = imi_newest && imi_newest != dev && imi_newest_bytes > imi_threshold;
    if (!fault && imi_newest == dev && ai) imi_newest_bytes += ai->allocationSize;
    uint64_t held = imi_newest_bytes;
    if (fault) imi_faults++;
    pthread_mutex_unlock(&imi_lock);
    if (fault) {
        VKB_WARN("test: mtk leak imitation: device %u allocated while the newest device holds %llu MB (over %llu): the buggy driver "
                 "faults here", id, (unsigned long long)(held >> 20), (unsigned long long)(imi_threshold >> 20));
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return next(dev, ai, a, m);
}

/* At the very bottom of a device's table (host imitation only) */
void vkb_mtkleak_device_init(vkb_srv_table *t)
{
    if (!t || !imitating() || !t->real.vkAllocateMemory || t->real.vkAllocateMemory == imi_AllocateMemory) return;
    __atomic_store_n(&imi_next, t->real.vkAllocateMemory, __ATOMIC_RELEASE);
    t->real.vkAllocateMemory = imi_AllocateMemory;
}

/* ---- the reset ---- */
static int reset_on(void)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_MTKLEAK_RESET");
    if (v && *v) return strcmp(v, "0") != 0;
    pthread_once(&scan_once, scan);
    return scan_state == 1;
}

static unsigned long n_resets;
static int said_on = -1; /* the decision last logged (its line again when it changes) */

/* Right after the driver made device dev on pd (before any layer): note it for the imitation, then reset */
void vkb_mtkleak_after_create(vkb_srv_table *inst, VkPhysicalDevice pd, VkDevice dev)
{
    if (!inst || !dev) return;
    imi_made(dev);
    int on = reset_on();
    if (__atomic_exchange_n(&said_on, on, __ATOMIC_RELAXED) != on) {
        const char *v = vkb_srv_env_global("VKBRIDGE_MTKLEAK_RESET");
        if (v && *v)
            VKB_INFO("mtk leak hook: reset after device create %s (VKBRIDGE_MTKLEAK_RESET=%s)", on ? "on" : "off", v);
        else if (scan_state == 1)
            VKB_INFO("mtk leak hook: this driver's leak tracker indexes with a signed clamp (MediaTek, faults at an older device's "
                     "allocation past 2 GB): its pointer is reset after every device create");
        else if (scan_state == 2)
            VKB_INFO("mtk leak hook: this driver's leak tracker has the fixed (unsigned) clamp: nothing to do");
    }
    if (!on || !inst->real.vkCreateDevice) return;
    PFN_vkDestroyDevice destroy = (PFN_vkDestroyDevice)vkb_gipa(inst->instance, "vkDestroyDevice");
    if (!destroy) return;
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio};
    VkDeviceCreateInfo ci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &q, 0, NULL, 0, NULL, NULL};
    VkDevice tmp = VK_NULL_HANDLE;
    VkResult r = inst->real.vkCreateDevice(pd, &ci, NULL, &tmp);
    if (r != VK_SUCCESS || !tmp) {
        VKB_WARN("mtk leak hook: the throwaway device was refused (%d): the tracker pointer stays on the new device", r);
        return;
    }
    imi_made(tmp);
    destroy(tmp, NULL);
    vkb_mtkleak_device_gone(tmp);
    clock_gettime(CLOCK_MONOTONIC, &b);
    unsigned long n = __atomic_add_fetch(&n_resets, 1, __ATOMIC_RELAXED);
    VKB_INFO("mtk leak hook: reset after device create (%lu so far, %.1f ms)", n,
             (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6);
}

unsigned long vkb_mtkleak_imitated_faults(void)
{
    pthread_mutex_lock(&imi_lock);
    unsigned long f = imi_faults;
    pthread_mutex_unlock(&imi_lock);
    return f;
}
