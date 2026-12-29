/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The server's memory by kind of object. The "mem:" line says how big the
 * heap is, never whose: Motor Town's server heap reached ~2 GB with no owner (player logs),
 * RE3 on the Pixel's PowerVR grew 262 MB -> 8.5 GB in 10 s and only a one-off benchmark named
 * vkCreatePipelineLayout. The driver's own allocations cannot be told apart by
 * address, so each kind is measured by what the process grew by while a request of that kind ran:
 *
 *   - every request (server_conn.c run_request) of a create/destroy/allocate/free command adds one to
 *     its kind's count (relaxed atomic adds; the table cmd -> kind is filled once at load);
 *   - the kinds that are never made per frame (pipelines, shader modules, pipeline layouts, descriptor
 *     set layouts, descriptor pools, pipeline caches, render passes, samplers) are also measured: the
 *     process's anonymous resident memory (/proc/self/statm, resident - shared; one pread of an fd kept
 *     open, no lock taken in the kernel or here) before and after the handler, the difference added to
 *     the kind and to the client's slot. Calls of these kinds running side by side share what grew
 *     (divided by how many were in flight). Images, buffers, memory and descriptor sets are only counted:
 *     their device memory is on the mem: line already, and they can be made every frame;
 *   - "memkind:" line, by the mem: thread (server_memory.c), at most every VKBRIDGE_MEMKIND_S (60) seconds
 *     and only when a count moved: per kind the live count (creates - destroys) and the growth (M); a create the driver
 *     refused (a VkResult below 0) is not live: "(refused N, MM)" after its kind says how many and what grew while they ran
 *     (Imagination's driver keeps ~2 MB per refused pipeline: No Man's Sky's 236 were ~0.5 GB of the server's heap for good);
 *   - the measured kinds' GPU pages too: what the process's statm "shared" (RssFile + RssShmem) grew by while the handler ran,
 *     less what the apps' own allocations of those classes grew by meanwhile (vkb_memstat_native_kb): Mali's kbase books
 *     the driver's GPU pages to the server's RssFile, so this is the driver's own GPU memory per kind (a player log, GYLT on
 *     a 7.2 GB phone: ~0.4 GB of the server's 1.7 GB outside every app allocation and no line said whose). Shown after
 *     the memkind line's probes as "| gpu pages grew: <kind>=<M>M ..." (kinds with 1 MB or more);
 *   - "memtop:" line at the first memory low of the session, then each time the process's anonymous
 *     memory grew by another MEMTOP_STEP_MB since the last one (at most MEMTOP_MAX lines): the five
 *     largest (kind, client) owners with count and growth, and the process's anonymous memory and heap.
 *
 * VKBRIDGE_HEAPKIND=0 turns it off (no counts, no probes, no lines). Host test: host/heapkind_test.sh with
 * VKBRIDGE_TEST_HEAPKIND_GROW=<kind>:<MB> (each request of that kind leaks that much, as PowerVR's
 * vkCreatePipelineLayout keeps ~305 MB per layout); VKBRIDGE_TEST_HEAPKIND_GPUGROW=<kind>:<MB> makes each create of that
 * kind keep that much in shared pages (counted as kbase's GPU pages are).
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <fcntl.h>
#include <dirent.h>
#include <malloc.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    HK_NONE,
    HK_PIPELINE,
    HK_SHADER,
    HK_LAYOUT,
    HK_SETLAYOUT,
    HK_DESCPOOL,
    HK_DESCSET,
    HK_PCACHE,
    HK_RENDERPASS,
    HK_SAMPLER,
    HK_IMAGE,
    HK_BUFFER,
    HK_MEMORY,
    HK_VIEW,
    HK_CMDPOOL,
    HK_OTHER,
    HK_N
};
static const char *const hk_name[HK_N] = {"-",      "pipeline", "shader", "layout", "setlayout", "descpool", "descset", "pcache",
                                          "renderpass", "sampler", "image", "buffer", "memory", "view",   "cmdpool", "other"};
/* measured kinds: never made per frame */
static const uint8_t hk_probe[HK_N] = {[HK_PIPELINE] = 1, [HK_SHADER] = 1,     [HK_LAYOUT] = 1,  [HK_SETLAYOUT] = 1,
                                       [HK_DESCPOOL] = 1, [HK_PCACHE] = 1,     [HK_RENDERPASS] = 1, [HK_SAMPLER] = 1};

#define HK_SLOTS 32
#define MEMTOP_STEP_MB 512
#define MEMTOP_MAX 12

/* cmd -> kind (low 5 bits) | 0x40 a destroy/free | 0x80 measured */
uint8_t vkb_hk_cmd[VKB_CMD_COUNT];

static int64_t k_n[HK_N], k_bytes[HK_N], k_calls[HK_N], k_gpu[HK_N];
/* creates the driver (or the server) refused: no object, so not live; what grew while they ran (part of k_bytes) */
static int64_t k_ref_n[HK_N], k_ref_bytes[HK_N];
typedef struct {
    int pid; /* 0: free (claimed with a compare-exchange) */
    char comm[32];
    int64_t n[HK_N], bytes[HK_N], gpu[HK_N];
    int64_t sw_n0; /* stuck-submitter window: live command pools + buffers at its start, */
    uint64_t sw_t0; /* when it began (s, coarse; 0: not begun), */
    int sw_said;    /* and the line written for this process */
} hk_slot;
/* VKBRIDGE_STUCKSUB_N: command pools + buffers more alive within 60 s that make the stuck-submitter line (0: off) */
static int64_t stucksub_n = 400;
#define STUCKSUB_WINDOW_S 60
static hk_slot slots[HK_SLOTS + 1]; /* the last: every client after the table filled */
static int statm_fd = -1;
static long page_kb = 4;
static uint32_t inflight;
static uint64_t probes;
static int grow_kind;
static size_t grow_bytes;
static void *volatile grow_keep;
static int gpugrow_kind;
static size_t gpugrow_bytes;
/* a measured request's statm "shared" and the apps' native allocations at its start (KB; this thread's request) */
static __thread long tl_shared0 = -1, tl_native0;
/* what the running call made, set by its wrapper (server_children.c: a descriptor pool's maxSets and sizes), for "bigcall:" */
__thread char vkb_hk_detail[200];
static unsigned bigcall_lines;
#define BIGCALL_MB 8
#define BIGCALL_MAX 200
static int gone_moved; /* a client's leftovers left the counts (vkb_hk_proc_gone): the next memkind line is due */

static int kind_of(const char *n, int *destroy)
{
    *destroy = 0;
    const char *rest;
    if (!strncmp(n, "vkCreate", 8)) rest = n + 8;
    else if (!strncmp(n, "vkDestroy", 9)) rest = n + 9, *destroy = 1;
    else if (!strncmp(n, "vkAllocate", 10)) rest = n + 10;
    else if (!strncmp(n, "vkFree", 6)) rest = n + 6, *destroy = 1;
    else return HK_NONE;
    if (!strcmp(rest, "GraphicsPipelines") || !strcmp(rest, "ComputePipelines") || !strncmp(rest, "RayTracingPipelines", 19) ||
        !strcmp(rest, "Pipeline"))
        return HK_PIPELINE;
    if (!strcmp(rest, "ShaderModule")) return HK_SHADER;
    if (!strcmp(rest, "PipelineLayout")) return HK_LAYOUT;
    if (!strcmp(rest, "DescriptorSetLayout")) return HK_SETLAYOUT;
    if (!strcmp(rest, "DescriptorPool")) return HK_DESCPOOL;
    if (!strcmp(rest, "DescriptorSets")) return HK_DESCSET;
    if (!strcmp(rest, "PipelineCache")) return HK_PCACHE;
    if (!strncmp(rest, "RenderPass", 10)) return HK_RENDERPASS;
    if (!strcmp(rest, "Sampler")) return HK_SAMPLER;
    if (!strcmp(rest, "Image")) return HK_IMAGE;
    if (!strcmp(rest, "Buffer")) return HK_BUFFER;
    if (!strcmp(rest, "Memory")) return HK_MEMORY;
    if (!strcmp(rest, "ImageView") || !strcmp(rest, "BufferView")) return HK_VIEW;
    if (!strcmp(rest, "CommandPool") || !strcmp(rest, "CommandBuffers")) return HK_CMDPOOL;
    if (!strcmp(rest, "Instance") || !strcmp(rest, "Device")) return HK_NONE;
    return HK_OTHER;
}

/* Called from server_init after <cache dir>/env is loaded (was a constructor reading getenv: the env file never reached it) */
void vkb_hk_init(void)
{
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_RELAXED)) return;
    const char *e = vkb_srv_env_global("VKBRIDGE_HEAPKIND");
    if (e) VKB_INFO("switch VKBRIDGE_HEAPKIND=%s (env file or environment)", e);
    if (e && *e == '0') return;
    long ps = sysconf(_SC_PAGESIZE);
    page_kb = ps > 0 ? ps / 1024 : 4;
    statm_fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    for (uint32_t i = 0; i < VKB_CMD_COUNT; i++) {
        int d, k = vkb_cmd_names[i] ? kind_of(vkb_cmd_names[i], &d) : HK_NONE;
        if (k) vkb_hk_cmd[i] = (uint8_t)(k | (d ? 0x40 : 0) | (hk_probe[k] && statm_fd >= 0 ? 0x80 : 0));
    }
    const char *sn = vkb_srv_env_global("VKBRIDGE_STUCKSUB_N");
    if (sn && *sn) stucksub_n = atol(sn);
    const char *g = getenv("VKBRIDGE_TEST_HEAPKIND_GROW");
    if (g && *g) {
        const char *c = strchr(g, ':');
        for (int k = 1; c && k < HK_N; k++)
            if ((size_t)(c - g) == strlen(hk_name[k]) && !strncmp(g, hk_name[k], (size_t)(c - g))) grow_kind = k, grow_bytes = (size_t)atol(c + 1) << 20;
    }
    g = getenv("VKBRIDGE_TEST_HEAPKIND_GPUGROW");
    if (g && *g) {
        const char *c = strchr(g, ':');
        for (int k = 1; c && k < HK_N; k++)
            if ((size_t)(c - g) == strlen(hk_name[k]) && !strncmp(g, hk_name[k], (size_t)(c - g)))
                gpugrow_kind = k, gpugrow_bytes = (size_t)atol(c + 1) << 20;
    }
}

/* statm resident and shared, KB; 0 when unreadable */
static int hk_statm(long *res_kb, long *shr_kb)
{
    if (statm_fd < 0) return 0;
    char b[128];
    ssize_t n = pread(statm_fd, b, sizeof(b) - 1, 0);
    if (n <= 0) return 0;
    b[n] = 0;
    char *p = b;
    strtol(p, &p, 10);
    long res = strtol(p, &p, 10), shr = strtol(p, &p, 10);
    *res_kb = res * page_kb, *shr_kb = shr * page_kb;
    return 1;
}

/* The driver's own GPU pages, KB: the process's statm "shared" (Mali's kbase books GPU pages there) less the apps' allocations of
 * the classes booked there (vkb_memstat_native_kb), as the mem: line's "outside apps' memory"; -1: unreadable. A difference of two
 * reads around one driver call is what that call's driver made, plus whatever other threads made meanwhile (low-memory step 2). */
long vkb_hk_gpu_kb(void)
{
    long res, shr;
    return hk_statm(&res, &shr) ? shr - (long)vkb_memstat_native_kb() : -1;
}

/* the process's anonymous resident memory, KB (resident - shared of /proc/self/statm); -1: unreadable */
long vkb_hk_anon_kb(void)
{
    long res, shr;
    return hk_statm(&res, &shr) ? res - shr : -1;
}

long vkb_hk_begin(uint8_t hk)
{
    vkb_hk_detail[0] = 0; /* the running call's wrapper may fill it */
    if (!(hk & 0x80)) return 0;
    __atomic_add_fetch(&inflight, 1, __ATOMIC_RELAXED);
    long res, shr, a = -1;
    tl_shared0 = -1;
    if (hk_statm(&res, &shr)) a = res - shr, tl_shared0 = shr, tl_native0 = (long)vkb_memstat_native_kb();
    if (grow_kind && (hk & 0x1f) == grow_kind && !(hk & 0x40)) {
        /* test: the driver keeps this much per create (written, so it is resident) */
        char *p = malloc(grow_bytes);
        if (p) {
            memset(p, 0x5a, grow_bytes);
            *(void **)p = grow_keep; /* kept (a leak the compiler may not drop) */
            grow_keep = p;
        }
    }
    if (gpugrow_kind && (hk & 0x1f) == gpugrow_kind && !(hk & 0x40)) {
        /* test: the driver keeps this much GPU memory per create (shared pages, written so they are resident; kept) */
        void *p = mmap(NULL, gpugrow_bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) memset(p, 0x5a, gpugrow_bytes);
    }
    return a;
}

static hk_slot *slot_for(vkb_srv_proc *p)
{
    if (!p) return &slots[HK_SLOTS];
    int s = __atomic_load_n(&p->hk_slot, __ATOMIC_RELAXED);
    if (s) return &slots[s - 1];
    for (int i = 0; i < HK_SLOTS; i++) {
        int want = 0;
        if (__atomic_compare_exchange_n(&slots[i].pid, &want, p->pid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            snprintf(slots[i].comm, sizeof(slots[i].comm), "%s", p->comm[0] ? p->comm : "?");
            __atomic_store_n(&slots[i].sw_t0, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&slots[i].sw_said, 0, __ATOMIC_RELAXED);
        }
        else if (want != p->pid) continue;
        __atomic_store_n(&p->hk_slot, i + 1, __ATOMIC_RELAXED);
        return &slots[i];
    }
    __atomic_store_n(&p->hk_slot, HK_SLOTS + 1, __ATOMIC_RELAXED);
    return &slots[HK_SLOTS];
}

/* One thread of pid as "comm S wchan" (state letter; the kernel function it sleeps in, or 'sys N' its syscall number when wchan
 * is hidden, as on Android): into buf; 0 when it is gone. */
static int thread_state(int pid, const char *tid, char *buf, size_t cap)
{
    char path[96], comm[24] = "?", st[512], wc[64] = "", sc[64] = "";
    int fd;
    ssize_t n;
    snprintf(path, sizeof(path), "/proc/%d/task/%s/stat", pid, tid);
    if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) return 0;
    n = read(fd, st, sizeof(st) - 1);
    close(fd);
    if (n <= 0) return 0;
    st[n] = 0;
    char *lp = strchr(st, '('), *rp = strrchr(st, ')');
    if (lp && rp && rp > lp) snprintf(comm, sizeof(comm), "%.*s", (int)(rp - lp - 1 < 15 ? rp - lp - 1 : 15), lp + 1);
    char state = rp && rp[1] && rp[2] ? rp[2] : '?';
    for (char *c = comm; *c; c++)
        if (*c == ' ' || *c == ',') *c = '_';
    snprintf(path, sizeof(path), "/proc/%d/task/%s/wchan", pid, tid);
    if ((fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0) {
        n = read(fd, wc, sizeof(wc) - 1);
        close(fd);
        wc[n > 0 ? n : 0] = 0;
    }
    if (!wc[0] || !strcmp(wc, "0")) {
        snprintf(path, sizeof(path), "/proc/%d/task/%s/syscall", pid, tid);
        if ((fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0) {
            n = read(fd, sc, sizeof(sc) - 1);
            close(fd);
            sc[n > 0 ? n : 0] = 0;
            char *sp = strchr(sc, ' ');
            if (sp) *sp = 0;
            sc[strcspn(sc, "\n")] = 0;
        }
        snprintf(buf, cap, "%s %c %s%s", comm, state, sc[0] && strcmp(sc, "running") ? "sys " : "", sc[0] ? sc : "-");
    } else
        snprintf(buf, cap, "%s %c %s", comm, state, wc);
    return 1;
}

/* A client whose command pools + buffers grow STUCKSUB_N in under a minute, once per process. Two player logs (Xwayland, Mesa
 * 25.2.8 zink): a batch state (2 command pools, 2 command buffers, 1 descriptor pool) made at every flush and never reused,
 * while its dma-buf handover calls had stopped and no wait reached the server: zink reuses a state only once its flush thread
 * has submitted it, so that thread had stopped returning (one session's descriptor pools 42 -> 2520 in 3 min and a 4.5 GB
 * heap; the other 4628 pools and the mapping limit). Which call it stopped in was in no log: this line says, from the
 * process's threads (state, wchan or syscall) and what the server is running for it. Log only. */
static void stucksub_check(hk_slot *s, vkb_srv_proc *p)
{
    if (stucksub_n <= 0 || !p || s == &slots[HK_SLOTS] || __atomic_load_n(&s->sw_said, __ATOMIC_RELAXED)) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    uint64_t now = (uint64_t)ts.tv_sec + 1;
    int64_t cur = __atomic_load_n(&s->n[HK_CMDPOOL], __ATOMIC_RELAXED);
    uint64_t t0 = __atomic_load_n(&s->sw_t0, __ATOMIC_RELAXED);
    if (!t0 || now - t0 > STUCKSUB_WINDOW_S) {
        __atomic_store_n(&s->sw_n0, cur, __ATOMIC_RELAXED);
        __atomic_store_n(&s->sw_t0, now, __ATOMIC_RELAXED);
        return;
    }
    int64_t grew = cur - __atomic_load_n(&s->sw_n0, __ATOMIC_RELAXED);
    int want = 0;
    if (grew < stucksub_n || !__atomic_compare_exchange_n(&s->sw_said, &want, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    char thr[2400], run[400];
    size_t len = 0;
    int nthr = 0, listed = 0;
    char dpath[48];
    snprintf(dpath, sizeof(dpath), "/proc/%d/task", p->pid);
    DIR *d = opendir(dpath);
    struct dirent *e;
    thr[0] = 0;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        nthr++;
        char one[160];
        if (len + 8 >= sizeof(thr) || !thread_state(p->pid, e->d_name, one, sizeof(one))) continue;
        int w = snprintf(thr + len, sizeof(thr) - len, "%s%s", listed ? ", " : "", one);
        if (w < 0 || (size_t)w >= sizeof(thr) - len) {
            thr[len] = 0;
            continue;
        }
        len += (size_t)w, listed++;
    }
    if (d) closedir(d);
    if (!vkb_srv_proc_running(p, run, sizeof(run))) snprintf(run, sizeof(run), "no connection");
    VKB_WARN("stuck submitter? %s(pid %d): command pools/buffers +%lld in under %d s (%lld alive), descriptor pools %lld; "
             "requests the server runs for it: %s; threads %d (%d listed: name state wchan or syscall): %s",
             p->comm[0] ? p->comm : "?", p->pid, (long long)grew, STUCKSUB_WINDOW_S, (long long)cur,
             (long long)__atomic_load_n(&s->n[HK_DESCPOOL], __ATOMIC_RELAXED), run[0] ? run : "-", nthr, listed,
             listed ? thr : (d ? "-" : "unreadable"));
}

void vkb_hk_end(uint8_t hk, vkb_srv_proc *p, long before_kb, int refused)
{
    int k = hk & 0x1f;
    /* a refused create made nothing: counted as refused, not live (an upload's 'pipeline 820/580M' held 236 refusals that
     * never existed: 335 + ~260 other clients' were alive). Descriptor sets keep their old count (their line is the allocations). */
    if (refused && (hk & 0x40)) refused = 0;
    if (k == HK_DESCSET) refused = 0;
    int64_t d1 = (hk & 0x40) ? -1 : refused ? 0 : 1;
    if (refused) __atomic_add_fetch(&k_ref_n[k], 1, __ATOMIC_RELAXED);
    hk_slot *s = slot_for(p);
    __atomic_add_fetch(&k_n[k], d1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&k_calls[k], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->n[k], d1, __ATOMIC_RELAXED);
    if (k == HK_CMDPOOL && d1 > 0) stucksub_check(s, p);
    if (!(hk & 0x80)) return;
    long res, shr, after = -1, shr0 = tl_shared0;
    int got = hk_statm(&res, &shr);
    if (got) after = res - shr;
    tl_shared0 = -1;
    uint32_t now = __atomic_fetch_sub(&inflight, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&probes, 1, __ATOMIC_RELAXED);
    if (got && shr0 >= 0) {
        /* GPU pages: shared growth less the apps' native allocations made meanwhile (split as the heap's growth is) */
        int64_t g = ((int64_t)(shr - shr0) - ((int64_t)vkb_memstat_native_kb() - tl_native0)) * 1024 / (now ? now : 1);
        if (g) {
            __atomic_add_fetch(&k_gpu[k], g, __ATOMIC_RELAXED);
            __atomic_add_fetch(&s->gpu[k], g, __ATOMIC_RELAXED);
        }
        /* one call whose share is 8 MB or more: named (kind, client, alone or shared, what it made), at most BIGCALL_MAX lines */
        if (g >= (int64_t)BIGCALL_MB << 20 && __atomic_add_fetch(&bigcall_lines, 1, __ATOMIC_RELAXED) <= BIGCALL_MAX)
            VKB_INFO("bigcall: one %s call by %s(pid %d) grew the driver's GPU pages by %lld MB (%s)%s%s", hk_name[k],
                     p && p->comm[0] ? p->comm : "?", p ? p->pid : 0, (long long)(g >> 20),
                     now <= 1 ? "ran alone" : "its share, calls of these kinds in flight", vkb_hk_detail[0] ? ": " : "", vkb_hk_detail);
    }
    if (after < 0 || before_kb < 0) return;
    int64_t grew = (int64_t)(after - before_kb) * 1024 / (now ? now : 1);
    __atomic_add_fetch(&k_bytes[k], grew, __ATOMIC_RELAXED);
    if (refused) __atomic_add_fetch(&k_ref_bytes[k], grew, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s->bytes[k], grew, __ATOMIC_RELAXED);
}

/* A client process ended (server_conn.c, after its devices were cleaned up). What it left alive the server
 * destroyed itself, not through requests, so it never reached the counts: its slot's live counts and measured
 * growth leave the totals here and the slot is freed for the next process. Without it a dead client's objects
 * stayed "live" and its growth stayed an owner (one upload: 25939 live shader modules, ~20000 of them from Steam's
 * pre-cache processes that had ended; another upload's memtop named ended fossilize_replay processes). The shared slot of
 * clients past the table keeps its counts (they cannot be told apart). Descriptor sets are not a live count
 * (descset_allocs): left as they are. */
void vkb_hk_proc_gone(vkb_srv_proc *p)
{
    if (!p) return;
    int s = __atomic_exchange_n(&p->hk_slot, 0, __ATOMIC_ACQ_REL);
    if (s < 1 || s > HK_SLOTS) return;
    hk_slot *sl = &slots[s - 1];
    for (int k = 1; k < HK_N; k++) {
        if (k == HK_DESCSET) continue;
        int64_t n = __atomic_exchange_n(&sl->n[k], 0, __ATOMIC_RELAXED);
        int64_t b = __atomic_exchange_n(&sl->bytes[k], 0, __ATOMIC_RELAXED);
        int64_t gb = __atomic_exchange_n(&sl->gpu[k], 0, __ATOMIC_RELAXED);
        if (n) __atomic_sub_fetch(&k_n[k], n, __ATOMIC_RELAXED);
        if (b) __atomic_sub_fetch(&k_bytes[k], b, __ATOMIC_RELAXED);
        if (gb) __atomic_sub_fetch(&k_gpu[k], gb, __ATOMIC_RELAXED);
        if (n || b || gb) __atomic_store_n(&gone_moved, 1, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&sl->n[HK_DESCSET], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&sl->bytes[HK_DESCSET], 0, __ATOMIC_RELAXED);
    sl->comm[0] = 0;
    __atomic_store_n(&sl->pid, 0, __ATOMIC_RELEASE);
}

static long long mb(int64_t b) { return (long long)((b + (b < 0 ? -(1 << 19) : (1 << 19))) >> 20); }

/* "memkind: ..." into buf when a count moved since the last call (or force); 0: nothing to say */
int vkb_hk_kind_line(char *buf, size_t cap, int force)
{
    static int64_t last_calls[HK_N];
    if (statm_fd < 0) return 0;
    int moved = 0;
    for (int k = 1; k < HK_N; k++) moved |= __atomic_load_n(&k_calls[k], __ATOMIC_RELAXED) != last_calls[k];
    moved |= __atomic_exchange_n(&gone_moved, 0, __ATOMIC_RELAXED);
    if (!moved && !force) return 0;
    int n = snprintf(buf, cap, "memkind: live/grew");
    for (int k = 1; k < HK_N && n < (int)cap; k++) {
        int64_t c = __atomic_load_n(&k_calls[k], __ATOMIC_RELAXED);
        last_calls[k] = c;
        if (!c) continue;
        int64_t live = __atomic_load_n(&k_n[k], __ATOMIC_RELAXED);
        if (k == HK_DESCSET) /* pool resets free sets without a call: the allocations made, not a live count */
            n += snprintf(buf + n, cap - (size_t)n, " descset_allocs %lld", (long long)(c + live) / 2);
        else if (hk_probe[k]) n += snprintf(buf + n, cap - (size_t)n, " %s %lld/%lldM", hk_name[k], (long long)live, mb(__atomic_load_n(&k_bytes[k], __ATOMIC_RELAXED)));
        else n += snprintf(buf + n, cap - (size_t)n, " %s %lld", hk_name[k], (long long)live);
        int64_t rn = __atomic_load_n(&k_ref_n[k], __ATOMIC_RELAXED);
        if (rn && n < (int)cap) /* refused creates: how many, and what grew while they ran (in the total before it) */
            n += hk_probe[k] ? snprintf(buf + n, cap - (size_t)n, " (refused %lld, %lldM)", (long long)rn, mb(__atomic_load_n(&k_ref_bytes[k], __ATOMIC_RELAXED)))
                             : snprintf(buf + n, cap - (size_t)n, " (refused %lld)", (long long)rn);
    }
    if (n < (int)cap) n += snprintf(buf + n, cap - (size_t)n, " | probes %llu", (unsigned long long)__atomic_load_n(&probes, __ATOMIC_RELAXED));
    int said_gpu = 0;
    for (int k = 1; k < HK_N && n < (int)cap; k++) {
        int64_t g = __atomic_load_n(&k_gpu[k], __ATOMIC_RELAXED);
        if (!hk_probe[k] || (g < (1 << 20) && g > -(1 << 20))) continue;
        n += snprintf(buf + n, cap - (size_t)n, "%s %s=%lldM", said_gpu++ ? "" : " | gpu pages grew:", hk_name[k], mb(g));
    }
    return n > 0;
}

/* "memtop: ..." when due: the first memory low (low_entered), then every MEMTOP_STEP_MB of anonymous growth
 * since the last one. 0: not due. */
int vkb_hk_top_line(char *buf, size_t cap, int low_entered)
{
    static long last_kb = -1;
    static int said;
    if (statm_fd < 0) return 0;
    long anon = vkb_hk_anon_kb();
    if (anon < 0 || said >= MEMTOP_MAX) return 0;
    const char *why;
    if (low_entered && last_kb < 0) why = "memory low";
    else if (last_kb >= 0 && anon - last_kb >= (long)MEMTOP_STEP_MB << 10) why = "grew";
    else return 0;
    last_kb = anon;
    said++;
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    struct mallinfo2 mi = mallinfo2();
#else
    struct mallinfo mi = mallinfo(); /* bionic: as the mem: line's heap */
#endif
    long long heap_mb = (long long)((size_t)mi.uordblks >> 20);
    struct {
        int64_t bytes, n;
        int k, s;
    } top[5];
    int nt = 0;
    for (int s = 0; s <= HK_SLOTS; s++) {
        if (s < HK_SLOTS && !__atomic_load_n(&slots[s].pid, __ATOMIC_ACQUIRE)) continue;
        for (int k = 1; k < HK_N; k++) {
            int64_t b = __atomic_load_n(&slots[s].bytes[k], __ATOMIC_RELAXED);
            if (b <= 0) continue;
            if (nt == 5 && b <= top[4].bytes) continue;
            int at = nt < 5 ? nt++ : 4;
            while (at > 0 && top[at - 1].bytes < b) top[at] = top[at - 1], at--;
            top[at].bytes = b, top[at].n = __atomic_load_n(&slots[s].n[k], __ATOMIC_RELAXED), top[at].k = k, top[at].s = s;
        }
    }
    int n = snprintf(buf, cap, "memtop: %s (%d of %d), server anon %ldM heap %lldM | owners kind/client/live/grew:", why, said, MEMTOP_MAX,
                     anon >> 10, heap_mb);
    for (int i = 0; i < nt && n < (int)cap; i++) {
        const hk_slot *sl = &slots[top[i].s];
        if (top[i].s == HK_SLOTS) n += snprintf(buf + n, cap - (size_t)n, " %s others %lld %lldM;", hk_name[top[i].k], (long long)top[i].n, mb(top[i].bytes));
        else
            n += snprintf(buf + n, cap - (size_t)n, " %s %s(pid %d) %lld %lldM;", hk_name[top[i].k], sl->comm, sl->pid, (long long)top[i].n,
                          mb(top[i].bytes));
    }
    if (!nt && n < (int)cap) n += snprintf(buf + n, cap - (size_t)n, " none measured (the growth is in counted-only kinds or outside requests)");
    return n > 0;
}

/* The clients the slots know (server_memory.c mem_who_say): pid, name, server-side bytes of all kinds and of pipelines; returns how many */
int vkb_hk_clients(int *pids, char (*comms)[32], int64_t *bytes, int64_t *pipes, int max)
{
    int n = 0;
    for (int s = 0; s < HK_SLOTS && n < max; s++) {
        int pid = __atomic_load_n(&slots[s].pid, __ATOMIC_ACQUIRE);
        if (!pid) continue;
        int64_t b = 0;
        for (int k = 1; k < HK_N; k++) {
            int64_t v = __atomic_load_n(&slots[s].bytes[k], __ATOMIC_RELAXED);
            if (v > 0) b += v;
        }
        pids[n] = pid, bytes[n] = b, pipes[n] = __atomic_load_n(&slots[s].n[HK_PIPELINE], __ATOMIC_RELAXED);
        snprintf(comms[n], 32, "%s", slots[s].comm);
        n++;
    }
    return n;
}

/* oom_score and oom_score_adj of a process ("self" or a pid); 0 when not readable. Player logs (two players: Xiaomi HyperOS): the
 * server was SIGKILLed with the app alive and /proc/vmstat, PSI and the cgroups closed to the app; a process's own oom files are
 * readable by its uid. The kernel's OOM killer takes the highest score; Android's lmkd and vendors' killers go by adj. */
static int oom_of(const char *who, int *score, int *adj)
{
    char path[64], b[32];
    int got = 0;
    for (int k = 0; k < 2; k++) {
        snprintf(path, sizeof(path), "/proc/%s/%s", who, k ? "oom_score_adj" : "oom_score");
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 0;
        ssize_t r = read(fd, b, sizeof(b) - 1);
        close(fd);
        if (r <= 0) return 0;
        b[r] = 0;
        *(k ? adj : score) = atoi(b);
        got++;
    }
    return got == 2;
}

/* The mem: line's end (server_memory.c): the server's own "S/A", or "?" */
int vkb_hk_self_oom(char *buf, size_t cap)
{
    int s, a;
    return oom_of("self", &s, &a) ? snprintf(buf, cap, "%d/%d", s, a) : snprintf(buf, cap, "?");
}

/* "oom scores ..." while memory is low: the server's and its clients' (the table's slots: the programs that made objects), highest
 * first. Not on a frame path: the mem: thread, at most every 30 s while low and 40 a session. */
static void oom_line(int low_entered)
{
    static time_t last;
    static int said;
    time_t now = time(NULL);
    if (!vkb_mem_low() || said >= 40 || (!low_entered && now - last < 30)) return;
    last = now;
    said++;
    int ss = -1, sa = 0;
    if (!oom_of("self", &ss, &sa)) {
        VKB_WARN("oom scores: not readable here (/proc/self/oom_score)");
        return;
    }
    struct {
        int pid, score, adj;
        char comm[32];
    } c[8];
    int nc = 0;
    for (int s = 0; s < HK_SLOTS; s++) {
        int pid = __atomic_load_n(&slots[s].pid, __ATOMIC_ACQUIRE);
        if (!pid) continue;
        char who[16];
        snprintf(who, sizeof(who), "%d", pid);
        int sc, ad;
        if (!oom_of(who, &sc, &ad)) continue;
        if (nc == 8 && sc <= c[7].score) continue;
        int at = nc < 8 ? nc++ : 7;
        while (at > 0 && c[at - 1].score < sc) c[at] = c[at - 1], at--;
        c[at].pid = pid, c[at].score = sc, c[at].adj = ad;
        memcpy(c[at].comm, slots[s].comm, sizeof(c[at].comm));
        c[at].comm[sizeof(c[at].comm) - 1] = 0;
    }
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "oom scores (the kernel's OOM killer takes the highest score; Android's and vendors' killers go by adj): "
                                       "server %d (adj %d); clients:", ss, sa);
    for (int i = 0; i < nc && n > 0 && n < (int)sizeof(buf); i++)
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, " %s(pid %d) %d (adj %d)%s", c[i].comm, c[i].pid, c[i].score, c[i].adj, i + 1 < nc ? "," : "");
    if (!nc && n > 0 && n < (int)sizeof(buf)) n += snprintf(buf + n, sizeof(buf) - (size_t)n, " none readable");
    if (n > 0 && n < (int)sizeof(buf)) {
        if (nc && c[0].score > ss)
            snprintf(buf + n, sizeof(buf) - (size_t)n, "; highest: %s(pid %d), so the kernel's OOM killer would take it before the server",
                     c[0].comm, c[0].pid);
        else
            snprintf(buf + n, sizeof(buf) - (size_t)n, "; highest: the server");
    }
    VKB_WARN("%s", buf);
}

/* The mem: thread's turn (server_memory.c, every 5 s): memkind at most every VKBRIDGE_MEMKIND_S seconds (60) when a
 * count moved; memtop when due, with a memkind line just before it. */
void vkb_hk_tick(int low_entered, int lines)
{
    static int period = -1;
    static time_t last;
    if (statm_fd < 0) return;
    if (period < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_MEMKIND_S");
        period = e && atoi(e) > 0 ? atoi(e) : 60;
    }
    char top[1024], kinds[1024];
    int due_top = vkb_hk_top_line(top, sizeof(top), low_entered);
    time_t now = time(NULL);
    if (due_top || (lines && now - last >= period)) {
        if (vkb_hk_kind_line(kinds, sizeof(kinds), due_top)) {
            VKB_INFO("%s", kinds);
            last = now;
        }
    }
    if (due_top) VKB_WARN("%s", top);
    oom_line(low_entered);
}
