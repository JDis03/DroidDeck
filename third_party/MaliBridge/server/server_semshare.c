/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Timeline semaphores shared through an OPAQUE_FD within one device (GitHub #109).
 *
 * DXVK gives a D3D11 texture made with D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX a timeline semaphore made for export
 * (OPAQUE_WIN32_KMT; Wine turns it into an opaque fd), and the opener of the shared texture imports it. Arm's
 * driver (Mali-G925 r49p1, a player log; UE5 Drunken Goddess Reflux) refuses OPAQUE_FD export of timeline
 * semaphores: DXVK logged 'Exporting semaphores of type 4 not supported by device', made the opener's keyed mutex
 * with no fence ('DxvkKeyedMutex: No fence provided') and the game crashed on its first AcquireSync. The uploads
 * hold the chain in 5 player logs of 2 games.
 * The creator and the opener run on one device of this server, so the fd only has to come back as the same
 * semaphore:
 *   - the query: OPAQUE_FD for a timeline type is answered EXPORTABLE | IMPORTABLE where the driver refuses it;
 *   - vkCreateSemaphore: VkExportSemaphoreCreateInfo naming OPAQUE_FD is taken off before the driver sees it
 *     (the semaphore is the driver's plain timeline);
 *   - vkGetSemaphoreFdKHR(OPAQUE_FD) of such a semaphore: a small memfd naming this device and the semaphore;
 *   - vkImportSemaphoreFdKHR(OPAQUE_FD) of such an fd on the same device: the importer becomes another name of the
 *     exporter's semaphore: every submit, wait, signal and value read of the importer reaches the exporter's;
 *     destroying one name keeps the semaphore until the last name goes;
 *   - such an fd imported on ANOTHER device of this server (Clair Obscur's New Game: Media Foundation's video decoder opens
 *     its own D3D11 device and shares a keyed-mutex texture with the game's device; refused before, the game waited for
 *     ever): the importer stays its own device's timeline and the bridge mirrors the two values - a thread a direction
 *     waits (50 ms at a time) for the one to pass what it last saw and signals the other from the host up to it, so a
 *     signal on either device (host or GPU) reaches the other, a few tens of microseconds later. The mirror keeps the
 *     exporter's semaphore alive (one name) and ends, its threads joined, when the importer is destroyed or either
 *     device goes.
 * Nothing changes where the driver exports opaque fds itself, for binary semaphores, or for other handle types
 * (sync fds of the window system and dma-bufs go their own way). A temporary import is kept as a permanent one.
 * VKBRIDGE_SEMSHARE=0 turns it off. VKBRIDGE_FAKE_MISSING=semexport (host tests) imitates the refusal beneath it.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int vkb_memfd(const char *name, size_t size); /* server_memory.c */

#define OPQ VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
#define BOTH_WAYS (VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT)

static const void *chain_find(const void *head, VkStructureType t)
{
    for (const VkBaseInStructure *b = head; b; b = b->pNext)
        if (b->sType == t) return b;
    return NULL;
}

static int timeline_in(const void *chain)
{
    const VkSemaphoreTypeCreateInfo *ti = chain_find(chain, VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    return ti && ti->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
}

/* The driver's answer, with the refusal imitated beneath (host tests). */
static void driver_answer(const vkb_dispatch *real, VkPhysicalDevice pd, const VkPhysicalDeviceExternalSemaphoreInfo *info,
                          VkExternalSemaphoreProperties *props)
{
    real->vkGetPhysicalDeviceExternalSemaphoreProperties(pd, info, props);
    if (info->handleType == OPQ && timeline_in(info->pNext) && vkb_emu_faked("semexport")) {
        props->exportFromImportedHandleTypes = 0;
        props->compatibleHandleTypes = 0;
        props->externalSemaphoreFeatures = 0;
    }
}

static int switch_on(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_SEMSHARE");
    return !(v && !strcmp(v, "0"));
}

static int said_query, said_share, said_refuse;

static void tell_once(int *flag, const char *fmt, unsigned long long a, unsigned long long b)
{
    if (!__atomic_exchange_n(flag, 1, __ATOMIC_RELAXED)) VKB_INFO(fmt, a, b);
}

static VKAPI_ATTR void VKAPI_CALL ss_GetPhysicalDeviceExternalSemaphoreProperties(VkPhysicalDevice pd,
                                                                               const VkPhysicalDeviceExternalSemaphoreInfo *info,
                                                                               VkExternalSemaphoreProperties *props)
{
    driver_answer(&vkb_srv_current_table()->real, pd, info, props);
    if (!switch_on() || info->handleType != OPQ || !timeline_in(info->pNext) ||
        (props->externalSemaphoreFeatures & BOTH_WAYS) == BOTH_WAYS)
        return;
    props->exportFromImportedHandleTypes = OPQ;
    props->compatibleHandleTypes = OPQ;
    props->externalSemaphoreFeatures = BOTH_WAYS;
    if (!__atomic_exchange_n(&said_query, 1, __ATOMIC_RELAXED))
        VKB_INFO("semshare: OPAQUE_FD export of timeline semaphores answered by the bridge (the driver refuses it); shared within a device");
}

void vkb_semshare_instance_install(vkb_srv_table *t)
{
    if (t->real.vkGetPhysicalDeviceExternalSemaphoreProperties && (switch_on() || vkb_emu_faked("semexport")))
        t->dt.vkGetPhysicalDeviceExternalSemaphoreProperties = ss_GetPhysicalDeviceExternalSemaphoreProperties;
}

/* ------------------------------------------------------------------ the device's names */

#define SS_MAGIC 0x48534d454253424bull /* "KBSBEMSH" */

typedef struct ss_sem {
    uint64_t handle;  /* the driver's semaphore */
    int names;        /* the exporter's own name (until destroyed) + its importers */
    int own_gone;     /* the exporter's name was destroyed */
    struct ss_sem *next;
} ss_sem;

typedef struct ss_alias {
    uint64_t importer; /* the importer's own semaphore: kept for its destroy, never used */
    ss_sem *src;
    struct ss_alias *next;
} ss_alias;

typedef struct vkb_semshare {
    pthread_mutex_t lock;
    uint32_t table_id;
    int aliases;      /* read without the lock: 0 = nothing to translate */
    ss_sem *sems;     /* semaphores made for OPAQUE_FD export with the export struct taken off */
    ss_alias *names;
    PFN_vkCreateSemaphore create;
    PFN_vkDestroySemaphore destroy;
    PFN_vkGetSemaphoreFdKHR get_fd;
    PFN_vkImportSemaphoreFdKHR import_fd;
    PFN_vkSignalSemaphore signal;
    PFN_vkGetSemaphoreCounterValue value;
    PFN_vkWaitSemaphores wait;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkQueueBindSparse sparse;
    unsigned long long shared, imported, mirrored;
    vkb_srv_table *table;        /* its device's, for a mirror ending on another device's thread */
    VkDevice dev;                /* for the mirrors (server_semshare.c's own threads) */
    PFN_vkSignalSemaphore real_signal; /* the driver's own: the mirror threads run outside any client call */
    PFN_vkGetSemaphoreCounterValue real_value;
    PFN_vkWaitSemaphores real_wait;
    struct vkb_semshare *gnext;  /* every device's (g_lock) */
} vkb_semshare;

/* ------------------------------------------------------------------ mirrors between devices */

typedef struct ss_mirror {
    vkb_semshare *src, *dst; /* the exporter's device, the importer's */
    uint64_t src_sem, dst_sem;
    struct ss_sem *e;        /* the exporter's record: one name held */
    int stop;
    pthread_t th[2];
    int started;
    struct ss_mirror *next;
} ss_mirror;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static vkb_semshare *g_all;
static ss_mirror *g_mirrors;

/* one direction: a's value passed on to b */
typedef struct {
    ss_mirror *m;
    int back;
} ss_dir;
static ss_dir *dir_of(ss_mirror *m, int back);

static void *mirror_main(void *arg)
{
    ss_dir *dr = arg;
    ss_mirror *m = dr->m;
    vkb_semshare *a = dr->back ? m->dst : m->src, *b = dr->back ? m->src : m->dst;
    VkSemaphore sa = (VkSemaphore)(uintptr_t)(dr->back ? m->dst_sem : m->src_sem);
    VkSemaphore sb = (VkSemaphore)(uintptr_t)(dr->back ? m->src_sem : m->dst_sem);
    while (!__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
        uint64_t va = 0, vb = 0;
        if (a->real_value(a->dev, sa, &va) != VK_SUCCESS) break;
        if (b->real_value(b->dev, sb, &vb) != VK_SUCCESS) break;
        if (va > vb) {
            VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, sb, va};
            if (b->real_signal(b->dev, &si) != VK_SUCCESS) usleep(1000); /* b passed va meanwhile: read again */
            continue;
        }
        uint64_t want = (va > vb ? va : vb) + 1;
        VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &sa, &want};
        VkResult r = a->real_wait(a->dev, &wi, 50000000ull);
        if (r != VK_SUCCESS && r != VK_TIMEOUT) break; /* the device lost: the mirror stops on its own */
    }
    return NULL;
}

static ss_dir *dir_of(ss_mirror *m, int back)
{
    ss_dir *d = malloc(sizeof(*d));
    if (d) d->m = m, d->back = back;
    return d;
}

static void sem_drop(vkb_semshare *ss, VkDevice d, struct ss_sem *e);

/* g_lock held: its threads joined, the exporter's name it held let go, unlinked and freed */
static void mirror_end(ss_mirror *m)
{
    __atomic_store_n(&m->stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < m->started; i++) pthread_join(m->th[i], NULL);
    vkb_srv_table *cur = vkb_srv_current_table(); /* the exporter's device's calls (a destroy) under its own table */
    vkb_srv_set_current_table(m->src->table);
    pthread_mutex_lock(&m->src->lock);
    sem_drop(m->src, m->src->dev, m->e);
    pthread_mutex_unlock(&m->src->lock);
    vkb_srv_set_current_table(cur);
    for (ss_mirror **pp = &g_mirrors; *pp; pp = &(*pp)->next)
        if (*pp == m) {
            *pp = m->next;
            break;
        }
    free(m);
}

static vkb_semshare *ss_of(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t ? t->semshare : NULL;
}

static ss_sem *sem_find(vkb_semshare *ss, uint64_t h) /* lock held */
{
    for (ss_sem *e = ss->sems; e; e = e->next)
        if (e->handle == h) return e;
    return NULL;
}

static ss_alias *alias_find(vkb_semshare *ss, uint64_t h) /* lock held */
{
    for (ss_alias *a = ss->names; a; a = a->next)
        if (a->importer == h) return a;
    return NULL;
}

/* The semaphore a handle names: the exporter's for an importer, itself otherwise. */
static VkSemaphore name_of(vkb_semshare *ss, VkSemaphore s)
{
    if (!__atomic_load_n(&ss->aliases, __ATOMIC_ACQUIRE) || s == VK_NULL_HANDLE) return s;
    pthread_mutex_lock(&ss->lock);
    ss_alias *a = alias_find(ss, (uint64_t)(uintptr_t)s);
    VkSemaphore r = a ? (VkSemaphore)(uintptr_t)a->src->handle : s;
    pthread_mutex_unlock(&ss->lock);
    return r;
}

static void sem_drop(vkb_semshare *ss, VkDevice d, ss_sem *e) /* lock held: one name less; the last one destroys it */
{
    if (--e->names > 0) return;
    for (ss_sem **pp = &ss->sems; *pp; pp = &(*pp)->next)
        if (*pp == e) {
            *pp = e->next;
            break;
        }
    ss->destroy(d, (VkSemaphore)(uintptr_t)e->handle, NULL);
    free(e);
}

static VKAPI_ATTR VkResult VKAPI_CALL ss_CreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a,
                                                        VkSemaphore *out)
{
    vkb_semshare *ss = ss_of();
    const VkExportSemaphoreCreateInfo *ex = chain_find(ci->pNext, VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO);
    if (!ss || !ex || ex->handleTypes != OPQ || !timeline_in(ci->pNext)) return ss ? ss->create(d, ci, a, out) : VK_ERROR_INITIALIZATION_FAILED;
    /* the chain copied without the export struct (only its headers: the structs themselves are the app's) */
    VkSemaphoreTypeCreateInfo hdr[16];
    unsigned n = 0;
    VkSemaphoreCreateInfo c = *ci;
    const void **link = &c.pNext;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if ((const void *)b == (const void *)ex) continue;
        if (b->sType != VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO || n >= 16) {
            *link = b; /* the rest as it is */
            link = NULL;
            break;
        }
        VkSemaphoreTypeCreateInfo *ti = &hdr[n++];
        *ti = *(const VkSemaphoreTypeCreateInfo *)b;
        *link = ti;
        link = &ti->pNext;
    }
    if (link) *link = NULL;
    VkResult r = ss->create(d, &c, a, out);
    if (r != VK_SUCCESS) return r;
    ss_sem *e = calloc(1, sizeof(*e));
    if (!e) {
        ss->destroy(d, *out, a);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    e->handle = (uint64_t)(uintptr_t)*out;
    e->names = 1;
    pthread_mutex_lock(&ss->lock);
    e->next = ss->sems;
    ss->sems = e;
    pthread_mutex_unlock(&ss->lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL ss_DestroySemaphore(VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a)
{
    vkb_semshare *ss = ss_of();
    if (!ss || s == VK_NULL_HANDLE) {
        if (ss) ss->destroy(d, s, a);
        return;
    }
    if (__atomic_load_n(&g_mirrors, __ATOMIC_ACQUIRE)) { /* an importer of another device's semaphore: its mirror ends first */
        pthread_mutex_lock(&g_lock);
        for (ss_mirror *m = g_mirrors, *nx; m; m = nx) {
            nx = m->next;
            if (m->dst == ss && m->dst_sem == (uint64_t)(uintptr_t)s) mirror_end(m);
        }
        pthread_mutex_unlock(&g_lock);
    }
    pthread_mutex_lock(&ss->lock);
    uint64_t h = (uint64_t)(uintptr_t)s;
    for (ss_alias **pp = &ss->names; *pp; pp = &(*pp)->next) {
        ss_alias *al = *pp;
        if (al->importer != h) continue;
        *pp = al->next;
        __atomic_sub_fetch(&ss->aliases, 1, __ATOMIC_RELEASE);
        sem_drop(ss, d, al->src);
        free(al);
        pthread_mutex_unlock(&ss->lock);
        ss->destroy(d, s, a); /* the importer's own, never used */
        return;
    }
    ss_sem *e = sem_find(ss, h);
    if (e && !e->own_gone) {
        e->own_gone = 1;
        sem_drop(ss, d, e); /* destroyed here when no importer names it */
        pthread_mutex_unlock(&ss->lock);
        return;
    }
    pthread_mutex_unlock(&ss->lock);
    ss->destroy(d, s, a);
}

typedef struct {
    uint64_t magic, table, handle, pad;
} ss_token;

static VKAPI_ATTR VkResult VKAPI_CALL ss_GetSemaphoreFdKHR(VkDevice d, const VkSemaphoreGetFdInfoKHR *gi, int *fd)
{
    vkb_semshare *ss = ss_of();
    if (!ss) return VK_ERROR_INITIALIZATION_FAILED;
    if (gi->handleType != OPQ) return ss->get_fd ? ss->get_fd(d, gi, fd) : VK_ERROR_INVALID_EXTERNAL_HANDLE;
    pthread_mutex_lock(&ss->lock);
    ss_alias *al = alias_find(ss, (uint64_t)(uintptr_t)gi->semaphore);
    ss_sem *e = al ? al->src : sem_find(ss, (uint64_t)(uintptr_t)gi->semaphore);
    ss_token tk = {SS_MAGIC, ss->table_id, e ? e->handle : 0, 0};
    pthread_mutex_unlock(&ss->lock);
    if (!e) return ss->get_fd ? ss->get_fd(d, gi, fd) : VK_ERROR_INVALID_EXTERNAL_HANDLE;
    int m = vkb_memfd("vkb-semshare", sizeof(ss_token)); /* the syscall: bionic at API 26 has no wrapper */
    if (m < 0) return VK_ERROR_TOO_MANY_OBJECTS;
    if (write(m, &tk, sizeof(tk)) != (ssize_t)sizeof(tk)) {
        close(m);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    *fd = m;
    __atomic_add_fetch(&ss->shared, 1, __ATOMIC_RELAXED);
    tell_once(&said_share, "semshare: a timeline semaphore exported as an opaque fd by the bridge (device %llu, first of %llu)",
              (unsigned long long)ss->table_id, __atomic_load_n(&ss->shared, __ATOMIC_RELAXED));
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ss_ImportSemaphoreFdKHR(VkDevice d, const VkImportSemaphoreFdInfoKHR *ii)
{
    vkb_semshare *ss = ss_of();
    if (!ss) return VK_ERROR_INITIALIZATION_FAILED;
    ss_token tk;
    if (ii->handleType != OPQ || ii->fd < 0 || pread(ii->fd, &tk, sizeof(tk), 0) != (ssize_t)sizeof(tk) || tk.magic != SS_MAGIC)
        return ss->import_fd ? ss->import_fd(d, ii) : VK_ERROR_INVALID_EXTERNAL_HANDLE;
    if (tk.table != ss->table_id) {
        /* another device of this server: mirrored (see the header) */
        uint64_t imp = (uint64_t)(uintptr_t)ii->semaphore;
        pthread_mutex_lock(&g_lock);
        vkb_semshare *src = g_all;
        while (src && src->table_id != tk.table) src = src->gnext;
        ss_sem *e = NULL;
        if (src && src->real_value && src->real_wait && src->real_signal && ss->real_value && ss->real_wait && ss->real_signal) {
            pthread_mutex_lock(&src->lock);
            if ((e = sem_find(src, tk.handle))) e->names++;
            pthread_mutex_unlock(&src->lock);
        }
        ss_mirror *m = e ? calloc(1, sizeof(*m)) : NULL;
        if (!m) {
            if (e) {
                pthread_mutex_lock(&src->lock);
                sem_drop(src, src->dev, e);
                pthread_mutex_unlock(&src->lock);
            }
            pthread_mutex_unlock(&g_lock);
            tell_once(&said_refuse, "semshare: an opaque fd of device %llu refused on device %llu (its semaphore or device is gone)",
                      (unsigned long long)tk.table, (unsigned long long)ss->table_id);
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        }
        m->src = src, m->dst = ss, m->src_sem = tk.handle, m->dst_sem = imp, m->e = e;
        int first_pair = 1; /* said once per device pair (an in-app server lives across sessions: once per process hid it) */
        for (ss_mirror *o = g_mirrors; o; o = o->next)
            if (o->src == src && o->dst == ss) first_pair = 0;
        uint64_t vs = 0, vd = 0; /* the importer starts at the exporter's value */
        if (src->real_value(src->dev, (VkSemaphore)(uintptr_t)tk.handle, &vs) == VK_SUCCESS &&
            ss->real_value(ss->dev, ii->semaphore, &vd) == VK_SUCCESS && vs > vd) {
            VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, NULL, ii->semaphore, vs};
            ss->real_signal(ss->dev, &si);
        }
        for (int i = 0; i < 2; i++) {
            ss_dir *dr = dir_of(m, i);
            if (!dr || pthread_create(&m->th[i], NULL, mirror_main, dr) != 0) {
                free(dr);
                break;
            }
            m->started++;
        }
        m->next = g_mirrors;
        __atomic_store_n(&g_mirrors, m, __ATOMIC_RELEASE);
        if (m->started < 2) {
            mirror_end(m);
            pthread_mutex_unlock(&g_lock);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        pthread_mutex_unlock(&g_lock);
        close(ii->fd); /* an import that succeeds owns the fd */
        __atomic_add_fetch(&ss->imported, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&ss->mirrored, 1, __ATOMIC_RELAXED);
        if (first_pair)
            VKB_INFO("semshare: a timeline semaphore of device %llu imported on device %llu: mirrored (the bridge copies its value both ways)",
                     (unsigned long long)tk.table, (unsigned long long)ss->table_id);
        return VK_SUCCESS;
    }
    pthread_mutex_lock(&ss->lock);
    ss_sem *e = sem_find(ss, tk.handle);
    uint64_t imp = (uint64_t)(uintptr_t)ii->semaphore;
    if (!e || e->handle == imp || alias_find(ss, imp)) {
        pthread_mutex_unlock(&ss->lock);
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    ss_alias *al = calloc(1, sizeof(*al));
    if (!al) {
        pthread_mutex_unlock(&ss->lock);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    al->importer = imp;
    al->src = e;
    e->names++;
    al->next = ss->names;
    ss->names = al;
    __atomic_add_fetch(&ss->aliases, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&ss->lock);
    close(ii->fd); /* an import that succeeds owns the fd */
    __atomic_add_fetch(&ss->imported, 1, __ATOMIC_RELAXED);
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL ss_SignalSemaphore(VkDevice d, const VkSemaphoreSignalInfo *si)
{
    vkb_semshare *ss = ss_of();
    VkSemaphoreSignalInfo c = *si;
    c.semaphore = name_of(ss, si->semaphore);
    return ss->signal(d, &c);
}

static VKAPI_ATTR VkResult VKAPI_CALL ss_GetSemaphoreCounterValue(VkDevice d, VkSemaphore s, uint64_t *v)
{
    vkb_semshare *ss = ss_of();
    return ss->value(d, name_of(ss, s), v);
}

/* A copy of an array of semaphores with importers named as their exporters (NULL: none of them is an importer). */
static VkSemaphore *names_of(vkb_semshare *ss, uint32_t n, const VkSemaphore *in)
{
    if (!n || !__atomic_load_n(&ss->aliases, __ATOMIC_ACQUIRE)) return NULL;
    VkSemaphore *o = NULL;
    for (uint32_t i = 0; i < n; i++) {
        VkSemaphore r = name_of(ss, in[i]);
        if (r == in[i] && !o) continue;
        if (!o) {
            o = malloc(n * sizeof(*o));
            if (!o) return NULL;
            memcpy(o, in, n * sizeof(*o));
        }
        o[i] = r;
    }
    return o;
}

static VKAPI_ATTR VkResult VKAPI_CALL ss_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
    vkb_semshare *ss = ss_of();
    VkSemaphore *o = names_of(ss, wi->semaphoreCount, wi->pSemaphores);
    if (!o) return ss->wait(d, wi, timeout);
    VkSemaphoreWaitInfo c = *wi;
    c.pSemaphores = o;
    VkResult r = ss->wait(d, &c, timeout);
    free(o);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ss_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    vkb_semshare *ss = ss_of();
    if (!__atomic_load_n(&ss->aliases, __ATOMIC_ACQUIRE) || !n) return ss->submit(q, n, si, f);
    VkSubmitInfo *c = malloc(n * sizeof(*c));
    VkSemaphore **keep = calloc(2 * (size_t)n, sizeof(*keep));
    if (!c || !keep) {
        free(c);
        free(keep);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    for (uint32_t i = 0; i < n; i++) {
        c[i] = si[i];
        if ((keep[2 * i] = names_of(ss, si[i].waitSemaphoreCount, si[i].pWaitSemaphores))) c[i].pWaitSemaphores = keep[2 * i];
        if ((keep[2 * i + 1] = names_of(ss, si[i].signalSemaphoreCount, si[i].pSignalSemaphores)))
            c[i].pSignalSemaphores = keep[2 * i + 1];
    }
    VkResult r = ss->submit(q, n, c, f);
    for (uint32_t i = 0; i < 2 * n; i++) free(keep[i]);
    free(keep);
    free(c);
    return r;
}

static VkSemaphoreSubmitInfo *infos_of(vkb_semshare *ss, uint32_t n, const VkSemaphoreSubmitInfo *in)
{
    VkSemaphoreSubmitInfo *o = NULL;
    for (uint32_t i = 0; i < n; i++) {
        VkSemaphore r = name_of(ss, in[i].semaphore);
        if (r == in[i].semaphore && !o) continue;
        if (!o) {
            o = malloc(n * sizeof(*o));
            if (!o) return NULL;
            memcpy(o, in, n * sizeof(*o));
        }
        o[i].semaphore = r;
    }
    return o;
}

static VKAPI_ATTR VkResult VKAPI_CALL ss_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    vkb_semshare *ss = ss_of();
    if (!__atomic_load_n(&ss->aliases, __ATOMIC_ACQUIRE) || !n) return ss->submit2(q, n, si, f);
    VkSubmitInfo2 *c = malloc(n * sizeof(*c));
    VkSemaphoreSubmitInfo **keep = calloc(2 * (size_t)n, sizeof(*keep));
    if (!c || !keep) {
        free(c);
        free(keep);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    for (uint32_t i = 0; i < n; i++) {
        c[i] = si[i];
        if ((keep[2 * i] = infos_of(ss, si[i].waitSemaphoreInfoCount, si[i].pWaitSemaphoreInfos))) c[i].pWaitSemaphoreInfos = keep[2 * i];
        if ((keep[2 * i + 1] = infos_of(ss, si[i].signalSemaphoreInfoCount, si[i].pSignalSemaphoreInfos)))
            c[i].pSignalSemaphoreInfos = keep[2 * i + 1];
    }
    VkResult r = ss->submit2(q, n, c, f);
    for (uint32_t i = 0; i < 2 * n; i++) free(keep[i]);
    free(keep);
    free(c);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL ss_QueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo *bi, VkFence f)
{
    vkb_semshare *ss = ss_of();
    if (!__atomic_load_n(&ss->aliases, __ATOMIC_ACQUIRE) || !n) return ss->sparse(q, n, bi, f);
    VkBindSparseInfo *c = malloc(n * sizeof(*c));
    VkSemaphore **keep = calloc(2 * (size_t)n, sizeof(*keep));
    if (!c || !keep) {
        free(c);
        free(keep);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    for (uint32_t i = 0; i < n; i++) {
        c[i] = bi[i];
        if ((keep[2 * i] = names_of(ss, bi[i].waitSemaphoreCount, bi[i].pWaitSemaphores))) c[i].pWaitSemaphores = keep[2 * i];
        if ((keep[2 * i + 1] = names_of(ss, bi[i].signalSemaphoreCount, bi[i].pSignalSemaphores)))
            c[i].pSignalSemaphores = keep[2 * i + 1];
    }
    VkResult r = ss->sparse(q, n, c, f);
    for (uint32_t i = 0; i < 2 * n; i++) free(keep[i]);
    free(keep);
    free(c);
    return r;
}

/* On where the driver refuses OPAQUE_FD export of timelines (asked once per device) and the device has what it needs. */
void vkb_semshare_device_init(vkb_srv_table *t)
{
    if (!switch_on() || !t->real.vkGetPhysicalDeviceExternalSemaphoreProperties || !t->dt.vkCreateSemaphore ||
        !t->dt.vkDestroySemaphore || !t->dt.vkSignalSemaphore || !t->dt.vkGetSemaphoreCounterValue || !t->dt.vkWaitSemaphores ||
        !t->dt.vkQueueSubmit || !t->physical)
        return;
    VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkPhysicalDeviceExternalSemaphoreInfo qi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, &ti, OPQ};
    VkExternalSemaphoreProperties qp = {VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    driver_answer(&t->real, t->physical, &qi, &qp);
    if ((qp.externalSemaphoreFeatures & BOTH_WAYS) == BOTH_WAYS) return; /* the driver's own */
    vkb_semshare *ss = calloc(1, sizeof(*ss));
    if (!ss) return;
    pthread_mutex_init(&ss->lock, NULL);
    ss->table_id = t->id;
    ss->create = t->dt.vkCreateSemaphore;
    ss->destroy = t->dt.vkDestroySemaphore;
    ss->get_fd = t->dt.vkGetSemaphoreFdKHR;
    ss->import_fd = t->dt.vkImportSemaphoreFdKHR;
    ss->signal = t->dt.vkSignalSemaphore;
    ss->value = t->dt.vkGetSemaphoreCounterValue;
    ss->wait = t->dt.vkWaitSemaphores;
    ss->submit = t->dt.vkQueueSubmit;
    ss->submit2 = t->dt.vkQueueSubmit2;
    ss->sparse = t->dt.vkQueueBindSparse;
    ss->dev = t->device;
    ss->table = t;
    ss->real_signal = t->real.vkSignalSemaphore;
    ss->real_value = t->real.vkGetSemaphoreCounterValue;
    ss->real_wait = t->real.vkWaitSemaphores;
    pthread_mutex_lock(&g_lock);
    ss->gnext = g_all;
    g_all = ss;
    pthread_mutex_unlock(&g_lock);
    t->semshare = ss;
    t->dt.vkCreateSemaphore = ss_CreateSemaphore;
    t->dt.vkDestroySemaphore = ss_DestroySemaphore;
    t->dt.vkGetSemaphoreFdKHR = ss_GetSemaphoreFdKHR;
    t->dt.vkImportSemaphoreFdKHR = ss_ImportSemaphoreFdKHR;
    t->dt.vkSignalSemaphore = ss_SignalSemaphore;
    t->dt.vkGetSemaphoreCounterValue = ss_GetSemaphoreCounterValue;
    t->dt.vkWaitSemaphores = ss_WaitSemaphores;
    t->dt.vkQueueSubmit = ss_QueueSubmit;
    if (ss->submit2) t->dt.vkQueueSubmit2 = ss_QueueSubmit2;
    if (ss->sparse) t->dt.vkQueueBindSparse = ss_QueueBindSparse;
}

/* As the device goes (vkDestroyDevice, or its process ended without it): the semaphores only this layer kept alive (their
 * exporter's name destroyed while an importer still named them) go to the driver now; the app's own leftovers are the
 * leftover tracker's (server_children.c), never destroyed here. */
void vkb_semshare_device_destroy(vkb_srv_table *t)
{
    vkb_semshare *ss = t->semshare;
    if (!ss) return;
    t->semshare = NULL;
    pthread_mutex_lock(&g_lock); /* its mirrors end (threads joined) before anything of it goes; then it leaves the list */
    for (ss_mirror *m = g_mirrors, *nx; m; m = nx) {
        nx = m->next;
        if (m->src == ss || m->dst == ss) mirror_end(m);
    }
    for (vkb_semshare **pp = &g_all; *pp; pp = &(*pp)->gnext)
        if (*pp == ss) {
            *pp = ss->gnext;
            break;
        }
    pthread_mutex_unlock(&g_lock);
    unsigned long kept = 0;
    while (ss->names) {
        ss_alias *al = ss->names;
        ss->names = al->next;
        free(al);
    }
    while (ss->sems) {
        ss_sem *e = ss->sems;
        ss->sems = e->next;
        if (e->own_gone) {
            ss->destroy(t->device, (VkSemaphore)(uintptr_t)e->handle, NULL);
            kept++;
        }
        free(e);
    }
    if (ss->shared || ss->imported || kept)
        VKB_INFO("semshare: device %u: %llu opaque fd(s) given, %llu imported (%llu from another device, mirrored), %lu semaphore(s) kept for "
                 "importers destroyed with it",
                 ss->table_id, ss->shared, ss->imported, ss->mirrored, kept);
    pthread_mutex_destroy(&ss->lock);
    free(ss);
}
