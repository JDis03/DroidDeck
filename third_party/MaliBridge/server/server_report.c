/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The session report: one file a developer reads to know every issue a session hit, with what is
 * needed to reproduce each - <log dir>/malibridge-report.md for people and malibridge-report.json
 * for tools (tools/malibridge_report_diff.py compares two). DroidDeck's "Share logs" zips the
 * session folder, the server log's directory, so the report goes with it.
 *
 * Until now one tester session showed the first problem and little else: the in-app server
 * printed its self-test only into the first session's log, warnings were scattered over 100k
 * lines, clocks and memory were in other files, and the frame rate came from the tester's eyes
 * (docs: failure-catalogue F46). Here, continuously (rewritten every 5 s while anything changes,
 * atomically, so a crash leaves the last state; and when a process exits or the session changes):
 *   - a summary: "N issues", one line each;
 *   - device, Android, RAM, storage, bridge build and protocol, environment and overrides;
 *   - the startup probe's results and what it switched on (server_probe.c), the emulation masks;
 *   - per client process (Steam app id from its pipeline-cache key, exe name, engine - DXVK,
 *     vkd3d-proton, Zink - from vkCreateInstance): start, first device, first frame, exit; frames
 *     and frame-time distribution (from the client's vkbridge-frames-<pid>.txt in the same
 *     folder: the server never sees presents); compiles (count, time histogram, the slow ones
 *     with their stage hashes); device-extensions and features it asked for that the driver lacks;
 *     device losses and waits longer than 2 s; its GPU memory peak; clocks, thermal state and
 *     available memory while it ran;
 *   - every error and warning (and every notable info line) as a class: the log call site, per
 *     process, with its count and first occurrence - the count-and-first-text of all of them is
 *     what makes one log enough for several fixes;
 *   - artefacts written this session (stuck-spirv/, failed-*.spv, stuck-pipelines, dumps).
 * VKBRIDGE_REPORT=0 turns it off; without a server log (host tests) VKBRIDGE_REPORT_DIR names
 * the folder.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_limit.h"

#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#ifndef VKB_GIT
#define VKB_GIT "unknown"
#endif

#define RP_PROCS 64
#define RP_WIN 360 /* perf windows kept per process for the session card (an hour of 10-s windows) */
#define CARD_VERSION 2 /* 2: a loading window = load work (compile/upload share), not fps/busy; stuck list none/read */
#define RP_CLASSES 768
#define RP_SLOW 8
#define RP_FAILED 4
#define RP_FKEYS 32 /* failed pipelines told apart by their stages (the same one asked again: a player's NMS, 239 failed) */
#define RP_POL 8   /* CPU policies (clusters) followed */
#define RP_FQ 24   /* distinct clocks counted per cluster and process */
#define HELD_SHARE 60   /* % of a process's samples at one clock that make a cluster "held"... */
#define HELD_ABOVE 10   /* ...with at most this % above it... */
#define HELD_MIN 5      /* ...over at least this many samples (10 s) */
#define FIRST 320

extern char **environ;

typedef struct rp_class {
    const char *fmt; /* the call site (its format string) is the class */
    int level;
    int pid;         /* 0: the server's own threads */
    uint32_t count;
    double first_s, last_s;
    char first[FIRST];
} rp_class;

typedef struct rp_proc {
    int pid;
    char comm[32], key[48];
    char app[64], engine[64];
    int wine; /* looks like a Wine / Proton program (exe_like at hello); the engine is checked when it is known */
    char preset[400]; /* the game's preset (server_presets.c), "" without one */
    char preset_note[1100]; /* its built-in preset not applied on this GPU (server_presets.c), or "" */
    uint32_t engine_version, api;
    double t_hello, t_device, t_gone; /* session seconds */
    int devices, devices_failed, alive;
    /* compiles */
    uint64_t compiles, compile_fail;
    uint64_t fail_by[5]; /* failed creates by result: out of host memory, out of device memory, initialization failed, pipeline compile required, other */
    int fail_other_r;     /* the last 'other' result */
    char failed[RP_FAILED][200]; /* the first failed creates: kind, time, result, stages */
    uint32_t nfailed;
    struct { uint64_t k; uint32_t n; int r; double first_s; char st[120]; } fkey[RP_FKEYS]; /* failed creates by stages */
    uint32_t nfkeys;
    uint64_t fkey_again, fkey_untracked; /* creates of a pipeline that had failed before; failed ones past the table */
    double compile_ms, compile_max_ms;
    uint32_t hist[8];
    uint64_t fb_built, fb_hits; /* with the driver's creation feedback: built, found in the pipeline cache */
    char slow[RP_SLOW][220];
    uint32_t nslow;
    char features[400], exts[600];
    /* device losses and long waits */
    uint32_t lost, long_waits;
    double long_wait_max_ms;
    char lost_first[200];
    char lost_cause[760]; /* the loss record's line (server_lostlog.c), the first */
    /* while it ran */
    int64_t gpu_mem_peak;
    long avail_min_kb;
    unsigned cpu_top_min, cpu_top_max, cpu_cap_min, gpu_min, gpu_max; /* cpu_cap_min 0: not readable */
    int thermal_max, samples;
    int saver_samples; /* clock-log samples with Android's Power saver on (' saver 1') */
    /* each cluster's clocks while it ran (MHz, samples at it): a cluster that sits at one clock
     * below what it reaches is being held there (a power mode, a per-app policy) */
    uint16_t fq_mhz[RP_POL][RP_FQ], fq_n[RP_POL][RP_FQ];
    uint16_t pol_samples[RP_POL];
    /* frames: the client's own line */
    char frames[700];
    double first_frame_s;
    double last_frame_s; /* the last present the line counts (session seconds; 0: none) */
    double fps_p50;
    /* from the same line (a newer client's): swapchains asked for, memory exported or imported as
     * fds; -1: not said */
    int swapchains;
    long long external;
    /* the session card: its perf windows (server_perf.c 'perf:' lines, read here as they are
     * logged) and the pipeline cache it loaded */
    struct { float s, fps; short busy; unsigned short mhz; unsigned char load; } win[RP_WIN];
    int nwin;
    unsigned long pcache_kb;
    /* what limited the frames while it presented (VKBRIDGE_GPU_BUSY; server_limit.c) */
    lm_stats lim;
} rp_proc;

/* A process that shows its frames some other way than a swapchain of the bridge's: none asked
 * for, and memory passed on as fds (nested gamescope to the outer compositor, Xwayland, Zink
 * under X: steamwebhelper). The bridge does not see those frames; "no frame presented" would be
 * wrong. */
static int presents_elsewhere(const rp_proc *p)
{
    return p->swapchains == 0 && p->external > 0;
}

static pthread_mutex_t rlock = PTHREAD_MUTEX_INITIALIZER;
static __thread int in_report; /* our own log lines are not fed back in */
static char rdir[600];
static char clocks_log[700];
static double t0_mono;
static time_t t0_wall;
static rp_class classes[RP_CLASSES];
static int nclasses, dropped_classes;
static rp_proc procs[RP_PROCS];
static int nprocs;

/* Another process presented frames after [since] (session seconds): the one that is asked about is
 * not the picture in front (the Steam UI or the Wine desktop behind a game), so its quiet is not a
 * fault. */
static int other_presented_after(const rp_proc *p, double since)
{
    for (int i = 0; i < nprocs; i++)
        if (&procs[i] != p && procs[i].last_frame_s > since) return 1;
    return 0;
}
/* dirty: set by any logging thread under rlock, cleared by write_report under rlock, and peeked
 * by report_main (once per 5 s) without it: atomic, relaxed - it is only a "write soon" flag,
 * the data it announces is read under rlock. rdir_on: rdir[0] != 0, for the unlocked early-outs
 * (every logging thread, every compile/cache call): stored (release) after rdir is written under
 * rlock, so a reader that sees it also sees the path. started_thread: vkb_report_session only. */
static _Atomic int dirty, rdir_on;
static int started_thread;
#define DIRTY_SET() atomic_store_explicit(&dirty, 1, memory_order_relaxed)
#define DIRTY_GET() atomic_load_explicit(&dirty, memory_order_relaxed)
#define RDIR_ON() atomic_load_explicit(&rdir_on, memory_order_acquire)
static long avail_min_kb = -1, mem_total_kb;

/* The black box: one BB_REC-byte text record a second into a BB_SLOTS ring file,
 * vkbridge-blackbox.bin next to the server log (the path from --log, no new argument), so a phone that restarts or a server
 * that is killed leaves its last seconds: memory, and per live process its compiles in that second, long GPU waits, losses
 * and a request that has not returned. Written by the report thread with a plain pwrite after rlock is let go: no
 * sync call here (the app syncs the session folder's top-level files every 2 s), nothing on a request's path, only the
 * report's own never-freed tables are read. The app renders the newest records to blackbox.txt; the .bin never leaves the phone. */
#define BB_REC 256
#define BB_SLOTS 256
static pthread_mutex_t bblock = PTHREAD_MUTEX_INITIALIZER; /* the ring's fd: the report thread and a session switch only */
static _Atomic int bb_fd = -1;
static unsigned bb_slot;
static long bb_avail_kb = -1, bb_rss_kb;
static struct { int pid; uint64_t compiles; } bb_prev[RP_PROCS];
static int64_t rss_peak_kb;

/* "N MB", or "unreadable" when the sampler never read a value (a kernel or ROM that hides /proc/meminfo or the
 * process's status reads -1 or 0 there, and "0 MB" looked like a real reading). */
static const char *mb_text(char *buf, size_t n, long long kb)
{
    if (kb <= 0) return "unreadable";
    snprintf(buf, n, "%lld MB", kb / 1024);
    return buf;
}
static unsigned cpu_cap_min, gpu_min_all, gpu_max_all; /* cpu_cap_min 0: no cluster's cap was readable */
/* the CPU policies by slot (policyN), with the highest and lowest clock each showed this session
 * and its hardware maximum (cpuinfo_max_freq; 0: not readable), MHz */
static int pol_id[RP_POL], npol;
static unsigned pol_seen_max[RP_POL], pol_seen_min[RP_POL], pol_hw[RP_POL];
static int thermal_max_all = -1;
static char gpu_src[200];

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static double now_s(void) { return mono_s() - t0_mono; }

/* Times the whole server was frozen (session seconds): the report thread ticks once a second, so a tick that comes 5 s or more
 * late means the process did not run (the app suspends the whole session while it is in the background; player logs showed
 * 'presents stopped 1399 s before it exited' over such a gap, the server's own log silent for all of it). A game that hangs while
 * the bridge runs on keeps the ticks coming, so it is never counted here. Under rlock. */
#define RP_FROZEN 16
static double frozen_from[RP_FROZEN], frozen_to[RP_FROZEN], frozen_lost_s;
static int nfrozen;

static void frozen_add(double from, double to)
{
    if (nfrozen < RP_FROZEN) {
        frozen_from[nfrozen] = from;
        frozen_to[nfrozen++] = to;
    } else frozen_lost_s += to - from;
}

/* how long of [a, b] the server was frozen */
static double frozen_within(double a, double b)
{
    double t = 0;
    for (int i = 0; i < nfrozen; i++) {
        double lo = frozen_from[i] > a ? frozen_from[i] : a, hi = frozen_to[i] < b ? frozen_to[i] : b;
        if (hi > lo) t += hi - lo;
    }
    return t;
}

static int off(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_REPORT");
    return (v && !strcmp(v, "0")) || !RDIR_ON();
}

static rp_proc *proc_find(int pid, int make)
{
    for (int i = 0; i < nprocs; i++)
        if (procs[i].pid == pid) return &procs[i];
    if (!make) return NULL;
    if (nprocs == RP_PROCS) {
        /* the oldest gone process makes room */
        for (int i = 0; i < nprocs; i++)
            if (!procs[i].alive) {
                memmove(&procs[i], &procs[i + 1], (size_t)(nprocs - i - 1) * sizeof(procs[0]));
                nprocs--;
                break;
            }
        if (nprocs == RP_PROCS) return NULL;
    }
    rp_proc *p = &procs[nprocs++];
    memset(p, 0, sizeof(*p));
    p->pid = pid;
    p->avail_min_kb = -1;
    p->first_frame_s = -1;
    p->swapchains = -1;
    p->external = -1;
    return p;
}

static int cur_pid(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->proc ? t->proc->pid : 0;
}

/* ------------------------------------------------------------------ log classes */

static int notable(const char *msg)
{
    static const char *const words[] = {"refused", "fail", "lost", "not emulated", "approximat", "dropped", "skipped", "cut to", "TIMED OUT",
                                        "stuck", "crash", "unsupported", "not supported", "lacks", "fallback", "cannot",
                                        "unknown", "never", "too ", "exceed", "no ordinary", "emulated instead", "replaced", "denied"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        if (strcasestr(msg, words[i])) return 1;
    return 0;
}


/* The session card's inputs from log lines the report sees anyway: a perf window (any thread logs it, the pid is in the
 * line) with its load work (card v2), the pipeline cache a device loaded (logged on the client's own thread). */
static void card_line(const char *msg)
{
    if (!strncmp(msg, "perf: pid=", 10)) {
        int pid = atoi(msg + 10);
        const char *f = strstr(msg, " fps="), *b = strstr(msg, " gpu_busy="), *m = strstr(msg, " gpu_mhz="), *w = strstr(msg, " s="),
                   *cm = strstr(msg, " compile_ms="), *um = strstr(msg, " upload_ms=");
        if (pid <= 0 || !f) return;
        pthread_mutex_lock(&rlock);
        rp_proc *p = proc_find(pid, 0);
        if (p && p->nwin < RP_WIN) {
            p->win[p->nwin].s = (float)now_s();
            p->win[p->nwin].fps = (float)atof(f + 5);
            p->win[p->nwin].busy = (short)(b && b[10] != '?' ? atoi(b + 10) : -1);
            p->win[p->nwin].mhz = (unsigned short)(m && m[9] != '?' ? atoi(m + 9) : 0);
            /* card v2: a loading window = the bridge's load work in it (compile + upload time >= 15 % of the window, the share the
             * COMPILE/UPLOAD verdicts use, server_perf.c T_WORK_SHARE), not fps/busy: RE8's castle load runs at ~50 fps and its
             * standing gameplay at 12 fps on the S10+ (card v1 swapped them) */
            double wall_ms = w ? atof(w + 3) * 1000.0 : 0;
            p->win[p->nwin].load = wall_ms > 0 && (cm ? atof(cm + 12) : 0) + (um ? atof(um + 11) : 0) >= 0.15 * wall_ms;
            p->nwin++;
            DIRTY_SET();
        }
        pthread_mutex_unlock(&rlock);
        return;
    }
    const char *kb = strstr(msg, " KB loaded)");
    if (kb && strstr(msg, "pipeline cache ")) {
        const char *q = kb;
        while (q > msg && q[-1] >= '0' && q[-1] <= '9') q--;
        pthread_mutex_lock(&rlock);
        rp_proc *p = proc_find(cur_pid(), 0);
        if (p) p->pcache_kb += strtoul(q, NULL, 10);
        pthread_mutex_unlock(&rlock);
        return;
    }
}

void vkb_report_log(int level, const char *fmt, const char *msg)
{
    if (in_report || level > VKB_LOG_INFO || !RDIR_ON()) return;
    card_line(msg);
    if (level == VKB_LOG_INFO && !notable(msg)) return;
    int pid = cur_pid();
    pthread_mutex_lock(&rlock);
    rp_class *c = NULL;
    for (int i = nclasses - 1; i >= 0 && !c; i--)
        if (classes[i].fmt == fmt && classes[i].pid == pid) c = &classes[i];
    if (!c && nclasses < RP_CLASSES) {
        c = &classes[nclasses++];
        memset(c, 0, sizeof(*c));
        c->fmt = fmt;
        c->pid = pid;
        c->level = level;
        c->first_s = now_s();
        snprintf(c->first, sizeof(c->first), "%s", msg);
        DIRTY_SET();
    } else if (!c) {
        dropped_classes++;
    }
    if (c) {
        c->count++;
        c->last_s = now_s();
        if (level < VKB_LOG_INFO) DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
}

/* ------------------------------------------------------------------ events */

/* ".exe" anywhere in s[0..n) (any case) */
static int has_exe(const char *s, size_t n)
{
    for (size_t i = 0; i + 4 <= n; i++)
        if (s[i] == '.' && !strncasecmp(s + i, ".exe", 4)) return 1;
    return 0;
}

/* A Wine / Proton program: its name or command line names an .exe (Wine puts the Windows path in argv), or it is a
 * Steam game (a steam<appid> key: Proton, or a Linux game Steam started). A KDE or Linux program is none of these, so
 * the report does not send its player for a Proton log (a player log: ksplashqml, kup-daemon, ksecretd...). Read once at
 * hello: the process may be gone when the report names it. */
static int exe_like(int pid, const char *comm, const char *pkey)
{
    if (has_exe(comm, strlen(comm)) || !strncmp(pkey, "steam", 5)) return 1;
    char path[64], buf[4096];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    int fd = pid > 0 ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    return n > 0 && has_exe(buf, (size_t)n);
}

/* The engine names DXVK and vkd3d(-proton) give their instances: Windows games under Wine. */
static int wine_engine(const char *engine)
{
    return !strncasecmp(engine, "DXVK", 4) || !strncasecmp(engine, "vkd3d", 5);
}

void vkb_report_hello(vkb_srv_proc *pr)
{
    pthread_mutex_lock(&rlock);
    rp_proc *p = proc_find(pr->pid, 1);
    if (p) {
        snprintf(p->comm, sizeof(p->comm), "%s", pr->comm);
        snprintf(p->key, sizeof(p->key), "%s", pr->pkey);
        p->wine = exe_like(pr->pid, p->comm, p->key);
        vkb_preset_text(pr, p->preset, sizeof(p->preset));
        vkb_preset_note(pr, p->preset_note, sizeof(p->preset_note));
        if (!p->alive) p->t_hello = now_s();
        p->alive = 1;
        p->t_gone = 0;
        DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
}

static void write_report(int final);
static void read_frames(void);

void vkb_report_gone(vkb_srv_proc *pr)
{
    pthread_mutex_lock(&rlock);
    rp_proc *p = proc_find(pr->pid, 0);
    if (p) {
        p->alive = 0;
        p->t_gone = now_s();
        DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
    if (p && !off()) {
        read_frames(); /* its last numbers */
        write_report(0);
    }
}

void vkb_report_instance(vkb_srv_table *t, const VkInstanceCreateInfo *ci)
{
    if (!t->proc || !ci->pApplicationInfo) return;
    const VkApplicationInfo *a = ci->pApplicationInfo;
    pthread_mutex_lock(&rlock);
    rp_proc *p = proc_find(t->proc->pid, 1);
    if (p) {
        if (a->pApplicationName && *a->pApplicationName) snprintf(p->app, sizeof(p->app), "%s", a->pApplicationName);
        if (a->pEngineName && *a->pEngineName) {
            snprintf(p->engine, sizeof(p->engine), "%s", a->pEngineName);
            p->engine_version = a->engineVersion;
        }
        if (a->apiVersion > p->api) p->api = a->apiVersion;
        DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
}

void vkb_report_features(const VkPhysicalDeviceFeatures *want, const VkPhysicalDeviceFeatures *have, char *out, size_t cap)
{
    static const char *const names[] = {
        "robustBufferAccess", "fullDrawIndexUint32", "imageCubeArray", "independentBlend", "geometryShader", "tessellationShader",
        "sampleRateShading", "dualSrcBlend", "logicOp", "multiDrawIndirect", "drawIndirectFirstInstance", "depthClamp", "depthBiasClamp",
        "fillModeNonSolid", "depthBounds", "wideLines", "largePoints", "alphaToOne", "multiViewport", "samplerAnisotropy",
        "textureCompressionETC2", "textureCompressionASTC_LDR", "textureCompressionBC", "occlusionQueryPrecise", "pipelineStatisticsQuery",
        "vertexPipelineStoresAndAtomics", "fragmentStoresAndAtomics", "shaderTessellationAndGeometryPointSize", "shaderImageGatherExtended",
        "shaderStorageImageExtendedFormats", "shaderStorageImageMultisample", "shaderStorageImageReadWithoutFormat",
        "shaderStorageImageWriteWithoutFormat", "shaderUniformBufferArrayDynamicIndexing", "shaderSampledImageArrayDynamicIndexing",
        "shaderStorageBufferArrayDynamicIndexing", "shaderStorageImageArrayDynamicIndexing", "shaderClipDistance", "shaderCullDistance",
        "shaderFloat64", "shaderInt64", "shaderInt16", "shaderResourceResidency", "shaderResourceMinLod", "sparseBinding",
        "sparseResidencyBuffer", "sparseResidencyImage2D", "sparseResidencyImage3D", "sparseResidency2Samples", "sparseResidency4Samples",
        "sparseResidency8Samples", "sparseResidency16Samples", "sparseResidencyAliased", "variableMultisampleRate", "inheritedQueries"};
    const VkBool32 *w = (const VkBool32 *)want, *h = (const VkBool32 *)have;
    size_t len = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]) && len < cap; i++)
        if (w[i] && !h[i]) len += (size_t)snprintf(out + len, cap - len, "%s%s", len ? " " : "", names[i]);
}

void vkb_report_device(vkb_srv_table *inst, const VkDeviceCreateInfo *ci, VkResult r, const char *dropped, const char *not_passed)
{
    (void)ci;
    if (!inst->proc) return;
    pthread_mutex_lock(&rlock);
    rp_proc *p = proc_find(inst->proc->pid, 1);
    if (p) {
        if (r == VK_SUCCESS) {
            if (!p->devices) p->t_device = now_s();
            p->devices++;
        } else {
            p->devices_failed++;
        }
        if (dropped && *dropped && !strstr(p->features, dropped))
            snprintf(p->features + strlen(p->features), sizeof(p->features) - strlen(p->features), "%s%s", p->features[0] ? " " : "", dropped);
        /* each name once */
        char buf[600];
        snprintf(buf, sizeof(buf), "%s", not_passed ? not_passed : "");
        for (char *s = strtok(buf, " "); s; s = strtok(NULL, " ")) {
            size_t n = strlen(s), have = 0;
            for (const char *q = p->exts; (q = strstr(q, s)); q += n)
                if ((q == p->exts || q[-1] == ' ') && (q[n] == ' ' || !q[n])) have = 1;
            size_t len = strlen(p->exts);
            if (!have && len + n + 2 < sizeof(p->exts)) snprintf(p->exts + len, sizeof(p->exts) - len, "%s%s", len ? " " : "", s);
        }
        DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
}

static const char *vk_result_name(VkResult r)
{
    switch (r) {
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_PIPELINE_COMPILE_REQUIRED: return "VK_PIPELINE_COMPILE_REQUIRED";
    default: return NULL;
    }
}

/* A failed create's stages (the guard's account() names them) as a key: the game asking for the same failed pipeline again
 * (a retry loop: no picture for it, the compile cost paid each time) is told from many different ones failing once. */
static uint64_t fkey_hash(int compute, const char *st)
{
    uint64_t h = 1469598103934665603ull ^ (uint64_t)(compute ? 'c' : 'g');
    for (; *st; st++) h = (h ^ (unsigned char)*st) * 1099511628211ull;
    return h;
}

/* 2, 4, 8, ... times: a line each (a pipeline asked 1000 times writes 10) */
static int fkey_tell(uint32_t n) { return n >= 2 && !(n & (n - 1)); }

void vkb_report_compile(vkb_srv_table *t, int compute, uint32_t n, double ms, VkResult r, const char *slow)
{
    char again[400];
    again[0] = 0;
    if (!t || !t->proc || !RDIR_ON()) return;
    static const double edges[7] = {10, 50, 200, 1000, 2000, 5000, 10000};
    int b = 0;
    while (b < 7 && ms >= edges[b]) b++;
    pthread_mutex_lock(&rlock);
    rp_proc *p = proc_find(t->proc->pid, 1);
    if (p) {
        p->compiles += n ? n : 1;
        p->compile_ms += ms;
        if (ms > p->compile_max_ms) p->compile_max_ms = ms;
        p->hist[b]++;
        if (r != VK_SUCCESS) {
            p->compile_fail++;
            int k = r == VK_ERROR_OUT_OF_HOST_MEMORY ? 0 : r == VK_ERROR_OUT_OF_DEVICE_MEMORY ? 1 : r == VK_ERROR_INITIALIZATION_FAILED ? 2
                  : r == VK_PIPELINE_COMPILE_REQUIRED ? 3 : 4;
            p->fail_by[k] += n ? n : 1;
            if (k == 4) p->fail_other_r = (int)r;
            if (p->nfailed < RP_FAILED) {
                const char *rn = vk_result_name(r);
                char rb[24];
                if (!rn) snprintf(rb, sizeof(rb), "VkResult %d", (int)r), rn = rb;
                snprintf(p->failed[p->nfailed++], sizeof(p->failed[0]), "%s at %.0f s, %s%s%s", compute ? "compute" : "graphics", now_s(), rn,
                         slow && *slow ? ": " : "", slow && *slow ? slow : "");
            }
            if (slow && *slow) {
                uint64_t k = fkey_hash(compute, slow);
                uint32_t i = 0;
                while (i < p->nfkeys && p->fkey[i].k != k) i++;
                if (i == p->nfkeys && p->nfkeys < RP_FKEYS) {
                    p->fkey[i].k = k, p->fkey[i].n = 0, p->fkey[i].first_s = now_s();
                    snprintf(p->fkey[i].st, sizeof(p->fkey[i].st), "%s", slow);
                    p->nfkeys++;
                }
                if (i < p->nfkeys) {
                    uint32_t c = ++p->fkey[i].n;
                    int prev = p->fkey[i].r;
                    p->fkey[i].r = (int)r;
                    if (c > 1) p->fkey_again++;
                    if (fkey_tell(c)) {
                        const char *rn = vk_result_name(r);
                        char rb[24];
                        if (!rn) snprintf(rb, sizeof(rb), "VkResult %d", (int)r), rn = rb;
                        snprintf(again, sizeof(again), "process %d (%s): a %s pipeline that failed before was asked for again: failed %u times in "
                                 "%.0f s, now %s%s (stages %s)", p->pid, p->comm[0] ? p->comm : "?", compute ? "compute" : "graphics", c,
                                 now_s() - p->fkey[i].first_s, rn, prev != (int)r ? ", the result changed" : "", p->fkey[i].st);
                    }
                } else {
                    p->fkey_untracked++;
                }
            }
            DIRTY_SET();
        }
        if (slow && *slow && ms >= 2000.0 && p->nslow < RP_SLOW) { /* a failed one gets its stages for the failed list too */
            snprintf(p->slow[p->nslow++], sizeof(p->slow[0]), "%s %.0f ms at %.0f s, %s: %s", compute ? "compute" : "graphics", ms, now_s(),
                     r == VK_SUCCESS ? "built" : "failed", slow);
            DIRTY_SET();
        }
    }
    pthread_mutex_unlock(&rlock);
    if (again[0]) VKB_WARN("%s", again);
}

void vkb_report_cache_hits(vkb_srv_table *t, uint64_t built, uint64_t hits)
{
    if (!t || !t->proc || !RDIR_ON()) return;
    pthread_mutex_lock(&rlock);
    rp_proc *p = proc_find(t->proc->pid, 1);
    if (p) {
        p->fb_built += built;
        p->fb_hits += hits;
        DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
}

/* ------------------------------------------------------------------ device-lost watch */

typedef struct vkb_report_dev {
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkWaitForFences wait_fences;
    PFN_vkWaitSemaphores wait_sems;
    PFN_vkDeviceWaitIdle device_idle;
    PFN_vkQueueWaitIdle queue_idle;
    int lost_logged;
} vkb_report_dev;

static void watch_result(const char *call, VkResult r, double ms)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (r != VK_ERROR_DEVICE_LOST && ms < 2000.0) return;
    int pid = t && t->proc ? t->proc->pid : 0;
    if (r == VK_ERROR_DEVICE_LOST && t && t->report && !t->report->lost_logged) {
        t->report->lost_logged = 1;
        VKB_ERR("device %u LOST: %s returned VK_ERROR_DEVICE_LOST (process %d) - VKBRIDGE_HANG_DETECT=1 names the job", t->id, call, pid);
    }
    pthread_mutex_lock(&rlock);
    rp_proc *p = proc_find(pid, pid != 0);
    if (p) {
        if (r == VK_ERROR_DEVICE_LOST) {
            if (!p->lost) snprintf(p->lost_first, sizeof(p->lost_first), "%s at %.1f s", call, now_s());
            p->lost++;
        } else {
            p->long_waits++;
            if (ms > p->long_wait_max_ms) p->long_wait_max_ms = ms;
        }
        DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
}

void vkb_report_lost_cause(int pid, const char *line)
{
    if (!RDIR_ON()) return;
    pthread_mutex_lock(&rlock);
    rp_proc *p = proc_find(pid, pid != 0);
    if (p && !p->lost_cause[0]) {
        snprintf(p->lost_cause, sizeof(p->lost_cause), "%s", line);
        DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
}

static vkb_report_dev *rdev(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t ? t->report : NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL rp_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f)
{
    vkb_report_dev *d = rdev();
    VkResult r = d ? d->submit(q, n, s, f) : VK_ERROR_DEVICE_LOST;
    if (r == VK_ERROR_DEVICE_LOST) watch_result("vkQueueSubmit", r, 0);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL rp_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f)
{
    vkb_report_dev *d = rdev();
    VkResult r = d ? d->submit2(q, n, s, f) : VK_ERROR_DEVICE_LOST;
    if (r == VK_ERROR_DEVICE_LOST) watch_result("vkQueueSubmit2", r, 0);
    return r;
}

/* A wait that returned VK_TIMEOUT before the app's timeout had passed (on a wait with no timeout,
 * at all): the driver's bug (a player log); wait_retry waits on, so this is seen with it off. Once per kind. */
static void early_timeout(const char *call, VkResult r, double t, uint64_t timeout, int *said)
{
    if (r != VK_TIMEOUT || !timeout || __atomic_load_n(said, __ATOMIC_RELAXED)) return;
    double took = mono_s() - t;
    if (timeout != UINT64_MAX && took * 1e9 + 2e6 >= (double)timeout) return;
    if (__atomic_exchange_n(said, 1, __ATOMIC_RELAXED)) return;
    vkb_srv_table *tb = vkb_srv_current_table();
    char tmo[48];
    if (timeout == UINT64_MAX) snprintf(tmo, sizeof(tmo), "no timeout");
    else snprintf(tmo, sizeof(tmo), "timeout %.3f s", timeout / 1e9);
    VKB_WARN("device %u: %s returned VK_TIMEOUT after %.3f s, before the app's deadline (%s; process %d): DXVK takes this as a "
             "lost device (logged once)", tb ? tb->id : 0, call, took, tmo, tb && tb->proc ? tb->proc->pid : 0);
}
static int early_fences, early_sems;

/* A fence or semaphore wait that came back VK_SUCCESS after VKB_HANG_REC_MS or more (the time measured above anyway): the
 * device's hang record (server_lost.c; the waits the driver failed or timed out early are recorded while they go on, by
 * server_wait.c's retries). */
static void hang_back(VkDevice dev, const char *call, double ms, uint64_t h, uint64_t v, int by)
{
    char what[200];
    snprintf(what, sizeof(what), "%s waited %.1f s for the GPU and came back VK_SUCCESS", call, ms / 1000.0);
    vkb_lost_hang(dev, what, h, v, by);
}

static VKAPI_ATTR VkResult VKAPI_CALL rp_WaitForFences(VkDevice dev, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout)
{
    vkb_report_dev *d = rdev();
    double t = mono_s();
    VkResult r = d ? d->wait_fences(dev, n, f, all, timeout) : VK_ERROR_DEVICE_LOST;
    double ms = r == VK_SUCCESS ? (mono_s() - t) * 1000.0 : 0;
    watch_result("vkWaitForFences", r, ms);
    if (ms >= VKB_HANG_REC_MS) hang_back(dev, "vkWaitForFences", ms, n && f ? (uint64_t)(uintptr_t)f[0] : 0, 0, n && f ? 1 : 0);
    early_timeout("vkWaitForFences", r, t, timeout, &early_fences);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL rp_WaitSemaphores(VkDevice dev, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
    vkb_report_dev *d = rdev();
    double t = mono_s();
    VkResult r = d ? d->wait_sems(dev, wi, timeout) : VK_ERROR_DEVICE_LOST;
    double ms = r == VK_SUCCESS ? (mono_s() - t) * 1000.0 : 0;
    watch_result("vkWaitSemaphores", r, ms);
    if (ms >= VKB_HANG_REC_MS && wi && wi->semaphoreCount && wi->pSemaphores && wi->pValues)
        hang_back(dev, "vkWaitSemaphores", ms, (uint64_t)(uintptr_t)wi->pSemaphores[0], wi->pValues[0], 2);
    early_timeout("vkWaitSemaphores", r, t, timeout, &early_sems);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL rp_DeviceWaitIdle(VkDevice dev)
{
    vkb_report_dev *d = rdev();
    VkResult r = d ? d->device_idle(dev) : VK_ERROR_DEVICE_LOST;
    watch_result("vkDeviceWaitIdle", r, 0);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL rp_QueueWaitIdle(VkQueue q)
{
    vkb_report_dev *d = rdev();
    VkResult r = d ? d->queue_idle(q) : VK_ERROR_DEVICE_LOST;
    watch_result("vkQueueWaitIdle", r, 0);
    return r;
}

void vkb_report_device_init(vkb_srv_table *t)
{
    if (off()) return;
    vkb_report_dev *d = calloc(1, sizeof(*d));
    if (!d) return;
    vkb_dispatch *dt = &t->dt;
    d->submit = dt->vkQueueSubmit;
    d->submit2 = dt->vkQueueSubmit2;
    d->wait_fences = dt->vkWaitForFences;
    d->wait_sems = dt->vkWaitSemaphores;
    d->device_idle = dt->vkDeviceWaitIdle;
    d->queue_idle = dt->vkQueueWaitIdle;
    t->report = d;
    if (d->submit) dt->vkQueueSubmit = rp_QueueSubmit;
    if (d->submit2) dt->vkQueueSubmit2 = rp_QueueSubmit2;
    if (d->wait_fences) dt->vkWaitForFences = rp_WaitForFences;
    if (d->wait_sems) dt->vkWaitSemaphores = rp_WaitSemaphores;
    if (d->device_idle) dt->vkDeviceWaitIdle = rp_DeviceWaitIdle;
    if (d->queue_idle) dt->vkQueueWaitIdle = rp_QueueWaitIdle;
}

void vkb_report_device_destroy(vkb_srv_table *t)
{
    free(t->report);
    t->report = NULL;
}

/* ------------------------------------------------------------------ sampling */

static long read_num(const char *path)
{
    char b[64];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    char *e;
    long v = strtol(b, &e, 10);
    return e == b ? -1 : v;
}

static long meminfo_kb(const char *key)
{
    FILE *f = fopen("/proc/meminfo", "re");
    if (!f) return -1;
    char line[160];
    long v = -1;
    size_t n = strlen(key);
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, key, n) && line[n] == ':') {
            v = strtol(line + n + 1, NULL, 10);
            break;
        }
    fclose(f);
    return v;
}

static long self_rss_kb(void)
{
    FILE *f = fopen("/proc/self/status", "re");
    if (!f) return -1;
    char line[160];
    long v = -1;
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, "VmRSS:", 6)) v = strtol(line + 6, NULL, 10);
    fclose(f);
    return v;
}

/* The GPU clock in MHz from the first source the app may read (ClockLogComponent's list). */
static long gpu_mhz(void)
{
    static const char *const fixed[] = {"/sys/kernel/gpu/gpu_clock", "/sys/class/misc/mali0/device/cur_freq", "/sys/class/misc/mali0/device/clock",
                                        "/sys/kernel/ged/hal/current_freqency", "/sys/kernel/ged/hal/current_frequency"};
    if (!gpu_src[0]) {
        for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]) && !gpu_src[0]; i++)
            if (read_num(fixed[i]) > 0) snprintf(gpu_src, sizeof(gpu_src), "%s", fixed[i]);
        DIR *d = gpu_src[0] ? NULL : opendir("/sys/class/devfreq");
        struct dirent *e;
        while (d && (e = readdir(d)) && !gpu_src[0]) {
            if (!strcasestr(e->d_name, "mali") && !strcasestr(e->d_name, "gpu")) continue;
            char p[300];
            snprintf(p, sizeof(p), "/sys/class/devfreq/%s/cur_freq", e->d_name);
            if (read_num(p) > 0) snprintf(gpu_src, sizeof(gpu_src), "%.199s", p);
        }
        if (d) closedir(d);
        if (!gpu_src[0]) snprintf(gpu_src, sizeof(gpu_src), "-");
    }
    if (gpu_src[0] == '-') return -1;
    long v = read_num(gpu_src);
    if (v <= 0) return -1;
    return v > 10000000 ? v / 1000000 : v > 10000 ? v / 1000 : v;
}

/* VKBRIDGE_CPUFREQ_DIR: where the CPU policies are (host tests; /sys/devices/system/cpu/cpufreq). */
static const char *cpufreq_dir(void)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_CPUFREQ_DIR");
    return v && *v ? v : "/sys/devices/system/cpu/cpufreq";
}

/* CPU: the fastest cluster's current clock (MHz), and the lowest cap any cluster has (scaling max
 * against hardware max, %: Samsung's SSRM lowers scaling_max_freq when the device warms); 0 when no
 * cluster's cap could be read (HyperOS refuses scaling_max_freq: "capped to 100%" would be a guess).
 * Each policy's number, current clock and hardware maximum (MHz, 0: unread) into id/cur/hw, *n of them. */
static void cpu_sample(unsigned *top, unsigned *cap, int *id, unsigned *cur_mhz, unsigned *hw_mhz, int *n)
{
    *top = 0;
    *cap = 0;
    *n = 0;
    const char *base = cpufreq_dir();
    DIR *d = opendir(base);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "policy", 6)) continue;
        char p[600];
        snprintf(p, sizeof(p), "%.300s/%.200s/scaling_cur_freq", base, e->d_name);
        long cur = read_num(p);
        snprintf(p, sizeof(p), "%.300s/%.200s/scaling_max_freq", base, e->d_name);
        long max = read_num(p);
        snprintf(p, sizeof(p), "%.300s/%.200s/cpuinfo_max_freq", base, e->d_name);
        long hw = read_num(p);
        if (cur > 0 && (unsigned)(cur / 1000) > *top) *top = (unsigned)(cur / 1000);
        if (max > 0 && hw > 0 && (!*cap || (unsigned)(max * 100 / hw) < *cap)) *cap = (unsigned)(max * 100 / hw);
        if (*n < RP_POL) {
            id[*n] = atoi(e->d_name + 6);
            cur_mhz[*n] = cur > 0 ? (unsigned)(cur / 1000) : 0;
            hw_mhz[*n] = hw > 0 ? (unsigned)(hw / 1000) : 0;
            (*n)++;
        }
    }
    closedir(d);
}

/* The slot of policy `id`, a new one if there is room; -1 without. Under rlock. */
static int pol_slot(int id)
{
    for (int i = 0; i < npol; i++)
        if (pol_id[i] == id) return i;
    if (npol == RP_POL) return -1;
    pol_id[npol] = id;
    pol_seen_max[npol] = pol_seen_min[npol] = pol_hw[npol] = 0;
    return npol++;
}

/* The clusters held at one clock while process p ran, as "p0 1400 MHz 72%, p7 1850 MHz 76%"
 * (in policy order); 0 when none. Held: at least HELD_MIN samples, HELD_SHARE% of them at one
 * clock, at most HELD_ABOVE% above it, that clock not the lowest the cluster showed (a cluster idling at
 * its floor is not held) and below the most it reaches (its hardware maximum, or the highest it showed
 * this session, whichever is more). Under rlock. */
static int held_text(const rp_proc *p, char *out, size_t cap)
{
    size_t len = 0;
    int n = 0;
    out[0] = 0;
    for (int s = 0; s < npol; s++) {
        unsigned total = p->pol_samples[s];
        if (total < HELD_MIN) continue;
        int best = -1;
        for (int k = 0; k < RP_FQ && p->fq_n[s][k]; k++)
            if (best < 0 || p->fq_n[s][k] > p->fq_n[s][best]) best = k;
        if (best < 0) continue;
        unsigned f = p->fq_mhz[s][best], at = p->fq_n[s][best], above = 0;
        for (int k = 0; k < RP_FQ && p->fq_n[s][k]; k++)
            if (p->fq_mhz[s][k] > f) above += p->fq_n[s][k];
        unsigned reach = pol_hw[s] > pol_seen_max[s] ? pol_hw[s] : pol_seen_max[s];
        if (at * 100 < total * HELD_SHARE || above * 100 > total * HELD_ABOVE) continue;
        if (f <= pol_seen_min[s] || f * 10 > reach * 9) continue;
        if (len < cap) len += (size_t)snprintf(out + len, cap - len, "%sp%d %u MHz %u%%", n ? ", " : "", pol_id[s], f, at * 100 / total);
        n++;
    }
    return n;
}

/* Android's thermal status from the app's clock log (vkbridge-clocks.log, the "| thermal N" field), else -1.
 * Only that field: the zones that follow it are named by the phone ("soc_thermal 58.0" on a Kirin 990, a player
 * log), and taking the last "thermal " read a temperature as the status (0-6; anything else is not one). */
static int thermal_status_saver(int *saver);
static int thermal_status(void) { return thermal_status_saver(NULL); }

/* The same last '| thermal N' segment also carries ' saver 1' while Android's Power saver is on (the app's ClockLogComponent
 * writes it only then): *saver 1/0, -1 without a clock log. */
static int thermal_status_saver(int *saver)
{
    if (saver) *saver = -1;
    if (!clocks_log[0]) return -1;
    int fd = open(clocks_log, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char b[400];
    off_t end = lseek(fd, 0, SEEK_END);
    ssize_t n = pread(fd, b, sizeof(b) - 1, end > (off_t)sizeof(b) - 1 ? end - (off_t)sizeof(b) + 1 : 0);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    char *p = NULL, *q = b;
    while ((q = strstr(q, "| thermal "))) p = q++;
    if (!p) return -1;
    if (saver) {
        char *eol = strchr(p, '\n'), *z = strstr(p + 1, " | ");
        if (z && (!eol || z < eol)) eol = z; /* only this field: the zones that follow are named by the phone */
        if (eol) *eol = 0;
        *saver = strstr(p, " saver 1") != NULL;
    }
    int v = atoi(p + 10);
    return v >= 0 && v <= 6 ? v : -1;
}

int vkb_report_thermal(void) { return thermal_status(); }

/* The client's frame statistics (client/frames.c): one line in <dir>/vkbridge-frames-<pid>.txt. */
static void read_frames(void)
{
    char dir[sizeof(rdir)];
    pthread_mutex_lock(&rlock);
    snprintf(dir, sizeof(dir), "%s", rdir);
    pthread_mutex_unlock(&rlock);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        int pid = 0;
        if (sscanf(e->d_name, "vkbridge-frames-%d.txt", &pid) != 1) continue;
        char p[900], line[700];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        FILE *f = fopen(p, "re");
        if (!f) continue;
        int got = fgets(line, sizeof(line), f) != NULL;
        fclose(f);
        if (!got) continue;
        line[strcspn(line, "\n")] = 0;
        pthread_mutex_lock(&rlock);
        rp_proc *pr = proc_find(pid, 1);
        if (pr && strcmp(pr->frames, line)) {
            snprintf(pr->frames, sizeof(pr->frames), "%s", line);
            const char *s = strstr(line, "t_first=");
            double tf = s ? atof(s + 8) : 0;
            if (tf > 0) pr->first_frame_s = tf - t0_mono;
            s = strstr(line, "t_last=");
            double tl = s ? atof(s + 7) : 0;
            if (tl > 0) pr->last_frame_s = tl - t0_mono;
            s = strstr(line, "fps_p50=");
            pr->fps_p50 = s ? atof(s + 8) : 0;
            s = strstr(line, " swapchains=");
            pr->swapchains = s ? atoi(s + 12) : -1;
            s = strstr(line, " external=");
            pr->external = s ? atoll(s + 10) : -1;
            if (!pr->comm[0] && (s = strstr(line, "comm="))) sscanf(s + 5, "%31s", pr->comm);
            DIRTY_SET();
        }
        pthread_mutex_unlock(&rlock);
    }
    closedir(d);
}

/* The busiest live process's presents so far and the time of its last one (CLOCK_MONOTONIC s), from
 * its frames line as last read (every 5 s): for per-frame figures elsewhere (server_hwcnt.c).
 * 0: no process with frames. */
int vkb_report_frames(uint64_t *presents, double *t_last)
{
    int found = 0;
    pthread_mutex_lock(&rlock);
    for (int i = 0; i < nprocs; i++) {
        const rp_proc *p = &procs[i];
        const char *s = p->alive ? strstr(p->frames, "presents=") : NULL;
        if (!s) continue;
        uint64_t n = strtoull(s + 9, NULL, 10);
        if (found && n <= *presents) continue;
        s = strstr(p->frames, "t_last=");
        *presents = n;
        *t_last = s ? atof(s + 7) : 0;
        found = 1;
    }
    pthread_mutex_unlock(&rlock);
    return found;
}

/* <session folder>/vkbridge-gpu-mem.txt, rewritten (temporary file + rename) at each sample: one line per live process,
 * "pid=<pid> comm=<comm> gpu_mb=<MB>" (its allocations through the bridge now). The guest's Steam UI memory helper reads it to
 * say what a trim did to the web helper's GPU process (Steam UI memory: 459-585 MB on a player's phone, invisible to the helper). The
 * report thread writes it, nothing on the frame path. */
static void gpu_mem_state_write(const int *pids, char (*comms)[32], const int64_t *mem, int n)
{
    char dir[600];
    if (!vkb_report_dir(dir, sizeof(dir)) || !dir[0]) return;
    char buf[RP_PROCS * 72 + 1];
    int len = 0;
    for (int i = 0; i < n && len < (int)sizeof(buf) - 72; i++)
        len += snprintf(buf + len, sizeof(buf) - (size_t)len, "pid=%d comm=%s gpu_mb=%lld\n", pids[i], comms[i],
                        (long long)((mem[i] > 0 ? mem[i] : 0) >> 20));
    char path[700], tmp[720];
    snprintf(path, sizeof(path), "%s/vkbridge-gpu-mem.txt", dir);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    int ok = write(fd, buf, (size_t)len) == len;
    close(fd);
    if (ok) rename(tmp, path);
    else unlink(tmp);
}

/* ------------------------------------------------------------------ what limits the frames */

/* VKBRIDGE_GPU_BUSY (server-wide; default off): the GPU's busy % from the kbase hardware counters (server_hwcnt.c, front end only, a
 * sample a second) and each presenting process's hottest thread from /proc/<pid>/task (VKBRIDGE_PROC_DIR in host tests), classified
 * every sample tick into GPU / CPU / both / waiting (server_limit.c) and summed per process for the report. */
static int lim_mode_now(void) { return lm_parse_mode(vkb_srv_env_global("VKBRIDGE_GPU_BUSY")); }

static struct {
    int pid;
    lm_thr *thr;
} lim_trk[RP_PROCS];
static lm_gpu_snap lim_prev;
static int lim_have_prev;
static double lim_t_prev;

/* The GPU's window since the previous tick, from the counter thread's totals (invalid: no counters, or no sample since). */
static lm_gpu_win limit_gpu(int mode)
{
    lm_gpu_win w = {0, 0, 0};
    if (!(mode & LM_MODE_GPU)) return w;
    vkb_hwcnt_start_light(); /* once; it says why when this device has no counters */
    lm_gpu_snap cur;
    if (!lm_gpu_snapshot(&cur, mono_s())) return w;
    if (lim_have_prev) w = lm_gpu_delta(&lim_prev, &cur);
    lim_prev = cur;
    lim_have_prev = 1;
    return w;
}

/* <dir>/vkbridge-gpubusy.txt for the app's clock log: one fixed-width line, rewritten in place ("busy=100.0 mhz= 1100\n"). */
static void limit_file(const lm_gpu_win *w)
{
    char path[700], b[40];
    snprintf(path, sizeof(path), "%s/vkbridge-gpubusy.txt", rdir);
    int n = snprintf(b, sizeof(b), "busy=%5.1f mhz=%5.0f\n", w->busy, w->mhz > 99999 ? 99999 : w->mhz);
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return;
    if (n > 0 && pwrite(fd, b, (size_t)n, 0) < 0) {}
    close(fd);
}

/* Each process that presented within the last 10 s: its hottest game thread now, the GPU's window, the class, into its totals. */
static void limit_procs(int mode, const lm_gpu_win *gw)
{
    double now = mono_s();
    double dt = lim_t_prev > 0 ? now - lim_t_prev : 0;
    lim_t_prev = now;
    if (dt > 5.0) dt = 5.0;
    int pids[RP_PROCS], n = 0;
    if (mode) {
        pthread_mutex_lock(&rlock);
        double ns = now_s();
        for (int i = 0; i < nprocs; i++)
            if (procs[i].alive && procs[i].last_frame_s > 0 && ns - procs[i].last_frame_s <= 10.0) pids[n++] = procs[i].pid;
        pthread_mutex_unlock(&rlock);
    }
    for (int i = 0; i < RP_PROCS; i++) { /* a process that stopped presenting starts again from a new baseline */
        int keep = 0;
        for (int k = 0; k < n; k++)
            if (pids[k] == lim_trk[i].pid) keep = 1;
        if (!keep && lim_trk[i].pid) {
            free(lim_trk[i].thr);
            lim_trk[i].thr = NULL;
            lim_trk[i].pid = 0;
        }
    }
    const char *root = vkb_srv_env_global("VKBRIDGE_PROC_DIR");
    if (!root || !*root) root = "/proc";
    long tck = sysconf(_SC_CLK_TCK);
    for (int k = 0; k < n; k++) {
        double hot = -1, bg = -1;
        const char *name = "";
        if (mode & LM_MODE_CPU) {
            int slot = -1;
            for (int i = 0; i < RP_PROCS; i++)
                if (lim_trk[i].pid == pids[k]) slot = i;
            for (int i = 0; slot < 0 && i < RP_PROCS; i++)
                if (!lim_trk[i].pid && (lim_trk[i].thr = calloc(1, sizeof(lm_thr)))) {
                    lim_trk[i].pid = pids[k];
                    slot = i;
                }
            if (slot >= 0) {
                lm_thr *t = lim_trk[slot].thr;
                lm_thr_scan(t, root, pids[k], now, tck);
                if (t->ok && t->hot >= 0) {
                    hot = t->hot;
                    bg = t->bg;
                    name = t->hot_name;
                }
            }
        }
        double busy = gw->valid ? gw->busy : -1;
        int cls = lm_classify(busy, hot, bg);
        if (cls < 0 || dt <= 0) continue;
        pthread_mutex_lock(&rlock);
        rp_proc *p = proc_find(pids[k], 0);
        if (p) {
            lm_stats_add(&p->lim, dt, cls, busy, gw->valid ? gw->mhz : 0, hot, name);
            dirty = 1;
        }
        pthread_mutex_unlock(&rlock);
    }
}

static void sample(void)
{
    int lmode = lim_mode_now();
    lm_gpu_win gw = limit_gpu(lmode);
    if (gw.valid) limit_file(&gw);
    long avail = meminfo_kb("MemAvailable");
    long rss = self_rss_kb();
    unsigned top = 0, cap = 0, pcur[RP_POL], phw[RP_POL];
    int pid_of[RP_POL], np = 0;
    cpu_sample(&top, &cap, pid_of, pcur, phw, &np);
    long gpu = gpu_mhz();
    if (gpu <= 0 && gw.valid && gw.mhz > 0) { /* sysfs refuses (retail MediaTek): the counters' cycles per second */
        gpu = (long)(gw.mhz + 0.5);
        if (gpu_src[0] == '-') snprintf(gpu_src, sizeof(gpu_src), "the GPU counters, average clock");
    }
    int saver = -1;
    int th = thermal_status_saver(&saver);
    /* each live process's memory first, outside our lock (the accounting has its own) */
    int pids[RP_PROCS], n = 0;
    int64_t mem[RP_PROCS];
    char comms[RP_PROCS][32];
    pthread_mutex_lock(&rlock);
    for (int i = 0; i < nprocs; i++)
        if (procs[i].alive) {
            snprintf(comms[n], sizeof(comms[n]), "%s", procs[i].comm[0] ? procs[i].comm : "?");
            pids[n++] = procs[i].pid;
        }
    pthread_mutex_unlock(&rlock);
    for (int i = 0; i < n; i++) {
        int64_t tot, im, bc, src;
        vkb_memstat_query(pids[i], &mem[i], &tot, &im, &bc, &src);
    }
    gpu_mem_state_write(pids, comms, mem, n);
    vkb_clientwatch_sample(pids, comms, mem, n); /* non-game clients holding much GPU memory: named (server_clientwatch.c) */
    pthread_mutex_lock(&rlock);
    bb_avail_kb = avail;
    bb_rss_kb = rss;
    if (avail >= 0 && (avail_min_kb < 0 || avail < avail_min_kb)) avail_min_kb = avail;
    if (rss > rss_peak_kb) rss_peak_kb = rss;
    if (cap && (!cpu_cap_min || cap < cpu_cap_min)) cpu_cap_min = cap;
    int slot[RP_POL];
    for (int k = 0; k < np; k++) {
        slot[k] = pol_slot(pid_of[k]);
        if (slot[k] < 0 || !pcur[k]) continue;
        int s = slot[k];
        if (pcur[k] > pol_seen_max[s]) pol_seen_max[s] = pcur[k];
        if (!pol_seen_min[s] || pcur[k] < pol_seen_min[s]) pol_seen_min[s] = pcur[k];
        if (phw[k]) pol_hw[s] = phw[k];
    }
    if (gpu > 0 && (!gpu_min_all || (unsigned)gpu < gpu_min_all)) gpu_min_all = (unsigned)gpu;
    if (gpu > 0 && (unsigned)gpu > gpu_max_all) gpu_max_all = (unsigned)gpu;
    if (th > thermal_max_all) thermal_max_all = th;
    for (int i = 0; i < nprocs; i++) {
        rp_proc *p = &procs[i];
        if (!p->alive) continue;
        for (int k = 0; k < n; k++)
            if (pids[k] == p->pid && mem[k] > p->gpu_mem_peak) p->gpu_mem_peak = mem[k];
        if (avail >= 0 && (p->avail_min_kb < 0 || avail < p->avail_min_kb)) p->avail_min_kb = avail;
        if (!p->samples || top < p->cpu_top_min) p->cpu_top_min = top;
        if (top > p->cpu_top_max) p->cpu_top_max = top;
        if (cap && (!p->cpu_cap_min || cap < p->cpu_cap_min)) p->cpu_cap_min = cap;
        for (int k = 0; k < np; k++) {
            int s = slot[k];
            if (s < 0 || !pcur[k] || p->pol_samples[s] == UINT16_MAX) continue;
            p->pol_samples[s]++;
            for (int j = 0; j < RP_FQ; j++)
                if (!p->fq_n[s][j] || p->fq_mhz[s][j] == pcur[k]) {
                    p->fq_mhz[s][j] = (uint16_t)pcur[k];
                    p->fq_n[s][j]++;
                    break;
                } /* past RP_FQ distinct clocks a sample still counts in pol_samples: the shares stay true */
        }
        if (gpu > 0 && (!p->gpu_min || (unsigned)gpu < p->gpu_min)) p->gpu_min = (unsigned)gpu;
        if (gpu > 0 && (unsigned)gpu > p->gpu_max) p->gpu_max = (unsigned)gpu;
        if (!p->samples || th > p->thermal_max) p->thermal_max = th;
        if (saver > 0) p->saver_samples++;
        p->samples++;
        DIRTY_SET();
    }
    pthread_mutex_unlock(&rlock);
    limit_procs(lmode, &gw);
}

/* ------------------------------------------------------------------ writing */

static void js(FILE *f, const char *s)
{
    fputc('"', f);
    for (; s && *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') fprintf(f, "\\%c", ch);
        else if (ch < 0x20) fprintf(f, "\\u%04x", ch);
        else fputc(ch, f);
    }
    fputc('"', f);
}

static void md_text(FILE *f, const char *s)
{
    for (; s && *s; s++) fputc(*s == '|' ? '/' : *s == '\n' ? ' ' : *s, f);
}

static const char *prop(const char *name, char *buf)
{
    buf[0] = 0;
#ifdef __ANDROID__
    __system_property_get(name, buf);
#else
    /* a desktop (host tests): the distribution in place of the Android release */
    FILE *f = !strcmp(name, "ro.build.version.release") ? fopen("/etc/os-release", "re") : NULL;
    char line[200];
    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, "PRETTY_NAME=", 12)) {
            snprintf(buf, 92, "%.80s", line + 12);
            buf[strcspn(buf, "\"\n")] = 0;
            if (buf[0] == '"') memmove(buf, buf + 1, strlen(buf));
            buf[strcspn(buf, "\"")] = 0;
        }
    if (f) fclose(f);
#endif
    return buf;
}

static const char *proc_name(const rp_proc *p, char *buf, size_t cap)
{
    /* A process named like an argument is shown by its Vulkan application name (a player's Prince of Persia: POP3.exe
     * ran as '-007', its first argument, and the report named the game '-007'). */
    const char *n = p->comm[0] == '-' && p->app[0] ? p->app : p->comm[0] ? p->comm : "?";
    snprintf(buf, cap, "%s%s%s%s", n, p->key[0] ? " (" : "", p->key, p->key[0] ? ")" : "");
    return buf;
}

static const char *engine_text(const rp_proc *p, char *buf, size_t cap)
{
    if (!p->engine[0]) snprintf(buf, cap, "-");
    else
        snprintf(buf, cap, "%s %u.%u.%u", p->engine, VK_API_VERSION_MAJOR(p->engine_version), VK_API_VERSION_MINOR(p->engine_version),
                 VK_API_VERSION_PATCH(p->engine_version));
    return buf;
}

typedef struct issues {
    FILE *f;
    int n;
    int json;
    int notes; /* 0: list the problems, 1: list the informational notes (not counted as problems) */
} issues;

static void emit_line(issues *is, const char *fmt, va_list ap) __attribute__((format(printf, 2, 0)));
static void emit_line(issues *is, const char *fmt, va_list ap)
{
    char line[900];
    vsnprintf(line, sizeof(line), fmt, ap);
    is->n++;
    if (!is->f) return;
    if (is->json) {
        fprintf(is->f, "%s\n    ", is->n > 1 ? "," : "");
        js(is->f, line);
    } else {
        fprintf(is->f, "%d. ", is->n);
        md_text(is->f, line);
        fputc('\n', is->f);
    }
}

static void issue(issues *is, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void issue(issues *is, const char *fmt, ...)
{
    if (is->notes) return;
    va_list ap;
    va_start(ap, fmt);
    emit_line(is, fmt, ap);
    va_end(ap);
}

/* A line that is not a problem (shown under Notes, not counted in the summary). */
static void note(issues *is, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note(issues *is, const char *fmt, ...)
{
    if (!is->notes) return;
    va_list ap;
    va_start(ap, fmt);
    emit_line(is, fmt, ap);
    va_end(ap);
}

static void probe_issue(void *arg, const char *line) { issue(arg, "%s", line); }

static const rp_proc *by_pid(int pid)
{
    for (int i = 0; i < nprocs; i++)
        if (procs[i].pid == pid) return &procs[i];
    return NULL;
}

/* Test switches left on, which change what the session does (and costs): SPIR-V evidence mode
 * (<cache dir>/dump-spirv exists: every driver module saved there - 249 MB once on a tablet that
 * nobody remembered setting it on) and the <cache dir>/env overrides. Each a line into cb. */
static double dump_scan_s = -1e9;
static long long dump_bytes;
static long dump_files;

static void test_switches(void (*cb)(void *arg, const char *line), void *arg)
{
    const char *dir = vkb_pcache_dir();
    char line[1700], path[700];
    if (dir) {
        snprintf(path, sizeof(path), "%s/dump-spirv", dir);
        if (access(path, F_OK) == 0) {
            /* thousands of files: not every 5 s, and only when the folder changed (a file made or removed there changes its mtime) */
            static struct timespec dump_mt;
            struct stat dst;
            int changed = stat(path, &dst) != 0 || dst.st_mtim.tv_sec != dump_mt.tv_sec || dst.st_mtim.tv_nsec != dump_mt.tv_nsec;
            if (changed && now_s() - dump_scan_s > 60) {
                dump_scan_s = now_s();
                dump_mt = dst.st_mtim;
                dump_bytes = 0;
                dump_files = 0;
                DIR *d = opendir(path);
                struct dirent *e;
                while (d && (e = readdir(d)) && dump_files < 200000) {
                    struct stat st;
                    if (e->d_name[0] == '.' || fstatat(dirfd(d), e->d_name, &st, 0) != 0) continue;
                    dump_bytes += st.st_size;
                    dump_files++;
                }
                if (d) closedir(d);
            }
            snprintf(line, sizeof(line),
                     "test switch on: SPIR-V evidence mode (%s exists: every shader module the driver gets is saved there; %ld files, %lld MB) - delete the directory unless collecting evidence",
                     path, dump_files, dump_bytes >> 20);
            cb(arg, line);
        }
    }
    char env[1500];
    if (*vkb_srv_env_list_from(env, sizeof(env), 0)) { /* the app's own passthrough lines are its settings, not a test switch */
        snprintf(line, sizeof(line), "test switch on: overrides from %s/env in effect: %s", dir ? dir : "<cache dir>", env);
        cb(arg, line);
    }
}

static void md_switch(void *arg, const char *line)
{
    fprintf(arg, "> **Warning, %s**\n\n", line);
}

/* VKBRIDGE_REPORT_STALL_S: how long without a frame counts as presents stopped (30 s; 0: never). */
static double stall_s(void)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_REPORT_STALL_S"); /* the server's, not the reporting thread's game preset */
    return v && *v ? atof(v) : 30.0;
}

/* VKBRIDGE_REPORT_QUICK_EXIT_S: a game that exits within this long of creating its device is named (60 s; 0: never) */
static double quick_exit_s(void)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_REPORT_QUICK_EXIT_S");
    return v && *v ? atof(v) : 60.0;
}

/* A program of Steam's or the Wine / Proton session around a game, not the game: its exit says nothing
 * (prefix of the process name, any case). */
static int helper_process(const char *comm)
{
    static const char *const names[] = {"steam", "explorer", "gamescope", "xwayland", "wineserver", "wineboot", "services", "svchost",
                                        "winedevice", "plugplay", "rpcss", "conhost", "mangoapp", "vulkaninfo", "vulkandriver", "gldriverquery",
                                        "fossilize", "pressure-vessel", "srt-", "reaper", "droiddeck", "vkcube", "crashhandler", "start.exe"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strncasecmp(comm, names[i], strlen(names[i]))) return 1;
    return 0;
}

/* The presents the client's frames line counts (0: no line). */
static unsigned long long frames_counted(const rp_proc *p)
{
    const char *s = strstr(p->frames, "presents=");
    return s ? strtoull(s + 9, NULL, 10) : 0;
}

/* The process of the same game (the same Steam id) that drew the most frames, or NULL: a launcher that makes a device and exits
 * before its game (a player's Prince of Persia: PrinceOfPersia.exe 0 frames, POP3.exe 600-4455) did nothing wrong. */
static const rp_proc *same_game_drew(const rp_proc *p)
{
    const rp_proc *best = NULL;
    if (!p->key[0]) return NULL;
    for (int i = 0; i < nprocs; i++) {
        const rp_proc *o = &procs[i];
        if (o == p || strcmp(o->key, p->key)) continue;
        unsigned long long n = frames_counted(o);
        if (n && (!best || n > frames_counted(best))) best = o;
    }
    return best;
}

/* VKBRIDGE_REPORT_STUCK_S: how long a request may run before the report names it (10 s; 0: never). */
static double stuck_s(void)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_REPORT_STUCK_S");
    return v && *v ? atof(v) : 10.0;
}

/* A wait for the GPU (work submitted earlier not finished), not a call the driver sits in. */
static int waits_for_gpu(const char *call)
{
    return call && (!strncmp(call, "vkWait", 6) || !strncmp(call, "vkAcquireNextImage", 18) || !strcmp(call, "vkQueueWaitIdle") ||
                    !strcmp(call, "vkDeviceWaitIdle"));
}

/* The process's request that has run at least VKBRIDGE_REPORT_STUCK_S and not returned: its seconds
 * (0: none) and name. Read when the report is written, so it says what runs now. */
static double running_stuck(const rp_proc *p, const char **call, char *where, size_t cap)
{
    *call = NULL;
    if (where && cap) where[0] = 0;
    double lim = stuck_s();
    if (!p->alive || lim <= 0) return 0;
    double s = vkb_srv_running_longest(p->pid, call, where, cap);
    return s >= lim ? s : 0;
}

/* Everything that should be looked at, one line each (the report's head). */
/* Wine lock waits that timed out (err:sync:RtlpWaitForCriticalSection ... wait timed out in thread T, blocked by B): a player log
 * (Tomb Raider: Legend) froze 5.03 s four times with the game's main thread 0140 waiting on xinput1_3's xinput_cs, blocked by 0000
 * (no thread held it: a wake-up that never came), the bridge idle (its hitch lines rt_n=1, every counter 0), and the report said
 * nothing of it. Wine writes these lines into the session log (session.log beside this report) or, with the detailed game logs,
 * into games/<stamp>-<id>-<app>/steam-<id>.log: both are read as they grow (new bytes at each rewrite), and each timeout is counted
 * by game, lock and thread, with the FEX TSO settings and the Proton (and its esync pack) of that game's launch header
 * (droiddeck-game-env's 'launch header:' and droiddeck-esync's line after it). One Summary item each. */
#define CS_FILES 24
#define CS_KEYS 32
#define CS_GAMES 32
#define CS_READ (4u << 20)

typedef struct cs_game {
    char app[24], exe[64], proton[160], fex[160], pack[200];
    unsigned vdec; /* winegstreamer transforms that could not be made (a video decoder this Proton lacks) */
} cs_game;

typedef struct cs_key {
    char app[24], lock[160], thread[12], blocker[12];
    unsigned n;
} cs_key;

static struct {
    pthread_mutex_t lock;
    struct {
        char path[1400];
        ino_t ino;
        off_t off;
        char app[24]; /* a game log's own app (its folder's suffix); "" for session.log (its last header's) */
    } files[CS_FILES];
    int nfiles;
    cs_game games[CS_GAMES];
    int ngames;
    char cur[24]; /* session.log: the app of the last launch header */
    cs_key keys[CS_KEYS];
    int nkeys;
} cs = {PTHREAD_MUTEX_INITIALIZER};

static cs_game *cs_game_of(const char *app, int make)
{
    for (int i = 0; i < cs.ngames; i++)
        if (!strcmp(cs.games[i].app, app)) return &cs.games[i];
    if (!make) return NULL;
    cs_game *g = &cs.games[cs.ngames < CS_GAMES ? cs.ngames++ : CS_GAMES - 1];
    memset(g, 0, sizeof(*g));
    snprintf(g->app, sizeof(g->app), "%s", app);
    return g;
}

/* "<name>=<value>" out of the launch header's 'in force:' part, or "?" */
static void cs_env(const char *in_force, const char *name, char *out, size_t n)
{
    snprintf(out, n, "?");
    if (!in_force) return;
    size_t len = strlen(name);
    for (const char *s = in_force; (s = strstr(s, name)); s += len)
        if ((s == in_force || s[-1] == ' ') && s[len] == '=') {
            size_t v = strcspn(s + len + 1, " |\n");
            snprintf(out, n, "%.*s", (int)(v < 16 ? v : 16), s + len + 1);
            return;
        }
}

static void cs_field(const char *line, const char *key, char *out, size_t n)
{
    out[0] = 0;
    const char *s = strstr(line, key);
    if (!s) return;
    s += strlen(key);
    size_t v = strcspn(s, "|\n");
    while (v && s[v - 1] == ' ') v--;
    snprintf(out, n, "%.*s", (int)v, s);
}

static void cs_line(const char *line, const char *file_app)
{
    const char *h = strstr(line, "droiddeck-game-env: launch header: app ");
    if (h) {
        char app[24];
        cs_field(h, "launch header: app ", app, sizeof(app));
        cs_game *g = cs_game_of(app, 1);
        cs_field(h, "| Proton ", g->proton, sizeof(g->proton));
        cs_field(h, "| exe ", g->exe, sizeof(g->exe));
        const char *force = strstr(h, "| in force: ");
        char t[4][20];
        cs_env(force, "FEX_TSOENABLED", t[0], sizeof(t[0]));
        cs_env(force, "FEX_VECTORTSOENABLED", t[1], sizeof(t[1]));
        cs_env(force, "FEX_MEMCPYSETTSOENABLED", t[2], sizeof(t[2]));
        cs_env(force, "FEX_HALFBARRIERTSOENABLED", t[3], sizeof(t[3]));
        snprintf(g->fex, sizeof(g->fex), "FEX TSO main %s, vector %s, memcpy %s, half-barrier %s", t[0], t[1], t[2], t[3]);
        g->pack[0] = 0;
        snprintf(cs.cur, sizeof(cs.cur), "%s", app);
        return;
    }
    const char *e = strstr(line, "droiddeck-esync: ");
    if (e && !file_app[0] && cs.cur[0]) {
        cs_game *g = cs_game_of(cs.cur, 0);
        const char *pk = strstr(e, ": pack ");
        if (g && pk) {
            size_t v = strcspn(pk + 7, " ;\n");
            snprintf(g->pack, sizeof(g->pack), "esync pack %.*s", (int)(v < 180 ? v : 180), pk + 7);
        } else if (g && strstr(e, "esync built in")) {
            snprintf(g->pack, sizeof(g->pack), "esync built into that Proton");
        }
        return;
    }
    if (strstr(line, "wg_transform_create: Failed to create winegstreamer transform")) {
        /* a player log (XRing O3, Mystery Lover on Proton Experimental (ARM64), which ships no libavcodec): every run there
         * logged it and its videos played black; none on DroidDeck-Proton */
        const char *vapp = file_app[0] ? file_app : cs.cur;
        cs_game *g = vapp[0] ? cs_game_of(vapp, 1) : NULL;
        if (g) g->vdec++;
        return;
    }
    const char *w = strstr(line, ":err:sync:RtlpWaitForCriticalSection section ");
    if (!w || !strstr(w, "wait timed out in thread ")) return;
    const char *app = file_app[0] ? file_app : cs.cur;
    char lock[160] = "?", thread[12] = "?", blocker[12] = "?";
    const char *q = strchr(w, '"'), *q2 = q ? strstr(q + 1, "\" wait timed out") : NULL;
    if (q && q2) {
        size_t o = 0;
        const char *s = q + 1, *d = strstr(s, "dlls\\\\");
        if (d && d < q2) s = d + 6; /* "..\\src-wine\\dlls\\" left out */
        for (; s < q2 && o + 1 < sizeof(lock); s++) {
            if (s[0] == '\\' && s[1] == '\\') s++; /* Wine doubles them */
            lock[o++] = *s;
        }
        lock[o] = 0;
    }
    const char *th = strstr(w, "wait timed out in thread ");
    if (th) sscanf(th + 25, "%11[0-9a-fA-F]", thread);
    const char *bl = strstr(w, ", blocked by ");
    if (bl) sscanf(bl + 13, "%11[0-9a-fA-F]", blocker);
    for (int i = 0; i < cs.nkeys; i++) {
        cs_key *k = &cs.keys[i];
        if (!strcmp(k->app, app) && !strcmp(k->lock, lock) && !strcmp(k->thread, thread)) {
            k->n++;
            if (strcmp(blocker, "0000")) snprintf(k->blocker, sizeof(k->blocker), "%s", blocker);
            return;
        }
    }
    if (cs.nkeys >= CS_KEYS) return;
    cs_key *k = &cs.keys[cs.nkeys++];
    snprintf(k->app, sizeof(k->app), "%s", app);
    snprintf(k->lock, sizeof(k->lock), "%s", lock);
    snprintf(k->thread, sizeof(k->thread), "%s", thread);
    snprintf(k->blocker, sizeof(k->blocker), "%s", blocker);
    k->n = 1;
}

/* What a file added since the last look (from its start at the first look; a file that was replaced, from its start again). */
static void cs_read(int i)
{
    struct stat st;
    if (stat(cs.files[i].path, &st) != 0) return;
    if (st.st_ino != cs.files[i].ino || st.st_size < cs.files[i].off) cs.files[i].ino = st.st_ino, cs.files[i].off = 0;
    if (st.st_size <= cs.files[i].off) return;
    size_t want = (size_t)(st.st_size - cs.files[i].off);
    if (want > CS_READ) { /* far behind (a huge log): its newest part */
        cs.files[i].off = st.st_size - CS_READ;
        want = CS_READ;
    }
    int fd = open(cs.files[i].path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char *buf = malloc(want + 1);
    ssize_t got = buf ? pread(fd, buf, want, cs.files[i].off) : -1;
    close(fd);
    if (got <= 0) {
        free(buf);
        return;
    }
    buf[got] = 0;
    char *end = strrchr(buf, '\n'); /* whole lines only: the rest at the next look */
    if (!end) {
        free(buf);
        return;
    }
    *end = 0;
    cs.files[i].off += (end - buf) + 1;
    for (char *s = buf, *nl; s && *s; s = nl ? nl + 1 : NULL) {
        nl = strchr(s, '\n');
        if (nl) *nl = 0;
        if (strstr(s, "RtlpWaitForCriticalSection") || strstr(s, "droiddeck-game-env: launch header") || strstr(s, "droiddeck-esync: ") ||
            strstr(s, "wg_transform_create: "))
            cs_line(s, cs.files[i].app);
    }
    free(buf);
}

static void cs_track(const char *path, const char *app)
{
    for (int i = 0; i < cs.nfiles; i++)
        if (!strcmp(cs.files[i].path, path)) return;
    if (cs.nfiles >= CS_FILES) return;
    snprintf(cs.files[cs.nfiles].path, sizeof(cs.files[0].path), "%s", path);
    snprintf(cs.files[cs.nfiles].app, sizeof(cs.files[0].app), "%s", app);
    cs.files[cs.nfiles].off = 0;
    cs.files[cs.nfiles].ino = 0;
    cs.nfiles++;
}

/* From the report thread every 5 s (not under rlock): 1 when a count changed (the report is written again). */
static int cs_scan(void)
{
    char dir[sizeof(rdir)];
    pthread_mutex_lock(&rlock);
    snprintf(dir, sizeof(dir), "%s", rdir);
    pthread_mutex_unlock(&rlock);
    if (!dir[0]) return 0;
    pthread_mutex_lock(&cs.lock);
    unsigned before = 0;
    for (int i = 0; i < cs.nkeys; i++) before += cs.keys[i].n;
    for (int i = 0; i < cs.ngames; i++) before += cs.games[i].vdec;
    char p[800];
    snprintf(p, sizeof(p), "%s/session.log", dir);
    cs_track(p, "");
    snprintf(p, sizeof(p), "%s/games", dir);
    DIR *d = opendir(p);
    for (struct dirent *e; d && (e = readdir(d));) {
        const char *dash = strrchr(e->d_name, '-');
        if (e->d_name[0] == '.' || !dash || !dash[1] || strspn(dash + 1, "0123456789") != strlen(dash + 1)) continue;
        char gd[1100];
        snprintf(gd, sizeof(gd), "%s/%s", p, e->d_name);
        DIR *g = opendir(gd);
        for (struct dirent *f; g && (f = readdir(g));)
            if (!strncmp(f->d_name, "steam-", 6) && strstr(f->d_name, ".log")) {
                char fp[1400];
                snprintf(fp, sizeof(fp), "%s/%s", gd, f->d_name);
                cs_track(fp, dash + 1);
            }
        if (g) closedir(g);
    }
    if (d) closedir(d);
    for (int i = 0; i < cs.nfiles; i++)
        if (!cs.files[i].app[0]) cs_read(i); /* session.log first: the launch headers the game logs' lines are named by */
    for (int i = 0; i < cs.nfiles; i++)
        if (cs.files[i].app[0]) cs_read(i);
    unsigned after = 0;
    for (int i = 0; i < cs.nkeys; i++) after += cs.keys[i].n;
    for (int i = 0; i < cs.ngames; i++) after += cs.games[i].vdec;
    pthread_mutex_unlock(&cs.lock);
    return after != before;
}

static void cs_issues(issues *is)
{
    pthread_mutex_lock(&cs.lock);
    for (int i = 0; i < cs.nkeys; i++) {
        const cs_key *k = &cs.keys[i];
        const cs_game *g = k->app[0] ? cs_game_of(k->app, 0) : NULL;
        char who[120];
        if (!k->app[0]) snprintf(who, sizeof(who), "a Wine process");
        else if (g && g->exe[0]) snprintf(who, sizeof(who), "app %s (%s)", k->app, g->exe);
        else snprintf(who, sizeof(who), "app %s", k->app);
        issue(is, "%s: a Wine lock wait timed out %u time%s (\"%s\") in thread %s, blocked by %s%s; each one stalls that thread "
              "outside the bridge; %s; %s%s%s%s",
              who, k->n, k->n == 1 ? "" : "s", k->lock, k->thread, k->blocker,
              !strcmp(k->blocker, "0000") ? " (no thread held it: a wake-up that never came)" : "",
              g && g->fex[0] ? g->fex : "FEX TSO not in a launch header", g && g->proton[0] ? "Proton " : "no launch header for it",
              g && g->proton[0] ? g->proton : "", g && g->pack[0] ? ", " : "", g && g->pack[0] ? g->pack : "");
    }
    for (int i = 0; i < cs.ngames; i++) {
        const cs_game *g = &cs.games[i];
        if (!g->vdec) continue;
        issue(is, "app %s%s%s%s: a video decoder could not be made %u time%s (winegstreamer transform failed); its videos may show "
              "black or be skipped; %s%s",
              g->app, g->exe[0] ? " (" : "", g->exe, g->exe[0] ? ")" : "", g->vdec, g->vdec == 1 ? "" : "s",
              g->proton[0] ? "Proton " : "no launch header for it", g->proton);
    }
    pthread_mutex_unlock(&cs.lock);
}

static int list_issues(FILE *f, int json, int notes)
{
    issues is = {f, 0, json, notes};
    test_switches(probe_issue, &is);
    {
        char tcl[512];
        if (vkb_texcompress_summary(tcl, sizeof tcl)) note(&is, "%s", tcl);
    }
    vkb_probe_issues(probe_issue, &is);
    char nm[120];
    for (int lv = VKB_LOG_ERROR; lv <= VKB_LOG_WARN; lv++)
        for (int i = 0; i < nclasses; i++) {
            const rp_class *c = &classes[i];
            if (c->level != lv) continue;
            if (!strncmp(c->first, "probe: ", 7)) continue; /* the probe's own lines are listed above */
            const rp_proc *p = by_pid(c->pid);
            issue(&is, "%s %s: %s (x%u, first at %.1f s)", lv == VKB_LOG_ERROR ? "error" : "warning",
                  c->pid ? (p ? proc_name(p, nm, sizeof(nm)) : "process") : "server", c->first, c->count, c->first_s);
        }
    for (int i = 0; i < nprocs; i++) {
        const rp_proc *p = &procs[i];
        proc_name(p, nm, sizeof(nm));
        if (p->lost) issue(&is, "%s: device lost %u time(s), first in %s", nm, p->lost, p->lost_first);
        if (p->lost_cause[0]) issue(&is, "%s: %s", nm, p->lost_cause);
        if (p->long_waits) issue(&is, "%s: %u GPU wait(s) longer than 2 s (longest %.1f s)", nm, p->long_waits, p->long_wait_max_ms / 1000.0);
        const char *call;
        char where[800];
        double stuck = running_stuck(p, &call, where, sizeof(where));
        if (stuck > 0 && where[0])
            issue(&is, waits_for_gpu(call) ? "%s: %s has waited %.0f s for the GPU and not returned (still waiting; %s)"
                                           : "%s: %s has run %.0f s in the GPU driver and not returned (still running; %s)",
                  nm, call, stuck, where);
        else if (stuck > 0)
            issue(&is, waits_for_gpu(call) ? "%s: %s has waited %.0f s for the GPU and not returned (still waiting)"
                                           : "%s: %s has run %.0f s in the GPU driver and not returned (still running)",
                  nm, call, stuck);
        if (p->compile_fail) {
            char why[240];
            int w = 0;
            static const char *const fn[4] = {"out of host memory", "out of device memory", "initialization failed (the driver's compiler refused it)",
                                              "compile required (cache-only create)"};
            for (int k = 0; k < 5 && w < (int)sizeof(why); k++)
                if (p->fail_by[k])
                    w += k < 4 ? snprintf(why + w, sizeof(why) - (size_t)w, "%s%llu %s", w ? ", " : "", (unsigned long long)p->fail_by[k], fn[k])
                               : snprintf(why + w, sizeof(why) - (size_t)w, "%s%llu other (VkResult %d)", w ? ", " : "", (unsigned long long)p->fail_by[k],
                                          p->fail_other_r);
            issue(&is, "%s: %llu pipeline(s) failed to build: %s", nm, (unsigned long long)p->compile_fail, w ? why : "result not recorded");
            if (p->fkey_again) {
                uint32_t top = 0;
                for (uint32_t i = 1; i < p->nfkeys; i++)
                    if (p->fkey[i].n > p->fkey[top].n) top = i;
                issue(&is, "%s: %llu of those were a pipeline that had failed before, asked for again (%u different failed pipeline(s)%s; "
                           "the most: %u times)", nm, (unsigned long long)p->fkey_again, p->nfkeys, p->fkey_untracked ? " or more" : "",
                      p->fkey[top].n);
            }
        }
        /* The HUD (mangoapp) draws its own swapchain, capped by the Performance setting (VKBRIDGE_HUD_FPS=12): its frame
         * rate says nothing about the game's (a player log: 'mangoapp: low frame rate, median 11.9 fps', the game at 58.6). */
        if (p->fps_p50 > 0 && p->fps_p50 < 20 && !strncasecmp(p->comm, "mangoapp", 8))
            note(&is, "%s: the performance overlay draws at %.1f fps (its own cap; not the game's frame rate)", nm, p->fps_p50);
        else if (p->fps_p50 > 0 && p->fps_p50 < 20) issue(&is, "%s: low frame rate, median %.1f fps", nm, p->fps_p50);
        /* No frame while another process presented after it: the Steam UI or the Wine desktop behind
         * a game (normal), or a game that hung while Steam keeps presenting behind it. Kept as a
         * note, not dropped, so the second case can still be read from the report. */
        const char *front = "; another program was in front (normal)";
        if (p->devices && p->first_frame_s < 0 && p->t_device > 0 && !presents_elsewhere(p) &&
            (p->alive ? now_s() : p->t_gone) - p->t_device > 60) {
            double d = (p->alive ? now_s() : p->t_gone) - p->t_device;
            if (other_presented_after(p, p->t_device)) note(&is, "%s: a device for %.0f s and no frame presented%s", nm, d, front);
            else issue(&is, "%s: a device for %.0f s and no frame presented", nm, d);
        }
        /* Frames that stopped while the game ran on (a hang the player sees as a frozen picture),
         * or a while before it exited (a game quits within seconds of its last frame). */
        double end = p->alive ? now_s() : p->t_gone, stall = stall_s();
        double frozen = p->last_frame_s > 0 ? frozen_within(p->last_frame_s, end) : 0;
        if (p->last_frame_s > 0 && stall > 0 && end - p->last_frame_s > stall && !presents_elsewhere(p) && frozen > 0 &&
            end - p->last_frame_s - frozen <= stall) {
            note(&is, "%s: no frame for %.0f s%s, %.0f s of it with the whole session frozen (the app suspends it while it is in "
                 "the background); not counted as presents stopped", nm, end - p->last_frame_s, p->alive ? "" : " before it exited", frozen);
        } else if (p->last_frame_s > 0 && stall > 0 && end - p->last_frame_s > stall && !presents_elsewhere(p)) {
            int behind = other_presented_after(p, p->last_frame_s + stall);
            const char *tail = behind ? front : "";
            const char *fmt = p->alive ? "%s: no frame for the last %.0f s while it runs%s%s"
                                       : "%s: presents stopped %.0f s before it exited%s%s";
            const char *mid = p->alive && !behind ? " (presents stopped)" : "";
            if (behind) note(&is, fmt, nm, end - p->last_frame_s, mid, tail);
            else issue(&is, fmt, nm, end - p->last_frame_s, mid, tail);
        }
        /* A game process that exited soon after creating its device, or with hardly a frame: nothing in the
         * bridge's log says why (LEGO Indiana Jones exited 104 ms after vkCreateDevice, a player log), so the player's
         * Proton log is what shows it. */
        if (!p->alive && p->t_gone > 0 && p->devices && p->t_device > 0 && p->comm[0] && !helper_process(p->comm) && !presents_elsewhere(p)) {
            double life = p->t_gone - p->t_device, quick = quick_exit_s();
            unsigned long long fr = frames_counted(p);
            const rp_proc *game = same_game_drew(p);
            char gn[sizeof(nm)];
            if (((quick > 0 && life < quick) || (p->frames[0] && fr < 30)) && game)
                note(&is, "%s: exited %.0f s after its device was created (%llu frames); %s of the same game drew %llu frames (a launcher before its game)",
                     nm, life < 0 ? 0 : life, fr, proc_name(game, gn, sizeof(gn)), frames_counted(game));
            else if ((quick > 0 && life < quick) || (p->frames[0] && fr < 30))
                issue(&is, "%s: exited %.0f s after its device was created (%llu frames)%s", nm, life < 0 ? 0 : life, fr,
                      p->wine || wine_engine(p->engine) ? "; a Proton log helps: launch options PROTON_LOG=1 %command%" : "");
        }
        /* A cap is heat only where Android's thermal status says so: with the status NONE the whole run (players' logs:
         * 'capped ... (thermal)' at 'thermal 0'), it is the phone's power mode, Power saver or a per-app limit. */
        if (p->samples && p->cpu_cap_min && p->cpu_cap_min < 70) {
            if (p->thermal_max >= 1)
                issue(&is, "%s: CPU clocks capped to %u%% of their maximum while it ran (Android thermal status up to %d)", nm,
                      p->cpu_cap_min, p->thermal_max);
            else if (p->thermal_max == 0)
                issue(&is, "%s: CPU clocks capped to %u%% of their maximum while it ran, with Android's thermal status NONE the "
                      "whole time: not heat; %s", nm, p->cpu_cap_min,
                      p->saver_samples ? "Power saver was on" : "the phone's power mode or a per-app limit");
            else
                issue(&is, "%s: CPU clocks capped to %u%% of their maximum while it ran (thermal status not readable: heat or the "
                      "phone's power mode)", nm, p->cpu_cap_min);
        }
        if (p->samples && p->saver_samples)
            issue(&is, "%s: Android Power saver was on for %d%% of the time it ran (it lowers the CPU and GPU clocks; off in "
                  "Android's battery settings)", nm, p->saver_samples * 100 / p->samples);
        char held[200];
        if (p->first_frame_s >= 0 && held_text(p, held, sizeof(held)))
            issue(&is, "%s: CPU held at a fixed clock while it ran: %s of the time (the phone's power mode or a per-app limit may be holding it)", nm, held);
        if (p->thermal_max >= 3) issue(&is, "%s: Android thermal status reached %d", nm, p->thermal_max);
        if (p->avail_min_kb >= 0 && p->avail_min_kb < 600 * 1024)
            issue(&is, "%s: system memory ran low (%ld MB available at the lowest)", nm, p->avail_min_kb / 1024);
    }
    cs_issues(&is);
    if (dropped_classes) issue(&is, "report: %d further log classes not recorded (table full)", dropped_classes);
    return is.n;
}

typedef struct artefact {
    char path[400];
    long long size;
    int fresh;
} artefact;

/* The Android package the server runs in, for the run-as hint: the process name when it is one
 * (the JNI server runs in the app process; a ":name" process suffix is dropped), else the package
 * directory the pipeline cache lives under (/data/user/<n>/<pkg>/... or /data/data/<pkg>/...). */
static int is_package(const char *s)
{
    if (!*s || !strchr(s, '.')) return 0;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '.' || *s == '_')) return 0;
    return 1;
}

static int app_package(char *out, size_t n)
{
    char buf[256];
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t r = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (r > 0) {
            buf[r] = 0;
            char *colon = strchr(buf, ':');
            if (colon) *colon = 0;
            if (is_package(buf) && strlen(buf) < n) {
                strcpy(out, buf);
                return 1;
            }
        }
    }
    const char *dir = vkb_pcache_dir(), *p = NULL;
    if (!dir) return 0;
    if (!strncmp(dir, "/data/data/", 11))
        p = dir + 11;
    else if (!strncmp(dir, "/data/user/", 11) && (p = strchr(dir + 11, '/')))
        p++;
    if (!p) return 0;
    size_t len = strcspn(p, "/");
    if (!len || len >= n || len >= sizeof buf) return 0;
    memcpy(buf, p, len);
    buf[len] = 0;
    if (!is_package(buf)) return 0;
    strcpy(out, buf);
    return 1;
}

/* The artefacts the report names: failed-* / stuck-pipelines / probe-* in the cache dir, this session's files in stuck-spirv/ and
 * dump-spirv/. Each folder is listed again only when its own mtime changed (a file made or removed there changes it); otherwise only
 * the entries kept from the last listing are stat'ed again (their sizes). Before, every rewrite (every 5 s, twice: md and json)
 * stat'ed every file: on a Mali-G925 tablet (ER, 11-21) a dump-spirv of earlier sessions' shaders made it 10 % of the server's
 * cycles in fstatat + 3 % in getdents64. */
#define ART_SUBS 3
#define ART_KEEP 40
typedef struct art_cache {
    int valid;
    struct timespec mtime;
    int n;
    artefact e[ART_KEEP];
} art_cache;
static art_cache art_c[ART_SUBS];
static pthread_mutex_t art_lock = PTHREAD_MUTEX_INITIALIZER;

static void art_list(const char *d, int root, art_cache *c)
{
    c->n = 0;
    DIR *dd = opendir(d);
    if (!dd) return;
    struct dirent *e;
    while ((e = readdir(dd)) && c->n < ART_KEEP) {
        if (e->d_name[0] == '.') continue;
        if (root && strncmp(e->d_name, "failed-", 7) && strcmp(e->d_name, "stuck-pipelines") && strcmp(e->d_name, "stuck-pipelines.2") && strncmp(e->d_name, "probe-", 6)) continue;
        char p[1000];
        snprintf(p, sizeof(p), "%s/%s", d, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        int fresh = st.st_mtime >= t0_wall;
        if (!fresh && !root) continue; /* the dump folders: this session's files only */
        snprintf(c->e[c->n].path, sizeof(c->e[c->n].path), "%.399s", p);
        c->e[c->n].size = (long long)st.st_size;
        c->e[c->n].fresh = fresh;
        c->n++;
    }
    closedir(dd);
}

static int artefacts(artefact *a, int max)
{
    const char *dir = vkb_pcache_dir();
    if (!dir) return 0;
    int n = 0;
    static const char *const subs[ART_SUBS] = {"", "stuck-spirv", "dump-spirv"};
    pthread_mutex_lock(&art_lock);
    for (size_t k = 0; k < ART_SUBS && n < max; k++) {
        char d[700];
        snprintf(d, sizeof(d), "%s%s%s", dir, *subs[k] ? "/" : "", subs[k]);
        art_cache *c = &art_c[k];
        struct stat ds;
        if (stat(d, &ds) != 0 || !S_ISDIR(ds.st_mode)) {
            c->valid = 0;
            continue;
        }
        if (!c->valid || ds.st_mtim.tv_sec != c->mtime.tv_sec || ds.st_mtim.tv_nsec != c->mtime.tv_nsec) {
            art_list(d, !*subs[k], c);
            c->mtime = ds.st_mtim;
            c->valid = 1;
        } else { /* the same entries: their sizes again (a file written in place keeps the folder's mtime) */
            int w = 0;
            for (int i = 0; i < c->n; i++) {
                struct stat st;
                if (stat(c->e[i].path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                c->e[w] = c->e[i];
                c->e[w].size = (long long)st.st_size;
                c->e[w].fresh = c->e[w].fresh || st.st_mtime >= t0_wall;
                w++;
            }
            c->n = w;
        }
        for (int i = 0; i < c->n && n < max; i++) a[n++] = c->e[i];
    }
    pthread_mutex_unlock(&art_lock);
    return n;
}

/* ------------------------------------------------------------------ session card */

/* FNV-1a 64 of <cache dir>/env (the session state an env edit changes without a build change); "none" without one */
static const char *card_env_hash(char *out, size_t cap)
{
    char path[700];
    snprintf(out, cap, "none");
    if (!vkb_pcache_dir()) return out;
    snprintf(path, sizeof(path), "%s/env", vkb_pcache_dir());
    FILE *e = fopen(path, "rb");
    if (!e) return out;
    uint64_t h = 0xcbf29ce484222325ull;
    int c;
    while ((c = fgetc(e)) != EOF) h = (h ^ (uint64_t)(unsigned char)c) * 0x100000001b3ull;
    fclose(e);
    snprintf(out, cap, "%016llx", (unsigned long long)h);
    return out;
}


static int card_fcmp(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

/* the q-th quantile (0..1) of the windows [a, b) of p: fps (what 0) or GPU MHz (what 1; unread clocks left out); what | 2: loading
 * windows left out (gameplay after the main load) */
static double card_q(const rp_proc *p, int a, int b, int what, double q)
{
    float v[RP_WIN];
    int n = 0, skip_load = what & 2;
    what &= 1;
    for (int i = a; i < b; i++) {
        if (skip_load && p->win[i].load) continue;
        if (what && !p->win[i].mhz) continue;
        v[n++] = what ? (float)p->win[i].mhz : p->win[i].fps;
    }
    if (!n) return 0;
    qsort(v, (size_t)n, sizeof(v[0]), card_fcmp);
    return v[(int)(q * (n - 1) + 0.5)];
}

#define CARD_SPANS 8
typedef struct card {
    int first;                 /* the first window after the first frame */
    int span_a[CARD_SPANS], span_b[CARD_SPANS], nspans, spans_all;
    int game_a;                /* gameplay: the non-loading windows of [game_a, nwin) */
    double first_gameplay_s;   /* -1: none */
} card;

/* phases from the perf windows (card v2): loading spans = loading windows (load work, see card_line) after the first frame,
 * merged across gaps of at most 2 windows; the main load = the longest span (a tie: the later); gameplay = the non-loading
 * windows after it */
static void card_phases(const rp_proc *p, card *c)
{
    memset(c, 0, sizeof(*c));
    c->first = 0;
    while (c->first < p->nwin && p->first_frame_s > 0 && p->win[c->first].s < p->first_frame_s) c->first++;
    int main_end = -1, main_len = 0;
    for (int i = c->first; i < p->nwin;) {
        if (!p->win[i].load) { i++; continue; }
        int j = i + 1;
        for (;;) {
            while (j < p->nwin && p->win[j].load) j++;
            int g = j;
            while (g < p->nwin && g - j < 3 && !p->win[g].load) g++;
            if (g < p->nwin && g - j <= 2 && p->win[g].load) { j = g; continue; }
            break;
        }
        if (c->nspans < CARD_SPANS) c->span_a[c->nspans] = i, c->span_b[c->nspans++] = j;
        c->spans_all++;
        if (j - i >= main_len) main_len = j - i, main_end = j;
        i = j;
    }
    c->game_a = main_end < 0 ? c->first : main_end;
    c->first_gameplay_s = c->game_a < p->nwin ? (c->game_a > 0 ? p->win[c->game_a - 1].s : p->first_frame_s) : -1;
}

static int card_gameplay_n(const rp_proc *p, const card *c)
{
    int n = 0;
    for (int i = c->game_a; i < p->nwin; i++) n += !p->win[i].load;
    return n;
}

/* the switches in effect for p, one per call of fn(name, value, source): its preset's KEY=VALUE words, then the <cache dir>/env
 * lines (the app's own passthrough lines = 'app settings', the others = 'env file') */
static void card_switches(const rp_proc *p, void (*fn)(void *, const char *, const char *, const char *), void *arg)
{
    char buf[1500], *sv, *t;
    snprintf(buf, sizeof(buf), "%s", p->preset);
    for (t = strtok_r(buf, " ", &sv); t; t = strtok_r(NULL, " ", &sv)) {
        char *eq = strchr(t, '=');
        if (!eq || eq == t) continue;
        *eq = 0;
        fn(arg, t, eq + 1, "preset");
    }
    for (int app = 0; app <= 1; app++) {
        vkb_srv_env_list_from(buf, sizeof(buf), app);
        for (t = strtok_r(buf, " ", &sv); t; t = strtok_r(NULL, " ", &sv)) {
            char *eq = strchr(t, '=');
            if (!eq || eq == t) continue;
            *eq = 0;
            fn(arg, t, eq + 1, app ? "app settings" : "env file");
        }
    }
}

typedef struct { FILE *f; int n; } card_out;
static void card_sw_json(void *arg, const char *k, const char *v, const char *src)
{
    card_out *o = arg;
    fprintf(o->f, "%s{\"name\": ", o->n++ ? ", " : "");
    js(o->f, k);
    fprintf(o->f, ", \"value\": ");
    js(o->f, v);
    fprintf(o->f, ", \"source\": ");
    js(o->f, src);
    fprintf(o->f, "}");
}
static void card_sw_md(void *arg, const char *k, const char *v, const char *src)
{
    card_out *o = arg;
    if (!strcmp(src, "app settings")) return; /* the Performance setting's lines: the same in every session of a build */
    fprintf(o->f, "%s%s=%s (%s)", o->n++ ? ", " : "", k, v, src);
}

static void card_json(FILE *f, const rp_proc *p)
{
    card c;
    card_phases(p, &c);
    fprintf(f, ", \"card\": {\"switches\": [");
    card_out o = {f, 0};
    card_switches(p, card_sw_json, &o);
    fprintf(f, "], \"pcache_kb_loaded\": %lu, \"windows\": %d, \"first_gameplay_s\": %.1f, \"phases\": {\"loading\": [", p->pcache_kb, p->nwin,
            c.first_gameplay_s);
    for (int i = 0; i < c.nspans; i++) {
        int a = c.span_a[i], b = c.span_b[i];
        fprintf(f, "%s{\"from_s\": %.1f, \"to_s\": %.1f, \"windows\": %d, \"fps_p50\": %.1f, \"gpu_mhz_p50\": %.0f}", i ? ", " : "",
                a > 0 ? p->win[a - 1].s : p->first_frame_s, p->win[b - 1].s, b - a, card_q(p, a, b, 0, 0.5), card_q(p, a, b, 1, 0.5));
    }
    fprintf(f, "], \"loading_spans\": %d, \"gameplay\": ", c.spans_all);
    if (card_gameplay_n(p, &c))
        fprintf(f, "{\"windows\": %d, \"fps_p50\": %.1f, \"fps_p10\": %.1f, \"gpu_mhz_p50\": %.0f}", card_gameplay_n(p, &c),
                card_q(p, c.game_a, p->nwin, 2, 0.5), card_q(p, c.game_a, p->nwin, 2, 0.1), card_q(p, c.game_a, p->nwin, 3, 0.5));
    else
        fprintf(f, "null");
    fprintf(f, "}}");
}

/* "## Session card": one row per process with perf windows */
static const char *card_stuck(char *b, size_t n)
{
    int k = vkb_guard_stuck_applied();
    if (k < 0) snprintf(b, n, "none (no stuck-pipelines file)");
    else snprintf(b, n, "%d", k);
    return b;
}
static void card_md(FILE *f)
{
    char nm[120], hash[24];
    int any = 0;
    for (int i = 0; i < nprocs; i++) any |= procs[i].nwin > 0;
    if (!any) return;
    char sb[48];
    fprintf(f, "## Session card\n\nState: env file %s; stuck pipelines applied at start %s. A loading span = perf windows where the "
               "bridge's compiles + uploads took >= 15 %% of the time (gaps of up to 2 windows merged); gameplay = the other windows after "
               "the longest span (a GPU-heavy menu counts as gameplay).\n\n"
               "| process | switches in effect | pipeline cache loaded | loading | gameplay |\n|---|---|---:|---|---|\n",
            card_env_hash(hash, sizeof(hash)), card_stuck(sb, sizeof(sb)));
    for (int i = 0; i < nprocs; i++) {
        const rp_proc *p = &procs[i];
        if (!p->nwin) continue;
        card c;
        card_phases(p, &c);
        fprintf(f, "| %s (%d) | ", proc_name(p, nm, sizeof(nm)), p->pid);
        card_out o = {f, 0};
        card_switches(p, card_sw_md, &o);
        if (!o.n) fprintf(f, "none");
        fprintf(f, " | %lu KB | ", p->pcache_kb);
        if (!c.spans_all) fprintf(f, "none");
        for (int k = 0; k < c.nspans; k++)
            fprintf(f, "%sloading %.0f-%.0f s: %.1f fps, GPU %.0f MHz", k ? "; " : "", c.span_a[k] > 0 ? p->win[c.span_a[k] - 1].s : p->first_frame_s,
                    p->win[c.span_b[k] - 1].s, card_q(p, c.span_a[k], c.span_b[k], 0, 0.5), card_q(p, c.span_a[k], c.span_b[k], 1, 0.5));
        if (card_gameplay_n(p, &c))
            fprintf(f, " | gameplay from %.0f s: %.1f fps p50, %.1f p10, GPU %.0f MHz |\n", c.first_gameplay_s, card_q(p, c.game_a, p->nwin, 2, 0.5),
                    card_q(p, c.game_a, p->nwin, 2, 0.1), card_q(p, c.game_a, p->nwin, 3, 0.5));
        else
            fprintf(f, " | none |\n");
    }
    fprintf(f, "\n");
}

static void write_md(FILE *f, int final)
{
    char b1[200], b2[200], b3[200], nm[120];
    struct tm tm;
    time_t now = time(NULL);
    localtime_r(&now, &tm);
    char ts[64], ts0[64];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
    localtime_r(&t0_wall, &tm);
    strftime(ts0, sizeof(ts0), "%Y-%m-%d %H:%M:%S", &tm);
    /* line 1: the mode, so two reports are compared like for like (malibridge_report_diff.py) */
    int mode = vkb_mode();
    const char *tw;
    double to = vkb_guard_timeout_s(mode, &tw);
    fprintf(f, "Mode: %s (%s) - %s; compile watchdog %.0f s (%s).\n\n", vkb_mode_name(mode), vkb_mode_source_name(), vkb_mode_summary(mode), to, tw);
    {
        int glimit = 0, gpeak = 0;
        uint64_t gwaits = 0, gtight = 0;
        double gwait = 0, gmax = 0;
        vkb_compile_gate_stats(&glimit, &gpeak, &gwaits, &gtight, &gwait, &gmax);
        if (glimit && gwaits)
            fprintf(f, "Compile gate: %d at once, %d reached; %llu compiles waited (%llu while memory was low), %.1f s in all, longest %.0f ms.\n\n",
                    glimit, gpeak, (unsigned long long)gwaits, (unsigned long long)gtight, gwait, gmax * 1000.0);        uint64_t bent = 0, bwaits = 0;
        double bwait = 0;
        vkb_compile_gate_bg_stats(&bent, &bwaits, &bwait);
        if (glimit && bent)
            fprintf(f, "Background compiles (made ahead for the game: recipe replay, DXVK state cache): %llu, %llu waited for the game's "
                       "compiles or spare slots (%.1f s in all).\n\n",
                    (unsigned long long)bent, (unsigned long long)bwaits, bwait);
    }
    fprintf(f, "# MaliBridge session report\n\n");
    fprintf(f, "Session started %s, report written %s (%.0f s in)%s. Machine-readable: `malibridge-report.json`.\n\n", ts0, ts, now_s(),
            final ? ", final" : "; rewritten every 5 s");
    test_switches(md_switch, f);
    card_md(f);
    int n = list_issues(NULL, 0, 0);
    fprintf(f, "## Summary: %d issue%s\n\n", n, n == 1 ? "" : "s");
    if (n) list_issues(f, 0, 0);
    else fprintf(f, "Nothing to report: every probe passed and nothing was logged as an error or warning.\n");
    if (list_issues(NULL, 0, 1)) {
        fprintf(f, "\n## Notes (not problems)\n\n");
        list_issues(f, 0, 1);
    }
    fprintf(f, "\n## Device\n\n| | |\n|---|---|\n");
    struct utsname u;
    uname(&u);
#ifdef __ANDROID__
    fprintf(f, "| model | %s %s (%s) |\n", prop("ro.product.manufacturer", b1), prop("ro.product.model", b2), u.machine);
    fprintf(f, "| SoC | %s |\n", prop("ro.soc.model", b1));
    fprintf(f, "| Android | %s (SDK %s), build %s |\n", prop("ro.build.version.release", b1), prop("ro.build.version.sdk", b2),
            prop("ro.build.display.id", b3));
#else
    (void)b2;
    (void)b3;
    fprintf(f, "| OS | %s (%s), not Android |\n", prop("ro.build.version.release", b1), u.machine);
#endif
    fprintf(f, "| kernel | %s %s |\n", u.sysname, u.release);
    char mt[32], ma[32], mr[32];
    fprintf(f, "| memory | %s total, %s available at the lowest |\n", mb_text(mt, sizeof(mt), mem_total_kb),
            mb_text(ma, sizeof(ma), avail_min_kb));
    struct statvfs sv;
    if (vkb_pcache_dir() && statvfs(vkb_pcache_dir(), &sv) == 0)
        fprintf(f, "| storage | %llu MB free where the caches live |\n", (unsigned long long)sv.f_bavail * sv.f_frsize >> 20);
    if (cpu_cap_min) fprintf(f, "| clocks | CPU clusters capped to %u%% at the lowest; ", cpu_cap_min);
    else fprintf(f, "| clocks | CPU cap unknown (scaling_max_freq or cpuinfo_max_freq not readable); ");
    if (gpu_max_all) fprintf(f, "GPU %u-%u MHz (from %s)", gpu_min_all, gpu_max_all, gpu_src);
    else fprintf(f, "GPU clock not readable");
    if (thermal_max_all >= 0) fprintf(f, "; Android thermal status max %d (vkbridge-clocks.log)", thermal_max_all);
    fprintf(f, " |\n");
    {
        uint64_t parts = 0;
        int pv = vkb_pvsusp_report(&parts);
        if (pv > 0) fprintf(f, "| whole render passes | %llu suspended/resumed part(s) sent as whole passes (pv_suspend; VKBRIDGE_PV_SUSPEND=0 off) |\n", (unsigned long long)parts);
        else if (pv == 0) fprintf(f, "| whole render passes | off on this Mali (VKBRIDGE_PV_SUSPEND=0) |\n");
        uint64_t na = 0, nar = 0;
        if (vkb_noattach_report(&na, &nar) > 0)
            fprintf(f, "| attachment-less renderings | %llu sent at their draws' size, %llu restart(s) on a grown scissor (VKBRIDGE_NOATTACH_CLAMP=0 off) |\n",
                    (unsigned long long)na, (unsigned long long)nar);
    }
    fprintf(f, "| server | pid %d, %s, RSS peak %s |\n", getpid(),
#ifdef VKB_JNI
            "in the app's process",
#else
            "its own process",
#endif
            mb_text(mr, sizeof(mr), rss_peak_kb));
    for (int i = 0; i < vkb_npds; i++) {
        const vkb_pd_knowledge *k = &vkb_pds[i];
        if (!k->valid) continue;
        fprintf(f, "| GPU %d | %s, Vulkan %u.%u.%u to the server; memory sharing %s; missing 0x%x, emulating 0x%x |\n", i, k->name,
                VK_API_VERSION_MAJOR(k->info.real_api_version), VK_API_VERSION_MINOR(k->info.real_api_version),
                VK_API_VERSION_PATCH(k->info.real_api_version), vkb_mem_strategy_name(k->info.strategy), k->info.missing, k->info.emu);
        uint32_t offered, drv;
        const char *lacks;
        if (vkb_promote_describe(k->uuid, &offered, &drv, &lacks) && (offered != drv || *lacks))
            fprintf(f, "| GPU %d to apps | Vulkan %u.%u (version promotion, server_promote.c)%s%s |\n", i, VK_API_VERSION_MAJOR(offered),
                    VK_API_VERSION_MINOR(offered), *lacks ? "; " : "", lacks);
    }
    if (*vkb_mem_ahb_export_result()) {
        /* no dma-heap: whether gamescope's exportable images get AHardwareBuffer pages (server_memory.c) */
        fprintf(f, "| dma-buf export | %s pages; AHardwareBuffer ", vkb_mem_export_backing_name());
        md_text(f, vkb_mem_ahb_export_result());
        fprintf(f, " |\n");
    }
    fprintf(f, "\n## Bridge\n\nBuild `%s`, protocol `%016llx`. Cache directory `%s`.\n\n", VKB_GIT, (unsigned long long)VKB_PROTOCOL_HASH,
            vkb_pcache_dir() ? vkb_pcache_dir() : "(none)");
    char env[1500];
    /* the app writes its own settings for the session (Performance switches, the player's env) into the file's passthrough block */
    fprintf(f, "From the app (`<cache dir>/env` passthrough block), app settings for this session: %s\n\n",
            *vkb_srv_env_list_from(env, sizeof(env), 1) ? env : "(none)");
    fprintf(f, "Overrides from `<cache dir>/env` (outside that block): `%s`\n\n", *vkb_srv_env_list_from(env, sizeof(env), 0) ? env : "(none)");
    fprintf(f, "Server environment:");
    int any = 0;
    for (char **e = environ; e && *e; e++)
        if (!strncmp(*e, "VKBRIDGE_", 9) || !strncmp(*e, "VK_", 3)) fprintf(f, "%s `%s`", any++ ? "," : "", *e);
    fprintf(f, "%s\n\n## Startup probe\n\n", any ? "" : " (no VKBRIDGE_/VK_ variables)");
    vkb_probe_write_md(f);
    fprintf(f, "## Processes\n\n");
    if (!nprocs) fprintf(f, "No client connected yet.\n\n");
    for (int i = 0; i < nprocs; i++) {
        const rp_proc *p = &procs[i];
        fprintf(f, "### %s - pid %d%s\n\n", proc_name(p, nm, sizeof(nm)), p->pid, p->alive ? " (running)" : "");
        fprintf(f, "- application `%s`, engine %s, Vulkan %u.%u requested\n", p->app[0] ? p->app : "-", engine_text(p, b1, sizeof(b1)),
                VK_API_VERSION_MAJOR(p->api), VK_API_VERSION_MINOR(p->api));
        fprintf(f, "- connected at %.1f s", p->t_hello);
        if (p->devices) fprintf(f, ", first device +%.1f s", p->t_device - p->t_hello);
        if (p->first_frame_s >= 0) fprintf(f, ", first frame +%.1f s", p->first_frame_s - p->t_hello);
        if (!p->alive && p->t_gone > 0) fprintf(f, ", exited at %.1f s (ran %.1f s)", p->t_gone, p->t_gone - p->t_hello);
        fprintf(f, "; %d device(s)%s\n", p->devices, p->devices_failed ? " (and failed creations)" : "");
        if (p->preset[0]) {
            fprintf(f, "- preset: `");
            md_text(f, p->preset);
            fprintf(f, "`\n");
        } else {
            fprintf(f, "- preset: none\n");
        }
        if (p->preset_note[0]) {
            fprintf(f, "- ");
            md_text(f, p->preset_note);
            fprintf(f, "\n");
        }
        if (presents_elsewhere(p) && p->first_frame_s < 0) {
            fprintf(f, "- frames: not through the bridge (no swapchain; %lld allocation(s) exported or imported as fds: it presents "
                       "through a compositor or another path)\n", p->external);
        } else if (p->frames[0]) {
            fprintf(f, "- frames: `");
            md_text(f, p->frames);
            fprintf(f, "`\n");
        } else if (p->devices) {
            fprintf(f, "- frames: none reported by the client\n");
        }
        if (p->compiles) {
            fprintf(f, "- pipelines: %llu built in %.1f s of compile time, longest %.0f ms, %llu failed; by time: <10 ms %u, <50 %u, <200 %u, <1 s %u, "
                       "<2 s %u, <5 s %u, <10 s %u, more %u\n",
                    (unsigned long long)p->compiles, p->compile_ms / 1000.0, p->compile_max_ms, (unsigned long long)p->compile_fail, p->hist[0],
                    p->hist[1], p->hist[2], p->hist[3], p->hist[4], p->hist[5], p->hist[6], p->hist[7]);
            for (uint32_t s = 0; s < p->nslow; s++) fprintf(f, "  - slow: %s\n", p->slow[s]);
            for (uint32_t s = 0; s < p->nfailed; s++) fprintf(f, "  - failed: %s\n", p->failed[s]);
            for (uint32_t s = 0, shown = 0; s < p->nfkeys && shown < 8; s++)
                if (p->fkey[s].n > 1)
                    fprintf(f, "  - failed again: %u times from %.0f s, last %s: %s\n", p->fkey[s].n, p->fkey[s].first_s,
                            vk_result_name((VkResult)p->fkey[s].r) ? vk_result_name((VkResult)p->fkey[s].r) : "other", p->fkey[s].st),
                        shown++;
            if (p->fb_built)
                fprintf(f, "  - pipeline cache: %llu of %llu found in it (%.0f%%; the driver's creation feedback)\n", (unsigned long long)p->fb_hits,
                        (unsigned long long)p->fb_built, 100.0 * (double)p->fb_hits / (double)p->fb_built);
        }
        if (p->exts[0]) fprintf(f, "- device extensions it asked for that the driver lacks (emulated, aliased or client-side): %s\n", p->exts);
        if (p->features[0]) fprintf(f, "- features it enabled that the GPU lacks (emulated): %s\n", p->features);
        if (p->lost || p->long_waits)
            fprintf(f, "- GPU: device lost %u time(s)%s%s; %u wait(s) over 2 s (longest %.1f s)\n", p->lost, p->lost ? ", first in " : "", p->lost_first,
                    p->long_waits, p->long_wait_max_ms / 1000.0);
        if (p->lost_cause[0]) {
            fprintf(f, "- ");
            md_text(f, p->lost_cause);
            fprintf(f, "\n");
        }
        if (p->samples) {
            char pa[32];
            fprintf(f, "- while it ran: GPU memory peak %lld MB; system memory available >= %s; fastest CPU cluster %u-%u MHz, ",
                    (long long)(p->gpu_mem_peak >> 20), mb_text(pa, sizeof(pa), p->avail_min_kb), p->cpu_top_min, p->cpu_top_max);
            if (p->cpu_cap_min) fprintf(f, "capped to %u%%", p->cpu_cap_min);
            else fprintf(f, "cap unknown");
            char held[200];
            if (held_text(p, held, sizeof(held))) fprintf(f, "; CPU held: %s", held);
            if (p->gpu_max) fprintf(f, "; GPU %u-%u MHz", p->gpu_min, p->gpu_max);
            if (p->thermal_max >= 0) fprintf(f, "; thermal status max %d", p->thermal_max);
            fprintf(f, "\n");
        }
        char lt[900];
        if (lm_text(&p->lim, lt, sizeof(lt))) fprintf(f, "- %s\n", lt);
        int header = 0;
        for (int c = 0; c < nclasses; c++) {
            const rp_class *k = &classes[c];
            if (k->pid != p->pid) continue;
            if (!header++) fprintf(f, "\n| level | count | first at | first occurrence |\n|---|---:|---:|---|\n");
            fprintf(f, "| %s | %u | %.1f s | ", k->level == VKB_LOG_ERROR ? "**error**" : k->level == VKB_LOG_WARN ? "warning" : "info", k->count,
                    k->first_s);
            md_text(f, k->first);
            fprintf(f, " |\n");
        }
        fprintf(f, "\n");
    }
    vkb_perf_report(f, 0); /* the Performance section (server_perf.c), when any process had a window */
    fprintf(f, "## Server (not tied to a process)\n\n");
    int header = 0;
    for (int c = 0; c < nclasses; c++) {
        const rp_class *k = &classes[c];
        if (k->pid && by_pid(k->pid)) continue;
        if (!header++) fprintf(f, "| level | count | first at | first occurrence |\n|---|---:|---:|---|\n");
        fprintf(f, "| %s | %u | %.1f s | ", k->level == VKB_LOG_ERROR ? "**error**" : k->level == VKB_LOG_WARN ? "warning" : "info", k->count, k->first_s);
        md_text(f, k->first);
        fprintf(f, " |\n");
    }
    if (!header) fprintf(f, "Nothing logged.\n");
    artefact a[64];
    int na = artefacts(a, 64);
    fprintf(f, "\n## Artefacts\n\n");
    if (!na) fprintf(f, "None (no saved SPIR-V, stuck pipelines or failed modules).\n");
    for (int i = 0; i < na; i++) fprintf(f, "- `%s` (%lld bytes%s)\n", a[i].path, a[i].size, a[i].fresh ? ", this session" : "");
    if (na) {
        char pkg[128];
        fprintf(f, "\nPull them with `adb shell run-as %s cat <path>`; `spirv-dis` reads the .spv files.\n",
                app_package(pkg, sizeof pkg) ? pkg : "<app package>");
    }
}

static void write_json(FILE *f, int final)
{
    char nm[120], b1[200];
    fprintf(f, "{\n  \"malibridge_report\": 1,\n  \"final\": %s,\n  \"seconds\": %.1f,\n  \"started\": %lld,\n", final ? "true" : "false", now_s(),
            (long long)t0_wall);
    {
        char hash[24];
        int k = vkb_guard_stuck_applied();
        char kb[16];
        snprintf(kb, sizeof(kb), "%d", k);
        fprintf(f, "  \"card_version\": %d,\n  \"state\": {\"env_hash\": \"%s\", \"stuck_pipelines_at_start\": %s, \"stuck_list\": \"%s\"},\n",
                CARD_VERSION, card_env_hash(hash, sizeof(hash)), k < 0 ? "null" : kb, k < 0 ? "none" : "read");
    }
    int mode = vkb_mode();
    fprintf(f, "  \"mode\": {\"value\": \"%s\", \"source\": ", vkb_mode_name(mode));
    js(f, vkb_mode_source_name());
    fprintf(f, ", \"compile_timeout_s\": %.1f},\n", vkb_guard_timeout_s(mode, NULL));
    fprintf(f, "  \"issue_count\": %d,\n  \"issues\": [", list_issues(NULL, 1, 0));
    list_issues(f, 1, 0);
    fprintf(f, "\n  ],\n  \"notes\": [");
    list_issues(f, 1, 1);
    struct utsname u;
    uname(&u);
    fprintf(f, "\n  ],\n  \"device\": {\"model\": ");
    js(f, prop("ro.product.model", b1));
    fprintf(f, ", \"manufacturer\": ");
    js(f, prop("ro.product.manufacturer", b1));
    fprintf(f, ", \"soc\": ");
    js(f, prop("ro.soc.model", b1));
    fprintf(f, ", \"android\": ");
    js(f, prop("ro.build.version.release", b1));
    fprintf(f, ", \"kernel\": ");
    js(f, u.release);
    char capj[16];
    if (cpu_cap_min) snprintf(capj, sizeof(capj), "%u", cpu_cap_min);
    else snprintf(capj, sizeof(capj), "null"); /* not readable */
    fprintf(f, ", \"mem_total_mb\": %ld, \"mem_available_min_mb\": %ld, \"cpu_cap_min_pct\": %s, \"gpu_mhz_min\": %u, \"gpu_mhz_max\": %u, "
               "\"thermal_max\": %d, \"server_rss_peak_mb\": %lld},\n",
            mem_total_kb / 1024, avail_min_kb / 1024, capj, gpu_min_all, gpu_max_all, thermal_max_all, (long long)rss_peak_kb / 1024);
    fprintf(f, "  \"bridge\": {\"build\": ");
    js(f, VKB_GIT);
    fprintf(f, ", \"protocol\": \"%016llx\", \"cache_dir\": ", (unsigned long long)VKB_PROTOCOL_HASH);
    js(f, vkb_pcache_dir() ? vkb_pcache_dir() : "");
    char env[1500];
    fprintf(f, ", \"env_overrides\": ");
    js(f, vkb_srv_env_list(env, sizeof(env)));
    fprintf(f, "},\n  \"gpus\": [");
    for (int i = 0; i < vkb_npds; i++) {
        const vkb_pd_knowledge *k = &vkb_pds[i];
        fprintf(f, "%s{\"name\": ", i ? ", " : "");
        js(f, k->name);
        fprintf(f, ", \"api\": \"%u.%u.%u\", \"memory_sharing\": ", VK_API_VERSION_MAJOR(k->info.real_api_version), VK_API_VERSION_MINOR(k->info.real_api_version),
                VK_API_VERSION_PATCH(k->info.real_api_version));
        js(f, vkb_mem_strategy_name(k->info.strategy));
        fprintf(f, ", \"missing\": \"0x%x\", \"emulating\": \"0x%x\"", k->info.missing, k->info.emu);
        uint32_t offered, drv;
        const char *lacks;
        if (vkb_promote_describe(k->uuid, &offered, &drv, &lacks)) {
            fprintf(f, ", \"offered_api\": \"%u.%u\", \"promotion_lacks\": ", VK_API_VERSION_MAJOR(offered), VK_API_VERSION_MINOR(offered));
            js(f, lacks);
        }
        fprintf(f, "}");
    }
    fprintf(f, "],\n  \"probe\": ");
    vkb_probe_write_json(f);
    fprintf(f, ",\n  \"processes\": [");
    for (int i = 0; i < nprocs; i++) {
        const rp_proc *p = &procs[i];
        char capj[16];
        if (p->cpu_cap_min) snprintf(capj, sizeof(capj), "%u", p->cpu_cap_min);
        else snprintf(capj, sizeof(capj), "null");
        fprintf(f, "%s\n    {\"pid\": %d, \"name\": ", i ? "," : "", p->pid);
        js(f, proc_name(p, nm, sizeof(nm)));
        fprintf(f, ", \"comm\": ");
        js(f, p->comm);
        fprintf(f, ", \"key\": ");
        js(f, p->key);
        fprintf(f, ", \"app\": ");
        js(f, p->app);
        fprintf(f, ", \"preset\": ");
        js(f, p->preset);
        fprintf(f, ", \"preset_note\": ");
        js(f, p->preset_note);
        fprintf(f, ", \"engine\": ");
        js(f, engine_text(p, b1, sizeof(b1)));
        fprintf(f, ", \"alive\": %s, \"t_connect\": %.1f, \"t_device\": %.1f, \"t_first_frame\": %.1f, \"t_exit\": %.1f, \"devices\": %d, "
                   "\"devices_failed\": %d,\n     \"frames\": ",
                p->alive ? "true" : "false", p->t_hello, p->devices ? p->t_device : -1.0, p->first_frame_s, p->alive ? -1.0 : p->t_gone, p->devices,
                p->devices_failed);
        js(f, p->frames);
        fprintf(f, ", \"presents_elsewhere\": %s", presents_elsewhere(p) ? "true" : "false");
        {
            const char *call;
            char where[800];
            double stuck = running_stuck(p, &call, where, sizeof(where));
            fprintf(f, ", \"stuck_call\": ");
            if (stuck > 0) {
                fprintf(f, "{\"call\": ");
                js(f, call);
                fprintf(f, ", \"s\": %.1f, \"gpu_wait\": %s, \"where\": ", stuck, waits_for_gpu(call) ? "true" : "false");
                js(f, where);
                fprintf(f, "}");
            } else {
                fprintf(f, "null");
            }
        }
        fprintf(f, ", \"fps_p50\": %.1f,\n     \"compiles\": %llu, \"compile_ms\": %.1f, \"compile_max_ms\": %.1f, \"compile_failed\": %llu, "
                   "\"compile_hist\": [%u, %u, %u, %u, %u, %u, %u, %u], \"feedback_built\": %llu, \"cache_hits\": %llu, \"slow_compiles\": [",
                p->fps_p50, (unsigned long long)p->compiles, p->compile_ms, p->compile_max_ms, (unsigned long long)p->compile_fail, p->hist[0],
                p->hist[1], p->hist[2], p->hist[3], p->hist[4], p->hist[5], p->hist[6], p->hist[7], (unsigned long long)p->fb_built,
                (unsigned long long)p->fb_hits);
        for (uint32_t s = 0; s < p->nslow; s++) {
            if (s) fprintf(f, ", ");
            js(f, p->slow[s]);
        }
        fprintf(f, "],\n     \"missing_extensions\": ");
        js(f, p->exts);
        fprintf(f, ", \"emulated_features\": ");
        js(f, p->features);
        fprintf(f, ", \"lost_cause\": ");
        js(f, p->lost_cause);
        fprintf(f, ", \"device_lost\": %u, \"long_waits\": %u, \"long_wait_max_ms\": %.0f, \"gpu_mem_peak_mb\": %lld, \"mem_available_min_mb\": %ld, "
                   "\"cpu_mhz\": [%u, %u], \"cpu_cap_min_pct\": %s, \"gpu_mhz\": [%u, %u], \"thermal_max\": %d, \"cpu_held\": ",
                p->lost, p->long_waits, p->long_wait_max_ms, (long long)(p->gpu_mem_peak >> 20), p->avail_min_kb / 1024, p->cpu_top_min, p->cpu_top_max,
                capj, p->gpu_min, p->gpu_max, p->thermal_max);
        char held[200];
        held_text(p, held, sizeof(held));
        js(f, held);
        fprintf(f, ", \"power_saver_pct\": %d", p->samples ? p->saver_samples * 100 / p->samples : 0);
        if (p->nwin) card_json(f, p);
        if (p->lim.ticks) {
            char lj[1200];
            lm_json(&p->lim, lj, sizeof(lj));
            fprintf(f, ",\n     \"limit\": %s", lj);
        } else fprintf(f, ",\n     \"limit\": null");
        fprintf(f, ",\n     \"log\": [");
        int k = 0;
        for (int c = 0; c < nclasses; c++) {
            if (classes[c].pid != p->pid) continue;
            fprintf(f, "%s\n       {\"level\": \"%s\", \"count\": %u, \"first_s\": %.1f, \"text\": ", k++ ? "," : "",
                    classes[c].level == VKB_LOG_ERROR ? "error" : classes[c].level == VKB_LOG_WARN ? "warning" : "info", classes[c].count,
                    classes[c].first_s);
            js(f, classes[c].first);
            fprintf(f, "}");
        }
        fprintf(f, "]}");
    }
    fprintf(f, "\n  ],\n  \"server_log\": [");
    int k = 0;
    for (int c = 0; c < nclasses; c++) {
        if (classes[c].pid && by_pid(classes[c].pid)) continue;
        fprintf(f, "%s\n    {\"level\": \"%s\", \"count\": %u, \"first_s\": %.1f, \"text\": ", k++ ? "," : "",
                classes[c].level == VKB_LOG_ERROR ? "error" : classes[c].level == VKB_LOG_WARN ? "warning" : "info", classes[c].count,
                classes[c].first_s);
        js(f, classes[c].first);
        fprintf(f, "}");
    }
    fprintf(f, "\n  ],\n");
    vkb_perf_report(f, 1); /* "performance": [...] (server_perf.c) */
    artefact a[64];
    int na = artefacts(a, 64);
    fprintf(f, "  \"artefacts\": [");
    for (int i = 0; i < na; i++) {
        fprintf(f, "%s{\"path\": ", i ? ", " : "");
        js(f, a[i].path);
        fprintf(f, ", \"bytes\": %lld, \"this_session\": %s}", a[i].size, a[i].fresh ? "true" : "false");
    }
    fprintf(f, "]\n}\n");
}

static void write_file(const char *name, void (*fn)(FILE *, int), int final)
{
    char path[700], tmp[720];
    snprintf(path, sizeof(path), "%s/%s", rdir, name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "we");
    if (!f && errno == ENOENT && vkb_mkdirs(rdir) == 0) {
        /* its directory went (on Android it can be the app's cache directory, emptied when storage runs out) */
        static int told;
        if (!told++) VKB_WARN("report directory %s was removed; recreated", rdir);
        f = fopen(tmp, "we");
    }
    if (!f) return;
    fn(f, final);
    int ok = fflush(f) == 0 && !ferror(f);
    if (fclose(f) != 0) ok = 0;
    if (ok) rename(tmp, path);
    else unlink(tmp); /* a full storage: the last whole report stays */
}

static pthread_mutex_t wlock = PTHREAD_MUTEX_INITIALIZER;

static void write_report(int final)
{
    if (off()) return;
    int was = in_report;
    in_report = 1;
    pthread_mutex_lock(&wlock);
    pthread_mutex_lock(&rlock);
    atomic_store_explicit(&dirty, 0, memory_order_relaxed);
    write_file("malibridge-report.md", write_md, final);
    write_file("malibridge-report.json", write_json, final);
    pthread_mutex_unlock(&rlock);
    pthread_mutex_unlock(&wlock);
    in_report = was;
}

/* One record: "<wall ms> <mono ms> mem <MB available> rss <server MB> | <pid> <comm> c+<compiles this second> w<long waits>
 * l<losses>[ <call> <s>s running] | ...", space-padded to BB_REC with a newline last. */
static int bb_record(char *rec)
{
    struct timespec w, m;
    clock_gettime(CLOCK_REALTIME, &w);
    clock_gettime(CLOCK_MONOTONIC, &m);
    pthread_mutex_lock(&rlock);
    int n = snprintf(rec, BB_REC, "%lld %lld mem %ld rss %ld", (long long)w.tv_sec * 1000 + w.tv_nsec / 1000000,
                     (long long)m.tv_sec * 1000 + m.tv_nsec / 1000000, bb_avail_kb < 0 ? -1 : bb_avail_kb / 1024, bb_rss_kb / 1024);
    /* Processes with a request running for a second or more go first: the record is cut at BB_REC
     * bytes, and with eight programs alive the one stuck in a call came last and lost its call name
     * (Pixel, 2026-11-10: "18680 re3.ex" while the server's heap grew 6 GB). */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < nprocs && n < BB_REC - 1; i++) {
            const rp_proc *p = &procs[i];
            if (!p->alive) continue;
            const char *call;
            /* its longest request still running, from 1 s on (the report itself names it from 10 s) */
            double running = vkb_srv_running_longest(p->pid, &call, NULL, 0);
            int busy = running >= 1.0 && call;
            if (busy != (pass == 0)) continue;
            uint64_t before = p->compiles;
            for (int k = 0; k < RP_PROCS; k++)
                if (bb_prev[k].pid == p->pid) { before = bb_prev[k].compiles; break; }
            n += snprintf(rec + n, (size_t)(BB_REC - n), " | %d %.15s c+%llu w%u l%u", p->pid, p->comm[0] ? p->comm : "?",
                          (unsigned long long)(p->compiles - before), p->long_waits, p->lost);
            if (n < BB_REC - 1 && busy) n += snprintf(rec + n, (size_t)(BB_REC - n), " %.40s %.0fs running", call, running);
        }
    for (int i = 0, k = 0; i < nprocs && k < RP_PROCS; i++)
        if (procs[i].alive) { bb_prev[k].pid = procs[i].pid; bb_prev[k].compiles = procs[i].compiles; k++; }
    pthread_mutex_unlock(&rlock);
    if (n > BB_REC - 1) n = BB_REC - 1;
    memset(rec + n, ' ', (size_t)(BB_REC - 1 - n));
    rec[BB_REC - 1] = '\n';
    return BB_REC;
}

static void bb_tick(void)
{
    char rec[BB_REC];
    if (atomic_load_explicit(&bb_fd, memory_order_relaxed) < 0) return; /* the lock is taken for the write */
    bb_record(rec);
    pthread_mutex_lock(&bblock);
    int fd = atomic_load_explicit(&bb_fd, memory_order_relaxed);
    if (fd >= 0) {
        ssize_t w = pwrite(fd, rec, BB_REC, (off_t)(bb_slot % BB_SLOTS) * BB_REC);
        (void)w;
        bb_slot++;
    }
    pthread_mutex_unlock(&bblock);
}

/* A new session's ring next to its log (the in-app server outlives sessions). */
static void bb_open(const char *dir)
{
    char path[700];
    int fd = -1;
    if (dir && *dir) {
        snprintf(path, sizeof(path), "%s/vkbridge-blackbox.bin", dir);
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    }
    pthread_mutex_lock(&bblock);
    int old = atomic_exchange_explicit(&bb_fd, fd, memory_order_relaxed);
    bb_slot = 0;
    pthread_mutex_unlock(&bblock);
    if (old >= 0) close(old);
}

static void *report_main(void *arg)
{
    (void)arg;
    in_report = 1;
    double prev_tick = 0;
    for (unsigned tick = 0;; tick++) {
        sleep(1);
        double t = now_s();
        if (prev_tick > 0 && t - prev_tick >= 5) {
            pthread_mutex_lock(&rlock);
            frozen_add(prev_tick, t);
            pthread_mutex_unlock(&rlock);
            VKB_INFO("session report: the server did not run for %.0f s (%.0f to %.0f s into the session: a frozen session)",
                     t - prev_tick, prev_tick, t);
            DIRTY_SET();
        }
        prev_tick = t;
        if (off()) continue;
        if (tick % 2 == 0) sample();
        bb_tick();
        if (tick % 5 == 0) {
            read_frames();
            if (cs_scan()) DIRTY_SET(); /* Wine lock timeouts in the session's logs */
            /* a request still running past the limit: rewritten so the app sees it now (its
             * loading screen says which stage stalled) */
            if (!DIRTY_GET()) {
                pthread_mutex_lock(&rlock);
                for (int i = 0; i < nprocs && !DIRTY_GET(); i++) {
                    const char *call;
                    if (running_stuck(&procs[i], &call, NULL, 0) > 0) DIRTY_SET();
                }
                pthread_mutex_unlock(&rlock);
            }
            if (DIRTY_GET()) write_report(0);
        }
    }
    return NULL;
}

int vkb_report_dir(char *out, size_t cap)
{
    pthread_mutex_lock(&rlock);
    snprintf(out, cap, "%s", rdir);
    pthread_mutex_unlock(&rlock);
    return out[0] != 0;
}

void vkb_report_session(const char *log_path)
{
    const char *dir_env = vkb_srv_env("VKBRIDGE_REPORT_DIR");
    char dir[600] = "";
    if (dir_env && *dir_env) snprintf(dir, sizeof(dir), "%s", dir_env);
    else if (log_path) {
        snprintf(dir, sizeof(dir), "%s", log_path);
        char *s = strrchr(dir, '/');
        if (s) *s = 0;
        else snprintf(dir, sizeof(dir), ".");
    }
    if (RDIR_ON()) write_report(1); /* the previous session's, final */
    pthread_mutex_lock(&rlock);
    snprintf(rdir, sizeof(rdir), "%s", dir);
    atomic_store_explicit(&rdir_on, rdir[0] != 0, memory_order_release);
    snprintf(clocks_log, sizeof(clocks_log), "%s/vkbridge-clocks.log", dir);
    t0_mono = mono_s();
    t0_wall = time(NULL);
    nclasses = 0;
    dropped_classes = 0;
    /* processes of the previous session are gone with it (the in-app server outlives sessions) */
    int keep = 0;
    for (int i = 0; i < nprocs; i++)
        if (procs[i].alive) {
            procs[keep] = procs[i];
            procs[keep].t_hello = 0;
            /* the policy slots start again */
            memset(procs[keep].fq_n, 0, sizeof(procs[keep].fq_n));
            memset(procs[keep].pol_samples, 0, sizeof(procs[keep].pol_samples));
            memset(&procs[keep].lim, 0, sizeof(procs[keep].lim));
            keep++;
        }
    nprocs = keep;
    avail_min_kb = -1;
    rss_peak_kb = 0;
    cpu_cap_min = 0;
    npol = 0;
    gpu_min_all = gpu_max_all = 0;
    thermal_max_all = -1;
    mem_total_kb = meminfo_kb("MemTotal");
    memset(bb_prev, 0, sizeof(bb_prev));
    DIRTY_SET();
    pthread_mutex_unlock(&rlock);
    if (!off()) bb_open(dir);
    vkb_perf_session();
    if (off()) return;
    if (!started_thread) {
        started_thread = 1;
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &a, report_main, NULL) != 0) started_thread = 0;
        pthread_attr_destroy(&a);
    }
    in_report = 1;
    VKB_INFO("session report: %s/malibridge-report.md (and .json), rewritten every 5 s", rdir);
    in_report = 0;
}
