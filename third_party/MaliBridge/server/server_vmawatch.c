/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * VMAWATCH: the server's memory mappings watched, named and kept under the kernel's limit (GitHub #107 family).
 *
 * One server process holds the driver objects of every client (games, Steam's browser, Xwayland), so their mappings add up.
 * The player logs hold 11 sessions (10 cases; Mali-G925, G720, G57 and newer) where the count reached vm.max_map_count
 * (65,530 on Android) and Arm's driver aborted inside whatever call came next (vkBeginCommandBuffer, vkCmdBeginRendering,
 * vkCreateGraphicsPipelines, vkAllocateCommandBuffers...): status 134, the whole session gone, every client with it.
 * In one, the count went 14,809 -> 43,364 in about a second.
 *   - The count is read by a thread of its own: every 5 s, every 1 s past 10,000, every 100 ms past 30,000 (a read of
 *     /proc/self/maps at 30k mappings costs ~5-15 ms; nothing is read more often than that).
 *   - Past 10,000, 20,000 and 40,000 (once each) the mappings are named: one line with the kinds that hold the most
 *     (the driver's /dev/mali0, scudo's, dma-bufs, memfds, other anonymous ones, files), so a log says what grew.
 *   - Near the limit (6,000 below it) the calls that make new driver objects are refused with
 *     VK_ERROR_OUT_OF_DEVICE_MEMORY (memory, images, buffers, command pools and buffers, beginning a command buffer,
 *     descriptor pools, pipelines) until the count is 12,000 below it again: the client that asks gets an error it can
 *     handle or die of alone, instead of the driver aborting the server for everyone. Each refusal period is logged.
 *     The bridge's own layers beneath are not refused (installed just beneath the failed-begin layer, which leaves a
 *     command buffer the driver would not begin out of submits).
 *   - Near the limit (6,000 below it) the program that made the most driver objects in the last seconds is ENDED instead
 *     (VKBRIDGE_VMA_END, on by default): its devices stopped (every request answered as lost, never reaching the driver) and its
 *     connections closed (vkb_srv_end_proc), and if it is still there 5 s later it is killed. A plain-words line for the app goes
 *     to vkbridge-notice.txt in the session folder. Why: Clair Obscur on a Mali-G925 tablet (12-10): the refusals below reached
 *     DXVK's command thread, which died on them; the game's render thread then waited for a query nothing would ever finish -
 *     a frozen game, no message, until the player killed it. Ending the program that grows frees its mappings for the others
 *     (Steam, the compositor) and tells the player why. At most one program per 30 s, and only while the count still grows
 *     (1,000 more than at the last end); the refusals stay as the last resort 2,000 below the limit (VKBRIDGE_VMA_HARD=<n>: from n,
 *     host tests). VKBRIDGE_VMA_END=0: the refusals from 6,000 below, as before.
 * VKBRIDGE_VMA_GUARD=0: no refusals and no ends (the count and the names still logged). VKBRIDGE_VMA_LIMIT=<n> (host tests) takes n as
 * the limit; VKBRIDGE_VMA_NAME_AT=<n> names the mappings past n too (host tests).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MARGIN_ON 6000
#define MARGIN_OFF 12000

static long limit_n = -1;
static int guard_on = 1, refusing, started;
static int end_on = 1;      /* VKBRIDGE_VMA_END: end the heaviest program near the limit (default) */
static long hard_at;        /* refusals for every program from here (end_on), else from on_at */

/* Driver objects made per program lately (the hooks below), halved every second by the watch thread: the program that grows. */
#define VW_SLOTS 32
typedef struct {
    int pid;                /* 0 = free, -1 = being filled */
    long made;              /* atomic */
    long grew;              /* atomic: objects made less objects freed, lately (halved with made): what is kept, not what is
                               made and freed again each frame (Steam's web helper makes ~150 buffers a second and frees them) */
    char comm[32];
    char appid[24];
} vw_slot;
static vw_slot slots[VW_SLOTS];
static long name_at_extra = -1;
static long on_at, off_at; /* refusals from on_at, until under off_at */
static unsigned long long refused_calls;

static long read_long(const char *path)
{
    char b[64];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    return strtol(b, NULL, 10);
}

/* The kind of one /proc/self/maps line (its path field). */
enum { K_MALI, K_SCUDO, K_DMABUF, K_MEMFD, K_ANON_NAMED, K_ANON, K_SO, K_FILE, K_OTHER, K_N };
static const char *kind_name[K_N] = {"/dev/mali0", "scudo", "dma-buf", "memfd", "named anonymous", "anonymous", ".so files",
                                     "other files", "stack/heap/vdso"};

static int kind_of(const char *path)
{
    if (!*path) return K_ANON;
    if (!strncmp(path, "/dev/mali", 9)) return K_MALI;
    if (!strncmp(path, "[anon:scudo", 11)) return K_SCUDO;
    if (strstr(path, "dmabuf") || strstr(path, "dma_buf")) return K_DMABUF;
    if (!strncmp(path, "/memfd:", 7)) return K_MEMFD;
    if (!strncmp(path, "[anon:", 6)) return K_ANON_NAMED;
    if (path[0] == '[') return K_OTHER;
    if (strstr(path, ".so")) return K_SO;
    return K_FILE;
}

/* Lines of /proc/self/maps; with counts, each line's kind counted too. */
static long count_maps(long counts[K_N])
{
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    static char buf[1 << 16];
    char line[512];
    size_t ll = 0;
    long n = 0;
    ssize_t r;
    while ((r = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < r; i++) {
            if (buf[i] != '\n') {
                if (counts && ll < sizeof(line) - 1) line[ll++] = buf[i];
                continue;
            }
            n++;
            if (counts) {
                line[ll] = 0;
                /* address perms offset dev inode path: the path is after the fifth field */
                const char *p = line;
                for (int f = 0; f < 5 && p; f++) {
                    p = strchr(p, ' ');
                    while (p && *p == ' ') p++;
                }
                counts[kind_of(p ? p : "")]++;
            }
            ll = 0;
        }
    }
    close(fd);
    return r < 0 ? -1 : n;
}

static void name_them(long n, long at)
{
    long c[K_N] = {0};
    long total = count_maps(c);
    char out[512];
    int k = 0;
    for (int shown = 0; shown < 6; shown++) {
        int best = -1;
        for (int i = 0; i < K_N; i++)
            if (c[i] > 0 && (best < 0 || c[i] > c[best])) best = i;
        if (best < 0) break;
        k += snprintf(out + k, sizeof(out) - (size_t)k, "%s%s %ld", shown ? ", " : "", kind_name[best], c[best]);
        c[best] = 0;
        if (k >= (int)sizeof(out) - 40) break;
    }
    long vsz = 0;
    {
        char b[4096];
        int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
        ssize_t r = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
        if (fd >= 0) close(fd);
        if (r > 0) {
            b[r] = 0;
            const char *p = strstr(b, "VmSize:");
            if (p) vsz = strtol(p + 7, NULL, 10);
        }
    }
    VKB_WARN("memory mappings past %ld: %ld now (limit %ld), VmSize %ld MB; most: %s", at, total > 0 ? total : n, limit_n, vsz / 1024, out);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* The app's line in the session folder (the channel the app reads, as vkbridge-perf-state.txt): one line per end. */
static void notice(int pid, const char *comm, const char *appid)
{
    char dir[600], path[700];
    if (!vkb_report_dir(dir, sizeof(dir)) || !dir[0]) return;
    snprintf(path, sizeof(path), "%s/vkbridge-notice.txt", dir);
    FILE *f = fopen(path, "ae");
    if (!f) return;
    fprintf(f, "pid=%d comm=%s appid=%s t=%.1f kind=ended-memory-slots text=The game was stopped because it ran out of memory slots on this "
               "device.\n", pid, comm, appid[0] ? appid : "-", now_s());
    fclose(f);
}

/* Programs never ended: the session's own (the compositor, X, Steam and its web helper, the desktop, the overlay, the app's helpers).
 * When one of them is the one that grows, the refusals come back from 6,000 below the limit as before and a line names it. */
static int infra(const char *comm)
{
    static const char *const names[] = {"gamescope", "Xwayland", "steam", "kwin", "plasmashell", "mangoapp", "xdg-desktop", "droiddeck",
                                        "vulkaninfo", "gldriverquery"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strncmp(comm, names[i], strlen(names[i]))) return 1;
    return 0;
}

static int infra_grows; /* the program that grows is infrastructure: refusals from on_at (as VKBRIDGE_VMA_END=0) */
static double end_cool_until, kill_at, decay_at;
static long end_last_n;
static int kill_pid;

/* Near the limit: the program that made the most driver objects lately is ended (VKBRIDGE_VMA_END); killed 5 s later if still there. */
static void end_check(long n)
{
    double t = now_s();
    if (t >= decay_at) { /* "lately": halved every second */
        decay_at = t + 1;
        for (int i = 0; i < VW_SLOTS; i++) {
            long m = __atomic_load_n(&slots[i].made, __ATOMIC_RELAXED);
            if (m) __atomic_store_n(&slots[i].made, m / 2, __ATOMIC_RELAXED);
            /* not while calls are refused: a refused create keeps nothing, so 'grew' would decay to 0 for every program and the
             * ranking by what each kept would be lost exactly when it is used (the infrastructure grower, refused like the game,
             * fell under 4 and the game was ended again, vmawatch_test step 7); frozen, it says what each kept before */
            long g = __atomic_load_n(&slots[i].grew, __ATOMIC_RELAXED);
            if (g && !__atomic_load_n(&refusing, __ATOMIC_ACQUIRE)) __atomic_store_n(&slots[i].grew, g / 2, __ATOMIC_RELAXED);
        }
    }
    if (kill_pid && t >= kill_at) {
        if (kill(kill_pid, 0) == 0) {
            VKB_WARN("memory mappings: pid %d still there 5 s after it was ended: killed", kill_pid);
            kill(kill_pid, SIGKILL);
        }
        kill_pid = 0;
    }
    if (n < on_at) {
        __atomic_store_n(&infra_grows, 0, __ATOMIC_RELAXED);
        return;
    }
    if (t < end_cool_until || (end_last_n && n < end_last_n + 1000)) return;
    int best = -1, ibest = -1, igbest = -1;
    long bm = 3, ibm = 3; /* at least 4 objects lately (~2 a second, halved each second): a program that grows, not one that is just there */
    long igm = 3;          /* the infrastructure that KEEPS the most objects lately (grew), at least 4 */
    for (int i = 0; i < VW_SLOTS; i++) {
        int pid = __atomic_load_n(&slots[i].pid, __ATOMIC_ACQUIRE);
        long m = __atomic_load_n(&slots[i].made, __ATOMIC_RELAXED);
        long g = __atomic_load_n(&slots[i].grew, __ATOMIC_RELAXED);
        if (pid <= 0 || kill(pid, 0) != 0) continue;
        if (infra(slots[i].comm)) {
            if (m > ibm) ibest = i, ibm = m;
            if (g > igm) igbest = i, igm = g;
        } else if (m > bm) best = i, bm = m;
    }
    /* the infrastructure keeps more new objects than the game does (Xwayland's 4594 descriptor pools, a player log, G57): the game
     * is not the one that grows, so it is not ended; compared by what each kept lately, not by what each made (made and freed
     * again each frame is no growth) */
    long bg = best >= 0 ? __atomic_load_n(&slots[best].grew, __ATOMIC_RELAXED) : 0;
    if (best >= 0 && igbest >= 0 && igm > bg) {
        if (!__atomic_exchange_n(&infra_grows, 1, __ATOMIC_RELAXED))
            VKB_WARN("memory mappings: %ld of the limit %ld: the program that grows is pid %d (%s, %ld driver objects kept lately), "
                     "infrastructure, not ended; pid %d (%s, %ld kept lately) grows less and is not ended either: calls that make "
                     "driver objects are refused from %ld as before", n, limit_n, slots[igbest].pid, slots[igbest].comm, igm,
                     slots[best].pid, slots[best].comm, bg, on_at);
        return;
    }
    if (best < 0) {
        if (ibest >= 0 && !__atomic_exchange_n(&infra_grows, 1, __ATOMIC_RELAXED))
            VKB_WARN("memory mappings: %ld of the limit %ld: the program that grows is pid %d (%s, %ld driver objects made lately), "
                     "infrastructure, not ended: calls that make driver objects are refused from %ld as before", n, limit_n,
                     slots[ibest].pid, slots[ibest].comm, ibm, on_at);
        return;
    }
    __atomic_store_n(&infra_grows, 0, __ATOMIC_RELAXED);
    vw_slot *sl = &slots[best];
    int pid = sl->pid;
    end_cool_until = t + 30;
    end_last_n = n;
    int devs = vkb_srv_end_proc(pid, "memory mappings at the limit");
    VKB_ERR("memory mappings: %ld of the limit %ld: ended pid %d (%s, steam%s: %ld driver objects made lately, the most of any program; "
            "%d device(s) stopped: they answer as lost, the other programs go on) instead of refusing calls to every program "
            "(VKBRIDGE_VMA_END=0: refusals as before)", n, limit_n, pid, sl->comm, sl->appid[0] ? sl->appid : "-", bm, devs);
    notice(pid, sl->comm, sl->appid);
    __atomic_store_n(&sl->made, 0, __ATOMIC_RELAXED);
    kill_pid = pid;
    kill_at = t + 5;
}

/* the last count the watch thread read (0 before its first read): server_cbpool.c keeps fewer spare command buffers past a line */
static long last_count;
long vkb_vmawatch_count(void) { return __atomic_load_n(&last_count, __ATOMIC_RELAXED); }

static void *watch(void *arg)
{
    (void)arg;
    static const long marks[] = {10000, 20000, 40000};
    int named[4] = {0};
    double since = 0;
    for (;;) {
        long n = count_maps(NULL);
        __atomic_store_n(&last_count, n, __ATOMIC_RELAXED);
        if (n < 0) return NULL;
        for (int i = 0; i < 3; i++)
            if (!named[i] && n >= marks[i]) named[i] = 1, name_them(n, marks[i]);
        if (name_at_extra > 0 && !named[3] && n >= name_at_extra) named[3] = 1, name_them(n, name_at_extra);
        { /* past 5,000: the count and the driver's share every 30 s (or on a jump of 2,000), for the memkind lines beside it */
            static double last_t, lc_t;
            static long last_n;
            double t = now_s();
            if (n >= 5000 && (t - last_t >= 30 || n - last_n >= 2000 || last_n - n >= 2000)) {
                long c[K_N] = {0};
                count_maps(c);
                VKB_INFO("memory mappings: %ld (/dev/mali0 %ld, scudo %ld, dma-buf %ld, memfd %ld, anonymous %ld)", n, c[K_MALI], c[K_SCUDO],
                         c[K_DMABUF], c[K_MEMFD], c[K_ANON] + c[K_ANON_NAMED]);
                vkb_livecount_log(); /* the driver's live objects beside it (server_livecount.c): which kind grows with the mappings */
                last_t = t;
                last_n = n;
                lc_t = t;
            }
            /* below 5,000 (no mappings line) every 5 min; VKBRIDGE_LIVECOUNT_EVERY=<s> (host tests) every s seconds */
            int every = vkb_livecount_every();
            if (t - lc_t >= (every ? every : 300)) {
                vkb_livecount_log();
                lc_t = t;
            }
        }
        if (guard_on && end_on) end_check(n);
        int was = __atomic_load_n(&refusing, __ATOMIC_RELAXED);
        if (guard_on && !was && n >= (end_on && !__atomic_load_n(&infra_grows, __ATOMIC_RELAXED) ? hard_at : on_at)) {
            __atomic_store_n(&refusing, 1, __ATOMIC_RELEASE);
            since = now_s();
            VKB_WARN("memory mappings: %ld of the limit %ld: calls that make driver objects are refused (VK_ERROR_OUT_OF_DEVICE_MEMORY) "
                     "until %ld, instead of the driver aborting the server for every client",
                     n, limit_n, off_at);
            if (!named[3]) named[3] = 1, name_them(n, on_at);
        } else if (was && n < off_at) {
            __atomic_store_n(&refusing, 0, __ATOMIC_RELEASE);
            VKB_WARN("memory mappings: %ld again: calls made as before; %llu refused in %.1f s", n,
                     __atomic_load_n(&refused_calls, __ATOMIC_RELAXED), now_s() - since);
        }
        useconds_t us = n >= 30000 ? 100000 : n >= 10000 ? 1000000 : 5000000;
        if (name_at_extra > 0 || limit_n < 30000) us = 100000; /* host tests: a small limit is reached at once */
        if (vkb_livecount_every() && us > 200000) us = 200000; /* host tests: the live objects line on time */
        usleep(us);
    }
    return NULL;
}

static void start_once(void)
{
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    const char *v = vkb_srv_env("VKBRIDGE_VMA_GUARD");
    guard_on = !(v && !strcmp(v, "0"));
    v = vkb_srv_env("VKBRIDGE_VMA_LIMIT");
    limit_n = v && *v ? strtol(v, NULL, 10) : read_long("/proc/sys/vm/max_map_count");
    if (limit_n <= 0) limit_n = 65530;
    v = vkb_srv_env("VKBRIDGE_VMA_NAME_AT");
    name_at_extra = v && *v ? strtol(v, NULL, 10) : -1;
    on_at = limit_n - MARGIN_ON;
    off_at = limit_n - MARGIN_OFF;
    v = vkb_srv_env("VKBRIDGE_VMA_END");
    end_on = !(v && !strcmp(v, "0"));
    v = vkb_srv_env("VKBRIDGE_VMA_HARD");
    hard_at = v && *v ? strtol(v, NULL, 10) : limit_n - 2000;
    if (off_at < on_at / 2) off_at = on_at / 2; /* a small test limit */
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &a, watch, NULL)) VKB_WARN("memory mappings: the watch thread did not start");
    pthread_attr_destroy(&a);
    if (on_at < 30000 && guard_on) VKB_INFO("memory mappings: limit %ld (test), refusals from %ld", limit_n, on_at);
}

/* ------------------------------------------------------------------ the refusals */

/* grew: +n for a create the driver made (after the call), -n for a free (vw_Free* below); a program without a slot is skipped */
static void note_kept(long n)
{
    vkb_srv_table *t = vkb_srv_current_table();
    vkb_srv_proc *p = t ? t->proc : NULL;
    if (!p || p->pid <= 0) return;
    for (int i = 0; i < VW_SLOTS; i++)
        if (__atomic_load_n(&slots[i].pid, __ATOMIC_ACQUIRE) == p->pid) {
            __atomic_add_fetch(&slots[i].grew, n, __ATOMIC_RELAXED);
            return;
        }
}

static void note_made(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    vkb_srv_proc *p = t ? t->proc : NULL;
    if (!p || p->pid <= 0) return;
    for (int i = 0; i < VW_SLOTS; i++)
        if (__atomic_load_n(&slots[i].pid, __ATOMIC_ACQUIRE) == p->pid) {
            __atomic_add_fetch(&slots[i].made, 1, __ATOMIC_RELAXED);
            return;
        }
    for (int i = 0; i < VW_SLOTS; i++) { /* a program's first object: its slot (name and app id once) */
        int none = 0;
        if (__atomic_load_n(&slots[i].pid, __ATOMIC_RELAXED) || !__atomic_compare_exchange_n(&slots[i].pid, &none, -1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue;
        snprintf(slots[i].comm, sizeof(slots[i].comm), "%s", p->comm);
        if (!vkb_preset_appid(p, slots[i].appid, sizeof(slots[i].appid))) slots[i].appid[0] = 0;
        __atomic_store_n(&slots[i].made, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&slots[i].grew, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&slots[i].pid, p->pid, __ATOMIC_RELEASE);
        return;
    }
}

static int refuse(const char *what)
{
    note_made();
    if (!__atomic_load_n(&refusing, __ATOMIC_ACQUIRE)) return 0;
    if (__atomic_add_fetch(&refused_calls, 1, __ATOMIC_RELAXED) <= 8)
        VKB_WARN("memory mappings near the limit: %s refused (VK_ERROR_OUT_OF_DEVICE_MEMORY)", what);
    return 1;
}
/* the result of a create: what the driver made is kept until it is freed */
static VkResult kept(VkResult r, long n)
{
    if (r == VK_SUCCESS) note_kept(n);
    return r;
}

#define NEXT(f) (vkb_srv_current_table() ? vkb_srv_current_table()->vmawatch_next.f : NULL)

static VKAPI_ATTR VkResult VKAPI_CALL vw_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *m)
{
    if (refuse("vkAllocateMemory")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    /* the probe (VKBRIDGE_VMA_PROBE=1) at a client's first allocation: the device's table is the current one here (the layers
     * beneath, which keep their records by it, would not find it during vkCreateDevice) */
    vkb_vmawatch_probe(vkb_srv_current_table());
    return kept(NEXT(vkAllocateMemory)(d, ai, a, m), 1);
}
static VKAPI_ATTR VkResult VKAPI_CALL vw_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *o)
{
    if (refuse("vkCreateImage")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return kept(NEXT(vkCreateImage)(d, ci, a, o), 1);
}
static VKAPI_ATTR VkResult VKAPI_CALL vw_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *o)
{
    if (refuse("vkCreateBuffer")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return kept(NEXT(vkCreateBuffer)(d, ci, a, o), 1);
}
static VKAPI_ATTR VkResult VKAPI_CALL vw_CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *o)
{
    if (refuse("vkCreateCommandPool")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return kept(NEXT(vkCreateCommandPool)(d, ci, a, o), 1);
}
static VKAPI_ATTR VkResult VKAPI_CALL vw_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *o)
{
    if (refuse("vkAllocateCommandBuffers")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return kept(NEXT(vkAllocateCommandBuffers)(d, ai, o), ai ? (long)ai->commandBufferCount : 1);
}
static VKAPI_ATTR VkResult VKAPI_CALL vw_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    if (refuse("vkBeginCommandBuffer")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return NEXT(vkBeginCommandBuffer)(cb, bi);
}
static VKAPI_ATTR VkResult VKAPI_CALL vw_CreateDescriptorPool(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorPool *o)
{
    if (refuse("vkCreateDescriptorPool")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return kept(NEXT(vkCreateDescriptorPool)(d, ci, a, o), 1);
}
static VKAPI_ATTR VkResult VKAPI_CALL vw_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                const VkAllocationCallbacks *a, VkPipeline *o)
{
    if (refuse("vkCreateGraphicsPipelines")) {
        for (uint32_t i = 0; i < n; i++) o[i] = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return kept(NEXT(vkCreateGraphicsPipelines)(d, c, n, ci, a, o), n);
}
static VKAPI_ATTR VkResult VKAPI_CALL vw_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                               const VkAllocationCallbacks *a, VkPipeline *o)
{
    if (refuse("vkCreateComputePipelines")) {
        for (uint32_t i = 0; i < n; i++) o[i] = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return kept(NEXT(vkCreateComputePipelines)(d, c, n, ci, a, o), n);
}

/* the frees: what a program gives back is not growth (grew only; never refused) */
static VKAPI_ATTR void VKAPI_CALL vw_FreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a)
{
    if (m) note_kept(-1);
    NEXT(vkFreeMemory)(d, m, a);
}
static VKAPI_ATTR void VKAPI_CALL vw_DestroyImage(VkDevice d, VkImage o, const VkAllocationCallbacks *a)
{
    if (o) note_kept(-1);
    NEXT(vkDestroyImage)(d, o, a);
}
static VKAPI_ATTR void VKAPI_CALL vw_DestroyBuffer(VkDevice d, VkBuffer o, const VkAllocationCallbacks *a)
{
    if (o) note_kept(-1);
    NEXT(vkDestroyBuffer)(d, o, a);
}
static VKAPI_ATTR void VKAPI_CALL vw_DestroyCommandPool(VkDevice d, VkCommandPool o, const VkAllocationCallbacks *a)
{
    if (o) note_kept(-1);
    NEXT(vkDestroyCommandPool)(d, o, a);
}
static VKAPI_ATTR void VKAPI_CALL vw_FreeCommandBuffers(VkDevice d, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs)
{
    if (n) note_kept(-(long)n);
    NEXT(vkFreeCommandBuffers)(d, pool, n, cbs);
}
static VKAPI_ATTR void VKAPI_CALL vw_DestroyDescriptorPool(VkDevice d, VkDescriptorPool o, const VkAllocationCallbacks *a)
{
    if (o) note_kept(-1);
    NEXT(vkDestroyDescriptorPool)(d, o, a);
}

void vkb_vmawatch_device_init(vkb_srv_table *t)
{
    start_once();
    vkb_dispatch *dt = &t->dt;
    t->vmawatch_next = *dt;
#define HOOK(f, w) \
    if (dt->f) dt->f = w
    HOOK(vkAllocateMemory, vw_AllocateMemory);
    HOOK(vkCreateImage, vw_CreateImage);
    HOOK(vkCreateBuffer, vw_CreateBuffer);
    HOOK(vkCreateCommandPool, vw_CreateCommandPool);
    HOOK(vkAllocateCommandBuffers, vw_AllocateCommandBuffers);
    HOOK(vkBeginCommandBuffer, vw_BeginCommandBuffer);
    HOOK(vkCreateDescriptorPool, vw_CreateDescriptorPool);
    HOOK(vkCreateGraphicsPipelines, vw_CreateGraphicsPipelines);
    HOOK(vkCreateComputePipelines, vw_CreateComputePipelines);
    HOOK(vkFreeMemory, vw_FreeMemory);
    HOOK(vkDestroyImage, vw_DestroyImage);
    HOOK(vkDestroyBuffer, vw_DestroyBuffer);
    HOOK(vkDestroyCommandPool, vw_DestroyCommandPool);
    HOOK(vkFreeCommandBuffers, vw_FreeCommandBuffers);
    HOOK(vkDestroyDescriptorPool, vw_DestroyDescriptorPool);
#undef HOOK
}

/* ------------------------------------------------------------------ VKBRIDGE_VMA_PROBE=1: which objects map */

/* Off by default. At the first vkAllocateMemory of a client (on its device): 32 objects of each kind made at the
 * driver (beneath every layer), the mappings counted before, after and after destroying them, one line per kind:
 * how many /dev/mali0 (and all) mappings 32 of them add and how many are left after they are destroyed. ~10-50 ms once. */
static long mali_count(long *total)
{
    long c[K_N] = {0};
    long n = count_maps(c);
    if (total) *total = n;
    return c[K_MALI];
}

static void probe_line(const char *what, long m0, long t0, long m1, long t1, long m2, long t2)
{
    VKB_WARN("vma probe: 32 %s: +%ld /dev/mali0 (+%ld in all) mappings; after destroying them %+ld (%+ld in all)", what, m1 - m0, t1 - t0,
             m2 - m0, t2 - t0);
}

void vkb_vmawatch_probe(vkb_srv_table *t)
{
    static int done;
    if (!t) return;
    const char *v = vkb_srv_env("VKBRIDGE_VMA_PROBE");
    if (!v || strcmp(v, "1") || __atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    const vkb_dispatch *d = &t->real;
    VkDevice dev = t->device;
    if (!d->vkGetPhysicalDeviceMemoryProperties || !d->vkAllocateMemory || !t->physical) return;
    VkPhysicalDeviceMemoryProperties mp;
    d->vkGetPhysicalDeviceMemoryProperties(t->physical, &mp);
    int local = -1, host = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if (local < 0 && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) local = (int)i;
        if (host < 0 && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) host = (int)i;
    }
    if (local < 0) local = host;
    long m0, t0, m1, t1, m2, t2;
    enum { N = 32 };
    VkDeviceMemory mem[N];
    for (int pass = 0; pass < 3; pass++) {
        int type = pass == 0 ? local : host;
        VkDeviceSize size = pass == 2 ? (4u << 20) : (64u << 10);
        if (type < 0) continue;
        m0 = mali_count(&t0);
        int made = 0;
        for (int i = 0; i < N; i++) {
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, size, (uint32_t)type};
            if (d->vkAllocateMemory(dev, &ai, NULL, &mem[made]) == VK_SUCCESS) made++;
        }
        m1 = mali_count(&t1);
        for (int i = 0; i < made; i++) d->vkFreeMemory(dev, mem[i], NULL);
        m2 = mali_count(&t2);
        probe_line(pass == 0 ? "64 KiB device-local allocations" : pass == 1 ? "64 KiB host-visible allocations (not mapped by us)"
                                                                            : "4 MiB host-visible allocations (not mapped by us)",
                   m0, t0, m1, t1, m2, t2);
    }
    if (host >= 0) { /* the same 64 KiB host-visible allocation made and freed in 4 rounds: a driver cache stops growing, a leak does not;
                      * the count again 2 s after the last free (a deferred unmap) */
        long base_t, r_t[4] = {0}, late_t;
        long base_m = mali_count(&base_t), r_m[4] = {0};
        for (int round = 0; round < 4; round++) {
            int made = 0;
            for (int i = 0; i < N; i++) {
                VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, 64u << 10, (uint32_t)host};
                if (d->vkAllocateMemory(dev, &ai, NULL, &mem[made]) == VK_SUCCESS) made++;
            }
            for (int i = 0; i < made; i++) d->vkFreeMemory(dev, mem[i], NULL);
            r_m[round] = mali_count(&r_t[round]);
        }
        sleep(2);
        long late_m = mali_count(&late_t);
        VKB_WARN("vma probe: 4 rounds of 32 64 KiB host-visible allocations made and freed: /dev/mali0 after each round %+ld %+ld %+ld %+ld "
                 "(in all %+ld %+ld %+ld %+ld); 2 s after the last %+ld (%+ld)",
                 r_m[0] - base_m, r_m[1] - base_m, r_m[2] - base_m, r_m[3] - base_m, r_t[0] - base_t, r_t[1] - base_t, r_t[2] - base_t,
                 r_t[3] - base_t, late_m - base_m, late_t - base_t);
    }
    if (d->vkCreateCommandPool && d->vkAllocateCommandBuffers && d->vkBeginCommandBuffer && d->vkEndCommandBuffer) {
        VkCommandPool pools[N];
        VkCommandBuffer cbs[N];
        m0 = mali_count(&t0);
        int made = 0;
        for (int i = 0; i < N; i++) {
            VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
            if (d->vkCreateCommandPool(dev, &ci, NULL, &pools[made]) == VK_SUCCESS) made++;
        }
        m1 = mali_count(&t1);
        long mc = m1, tc = t1;
        int cbn = 0;
        for (int i = 0; i < made; i++) {
            VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pools[i], VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            if (d->vkAllocateCommandBuffers(dev, &ai, &cbs[cbn]) != VK_SUCCESS) continue;
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            d->vkBeginCommandBuffer(cbs[cbn], &bi);
            d->vkEndCommandBuffer(cbs[cbn]);
            cbn++;
        }
        long m3, t3;
        m3 = mali_count(&t3);
        for (int i = 0; i < made; i++) d->vkDestroyCommandPool(dev, pools[i], NULL);
        m2 = mali_count(&t2);
        probe_line("command pools (empty)", m0, t0, m1, t1, m2, t2);
        probe_line("command buffers begun + ended, one a pool", mc, tc, m3, t3, m2, t2);
    }
    if (d->vkCreateDescriptorPool) {
        VkDescriptorPool dp[N];
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256};
        m0 = mali_count(&t0);
        int made = 0;
        for (int i = 0; i < N; i++) {
            VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 64, 1, &ps};
            if (d->vkCreateDescriptorPool(dev, &ci, NULL, &dp[made]) == VK_SUCCESS) made++;
        }
        m1 = mali_count(&t1);
        for (int i = 0; i < made; i++) d->vkDestroyDescriptorPool(dev, dp[i], NULL);
        m2 = mali_count(&t2);
        probe_line("descriptor pools (64 sets, 256 samplers)", m0, t0, m1, t1, m2, t2);
    }
    if (d->vkCreateImage && d->vkGetImageMemoryRequirements && d->vkBindImageMemory) {
        VkImage im[N];
        VkDeviceMemory im_mem[N];
        m0 = mali_count(&t0);
        int made = 0;
        for (int i = 0; i < N; i++) {
            VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {256, 256, 1}, 1, 1,
                                    VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                                    VK_IMAGE_LAYOUT_UNDEFINED};
            if (d->vkCreateImage(dev, &ci, NULL, &im[made]) != VK_SUCCESS) continue;
            VkMemoryRequirements r;
            d->vkGetImageMemoryRequirements(dev, im[made], &r);
            int ty = -1;
            for (uint32_t k = 0; k < mp.memoryTypeCount; k++)
                if (r.memoryTypeBits & (1u << k)) {
                    ty = (int)k;
                    break;
                }
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size, (uint32_t)(ty < 0 ? 0 : ty)};
            if (ty < 0 || d->vkAllocateMemory(dev, &ai, NULL, &im_mem[made]) != VK_SUCCESS) {
                d->vkDestroyImage(dev, im[made], NULL);
                continue;
            }
            d->vkBindImageMemory(dev, im[made], im_mem[made], 0);
            made++;
        }
        m1 = mali_count(&t1);
        for (int i = 0; i < made; i++) {
            d->vkDestroyImage(dev, im[i], NULL);
            d->vkFreeMemory(dev, im_mem[i], NULL);
        }
        m2 = mali_count(&t2);
        probe_line("256x256 images with their own memory", m0, t0, m1, t1, m2, t2);
        sleep(2);
        long ml, tl;
        ml = mali_count(&tl);
        VKB_WARN("vma probe: the same images, 2 s after destroying them: %+ld /dev/mali0 (%+ld in all)", ml - m0, tl - t0);
    }
    /* 32 images bound into ONE allocation (per image, or per image's own memory?) and 32 views of one image */
    if (d->vkCreateImage && d->vkGetImageMemoryRequirements && d->vkBindImageMemory && d->vkCreateImageView && d->vkDestroyImageView) {
        VkImage im[N];
        int made = 0;
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {256, 256, 1}, 1, 1,
                                VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        for (int i = 0; i < N; i++)
            if (d->vkCreateImage(dev, &ci, NULL, &im[made]) == VK_SUCCESS) made++;
        VkDeviceMemory one = VK_NULL_HANDLE;
        VkMemoryRequirements r = {0};
        if (made) d->vkGetImageMemoryRequirements(dev, im[0], &r);
        VkDeviceSize stride = (r.size + r.alignment - 1) / (r.alignment ? r.alignment : 1) * (r.alignment ? r.alignment : 1);
        int ty = -1;
        for (uint32_t k = 0; k < mp.memoryTypeCount && made; k++)
            if (r.memoryTypeBits & (1u << k)) {
                ty = (int)k;
                break;
            }
        m0 = mali_count(&t0);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, stride * (VkDeviceSize)made, (uint32_t)(ty < 0 ? 0 : ty)};
        int bound = 0;
        if (ty >= 0 && d->vkAllocateMemory(dev, &ai, NULL, &one) == VK_SUCCESS)
            for (int i = 0; i < made; i++) bound += d->vkBindImageMemory(dev, im[i], one, stride * (VkDeviceSize)i) == VK_SUCCESS;
        m1 = mali_count(&t1);
        VkImageView v[N];
        int nv = 0;
        long mv0 = m1, tv0 = t1;
        if (bound) {
            for (int i = 0; i < N; i++) {
                VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, im[0], VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                            {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                                            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
                if (d->vkCreateImageView(dev, &vi, NULL, &v[nv]) == VK_SUCCESS) nv++;
            }
        }
        long mv1, tv1;
        mv1 = mali_count(&tv1);
        for (int i = 0; i < nv; i++) d->vkDestroyImageView(dev, v[i], NULL);
        for (int i = 0; i < made; i++) d->vkDestroyImage(dev, im[i], NULL);
        if (one) d->vkFreeMemory(dev, one, NULL);
        m2 = mali_count(&t2);
        probe_line("256x256 images bound into one allocation", m0, t0, m1, t1, m2, t2);
        sleep(2);
        long ml2, tl2;
        ml2 = mali_count(&tl2);
        VKB_WARN("vma probe: the images in one allocation, 2 s after destroying them: %+ld /dev/mali0 (%+ld in all)", ml2 - m0, tl2 - t0);
        VKB_WARN("vma probe: 32 views of one image: %+ld /dev/mali0 (%+ld in all) mappings", mv1 - mv0, tv1 - tv0);
    }
}

