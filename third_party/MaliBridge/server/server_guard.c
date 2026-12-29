/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Contains driver crashes while a shader or pipeline is compiled. Mali r44p1's compiler has died
 * on unusual SPIR-V several times (SIGSEGV at 0x40 in vkCreateGraphicsPipelines, the ULTRAKILL
 * session among them), and since the server lives in the app's process the whole session went
 * with it: one bad game shader ended Steam, the compositor, everything.
 *
 * Each device's real vkCreateGraphicsPipelines / vkCreateComputePipelines / vkCreateShaderModule
 * is wrapped (in t->real, so the emulation layers' own helper pipelines are covered too); the
 * wrapper arms a per-thread sigsetjmp point around the driver call, and the crash handler
 * (server_main.c) jumps back to it when the fault is on an armed thread. The call then fails with
 * VK_ERROR_INITIALIZATION_FAILED and null handles; DXVK and vkd3d-proton log a failed pipeline
 * and skip its draws. Faults anywhere else go on as before (log, then die / debuggerd).
 *
 * The risk: the jump abandons the driver's frames, and any lock the driver held (its compiler
 * mutex, a pipeline cache lock, malloc's arena lock if it died inside malloc) stays held. A later
 * call into the driver that wants it - from any thread, any device, the compositor's included -
 * would hang. That cannot be undone from outside; the policy below only limits how often the
 * driver is re-entered after a fault:
 *   - a device's first two contained crashes fail just that call: games survive a missing
 *     pipeline, while a dead device (or process) ends them;
 *   - the device's first counted crash makes it compile one pipeline at a time from then on (as
 *     VKBRIDGE_COMPILE_SERIAL=1), and a crash of a compile that was in flight with the last counted
 *     one (outside that turn-taking, within BURST_S) is the same moment of the driver: not counted
 *     again; the crashing pipeline fails and its stages are condemned (bad-stages), every other
 *     pipeline is still made (the no-poison fix: 99 sessions of 49 player uploads had a device poisoned at its
 *     third crash, every later pipeline then refused, and Forza Horizon 4 died in 40 of 40);
 *   - no crash count poisons the device any more (was the POISON_AT-th, 16th: Elden Ring on a
 *     G720 tablet at 1-in-50 test faults was poisoned 5 s into its load and presented a black screen): crash_list
 *     gives a crashed pipeline its stand-in at once, so a shader corpus cannot loop on the driver; the
 *     process limit (PROCESS_MAX) ends the one program that keeps crashing (cap_reached), with a notice. Shader module creation is never refused for it
 *     (t114): the risk is the compile, not the module, and Forza Horizon 4 on a Mali-G925 r49p1 (a
 *     player log) died 10 s after ten of its vkCreateShaderModule got DEVICE_LOST;
 *   - a crash of a program's own pipeline compile (one pipeline per call, not a fallback's, not a
 *     listed pipeline's try) is not counted at once: the same pipeline is asked of the driver again,
 *     once, ALONE on its device (other pipeline compiles of the device wait before the driver while
 *     it runs; it waits up to SOLO_WAIT_S for those in flight to end). Built, the crash does not count
 *     toward the poisoning; crashed again (or not built), it counts once. All three FH4 crashes had
 *     two compiles in flight on the device. Asked while the device has had at most
 *     VKBRIDGE_CRASH_RETRY_MAX (6) contained crashes, so a driver that keeps crashing still reaches
 *     the poisoning (at most 6 more driver re-entries); VKBRIDGE_CRASH_RETRY=0: none (as before);
 *   - after 64 in the process (a game that recreates its device after each loss) containment is
 *     off and the next fault dies as before: by then the driver's heap is not worth trusting.
 * VKBRIDGE_NO_CRASH_GUARD=1 turns it off (to get debuggerd's tombstone of the first fault).
 *
 * Only faults on the calling thread are caught. The crashes seen so far were there (the handler
 * named the thread's current command); one on a driver worker thread has no arm to jump to
 * (player logs: the driver's "mali-compiler" thread). The compiles in flight are written to
 * stuck-pipelines as crash suspects (vkb_guard_crash_suspects, x=1), so the next start gives them
 * their stand-in at once; a later run asks the driver once more (built: off the list; crashed
 * again: the stand-in for good). And the thread is stopped where it is instead of ending the
 * process (vkb_guard_compiler_park, below): Forza Horizon 4 on a Mali-G925 r49p1 (a player log,
 * two uploads) had one "mali-compiler" thread in the process, faulting at the pc two CONTAINED
 * compile faults on the compile runners had hit 55 s before; each such fault ended every program.
 *
 * Compiles that never end. The Mali-G925's compiler (Android 16, 2026-10-14) spun at 100% of a
 * core inside vkCreateGraphicsPipelines when Stray (DXVK) created its first ~25 game pipelines;
 * the game's thread waited for the reply for ever (UE "RenderThread timed out after 120 s"), and
 * no GPU work was involved. A watchdog thread now looks at every guarded call: one running past
 * VKBRIDGE_COMPILE_WARN_S (5) is logged with its stages' SPIR-V hashes (and the SPIR-V saved to
 * <cache dir>/stuck-spirv/), and one running past VKBRIDGE_COMPILE_TIMEOUT_S (by the mode,
 * server_mode.c: 10 in safe mode, 20 in performance mode; 0 = only log) is interrupted with a signal that jumps out of the driver as a contained crash does. Unreal
 * Engine takes a failed pipeline as fatal ("Fatal error!"), and a game that survives it draws
 * black, so the pipeline is then rebuilt with a fallback, each under the same watchdog:
 *   - UE4's colour-grading LUT fragment shader (CombineLUTs; spirv_gsfold.c recognizes it) is
 *     replaced by a neutral LUT (server/shaders/ue4_lut_standin.frag): no grading, a generic
 *     filmic curve, the picture keeps its content. On the G925 this shader itself was the
 *     trigger (Stray, 2026-10-14): the geometry fold and float_controls2 stripping each timed out
 *     too, and a constant colour whited the screen out;
 *   - otherwise the fragment stage becomes a constant-colour stand-in (last resort);
 *   - opt-in, before those (VKBRIDGE_COMPILE_FALLBACKS=gsfold,fc2): a layer-only pass-through
 *     geometry stage folded into the vertex shader (spirv_gsfold.c), and SPV_KHR_float_controls2
 *     stripped from every stage;
 * if none builds, the call fails. What worked is remembered in <cache dir>/stuck-pipelines (keyed
 * by the stages' SPIR-V, entry points and specialization; " m=<fallback> v=<list version>") and
 * used at once from then on, in later runs too; a line from an older fallback list is tried again
 * (delete the file to retry everything). VKBRIDGE_LAYER_GS_FOLD=1 folds every foldable geometry
 * stage up front. The same caveat as for crashes applies: a lock the driver held while it spun
 * stays held. Since the compile runners (cj_* below) the jump is gone for pipelines: the driver keeps the call on a thread of its
 * own, and only its caller goes on at the limit.
 *
 * A line in that file is a suspect, not a verdict. The watchdog cuts a compile off without knowing
 * whether it would have finished, and a compile can run out of time without being at fault: 29
 * compute pipelines of the G925 tablet's list timed out once and then built in 0.0-2.5 s (a player log),
 * on a list with a real G925 hang beside them. So what draws wrong or not at all is asked of the
 * driver again in later runs, and what the driver builds stops being stuck:
 *   - the constant-colour stand-in (m=2): the real pipeline again with twice, then four times the
 *     limit (one line per try, written first, so a try that hangs is not repeated for ever); built,
 *     it is kept as m=5. The first try of a run that runs out of time ends that run's tries of
 *     these: a true hang costs one interrupt in each of the next two runs, then none;
 *   - a pipeline with no fallback (m=0), asked again once per run: built, a line m=5 t=1 takes it
 *     off the list for good (is_stuck): a later run compiles it as any other, the same limit, the
 *     same fold and LUT checks;
 *   - a shader module (m=0): refused without a word before; the driver is asked again as a compute
 *     pipeline is (t=1..3), with the same m=5 t=1 when it builds, and a refusal now says so.
 * The fallbacks that draw right (m=1, m=3) and the LUT stand-in (m=4, one try, row 113) stay as they
 * were. No new line format: lines of older builds (v=3) take these tries too, and an older build
 * reads these lines as it reads its own.
 */
#define _GNU_SOURCE
#include "spirv_inline.h"
#include "vkb_server.h"
#include "server_emu.h"
#include "spirv_gsfold.h"
#include "spirv_gspass.h"
#include "spirv_caps.h"
#include "spirv_icbdyn.h"
#include "spirv_edit.h"
#include "spirv_tesslevel.h"
#include "spirv_loopopaque.h"
#include "spirv_robustssbo.h"
#include "vkb_wire.h"
#include "server_cores.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <dlfcn.h>
#include <link.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* the no-poison fix: 16 counted crashes (was 3: 99 sessions of 49 player uploads lost a device that way, every later pipeline refused, and
 * Forza Horizon 4 died in 40 of 40; the most counted on one device in any upload was 9) */
#define POISON_AT 16
/* a crash of a compile in flight with the last counted one (not under the device's turn-taking) within this many seconds of it:
 * the same event, not counted again (25 of 39 Forza devices: three crashes 13-360 ms apart, several compiles in flight) */
#define BURST_S 0.5
/* 8 was hit by one game: ULTRAKILL (Unity, Vulkan) had 7 contained in a second over its devices
 * and the 8th took the session down; the server lives in the app, so dying is the worst outcome. */
#define PROCESS_MAX 64
#define MAX_TABLES 4096

/* VKBRIDGE_TEST_CRASH_PIPELINE=1: a pipeline whose stage carries this specialization constant ID
 * makes the guard fault on purpose inside the armed region (tests/crash_contain_check.c). An ID
 * the shader does not use is legal and ignored by drivers, so the marker changes nothing else. */
#define TEST_CRASH_SPEC_ID 0x7E57C0DEu

typedef struct vkb_guard {
    vkb_srv_table *t;
    PFN_vkCreateGraphicsPipelines gfx;
    PFN_vkCreateComputePipelines compute;
    PFN_vkCreateShaderModule module;
    int crashes;
    volatile int poisoned;
    int strikes;        /* contained crashes counted toward POISON_AT (a crash whose retry built is not one) */
    int retried;        /* retries after a contained crash asked on this device (crash_retry_*) */
    volatile int solo;  /* such a retry runs: the device's other pipeline compiles wait before the driver (solo_gate) */
    int tss; /* VKBRIDGE_TESS_STANDIN (default on, =0 off; read at the device's creation): tess_standin from the first contained tess crash */
    volatile int serial; /* VKBRIDGE_COMPILE_SERIAL=1 (a per-game key, read at the device's creation), or the device's first counted
                          * contained crash (serial_auto): one pipeline compile at a time on it */
    int serial_auto;     /* set by strike_add: the first counted crash turned it on */
    uint64_t strike_us;  /* mono time (us) of the last counted crash (BURST_S) */
    pthread_mutex_t serial_mu; /* held around each top-level pipeline create of the device while serial (serial_enter) */
    uint64_t serial_waits; /* creates that found another of the device's in the driver and waited */
    double serial_wait_s;
    int vss; /* VKBRIDGE_VS_STANDIN=1 (a per-game key, read at the device's creation): the vertex stand-in's crash path; 0 (the default): 0a9c1f16's */
    volatile int dying; /* its vkDestroyDevice began (vkb_guard_device_settle): compiles of it fail at once, late ones are let go */
    double limit; /* this device's interrupt (s; < 0: none), chosen at its creation: its game's preset counts */
    int feedback;  /* pipeline creation feedback asked of the driver (cache_feedback) */
    int pvr;       /* Imagination's PowerVR driver (driverID, else vendor 0x1010; VKBRIDGE_TEST_PVR=1 imitates it on the host) */
    uint64_t built, hits; /* pipelines the driver built with feedback; of those, found in the pipeline cache */
    uint64_t hit_ns, miss_ns, hit_max_ns, miss_max_ns; /* the feedback's duration of each (driver time), summed + longest */
    /* memory calls (a player log): the driver's, and the faults contained in them */
    PFN_vkAllocateMemory alloc;
    PFN_vkBindImageMemory bind_img;
    PFN_vkBindImageMemory2 bind_img2;
    PFN_vkBindBufferMemory bind_buf;
    PFN_vkBindBufferMemory2 bind_buf2;
    int mem_crashes;
    /* the driver's vkEndCommandBuffer of a client's replayed command buffer (a player log) */
    PFN_vkEndCommandBuffer end;
    int end_crashes;
    /* compile runners (cj_*): the driver's vkDestroyPipeline beneath the layers (a late pipeline), and the hand-off's cost */
    PFN_vkDestroyPipeline destroy_pipe;
    uint64_t cj_calls, cj_ns_sum, cj_ns_max;
    /* its parts (they sum to cj_ns_sum): the copy and set-up on the caller, the runner's wake (or new thread) up to its driver
     * call, the caller's wake after it; the driver's own time; runners started; calls whose runner ran on a slower or faster
     * core than its caller was on (cpu_capacity; both 0 where the kernel gives none) */
    uint64_t cj_prep_ns, cj_wake_ns, cj_back_ns, cj_drv_ns, cj_new, cj_slower, cj_faster;
    /* cache hits on the calling thread (pcc_try): 1 tried for this device, 0 not (its feature off, or turned off: pcc_off_why);
     * flagged tries, of those answered there, their time on the caller, the slow ones (the driver worked on a flagged call) */
    int pcc;
    char pcc_why[160];
    uint64_t pcc_tries, pcc_hits, pcc_ns, pcc_slow;
    /* the capability check (cap_*): decided at the device's creation */
    uint64_t dkey;    /* the device + driver (vendor, device, driverVersion, name): bad-stages lines are this driver's (bst_*) */
    uint32_t lacks;   /* what the driver lacks of what SPIR-V can ask (spirv_caps.h bits) */
    uint32_t refuse;  /* of those, what a pipeline is refused for */
    uint32_t ndyn;    /* dynamic states the driver gave no entry point to set */
    VkDynamicState dyn[24];
    /* the compute stand-in's pool (sp_*, vkd3d-proton devices only): empty compute pipelines made ahead on a thread of the
     * device's own, on the server's empty pipeline layout, so a stand-in needs no driver call on the calling thread */
    PFN_vkCreatePipelineLayout create_layout;
    PFN_vkDestroyPipelineLayout destroy_layout; /* the driver's, beneath the guard's own hook */
    PFN_vkDestroyShaderModule destroy_mod;      /* the same */
    pthread_mutex_t sp_lock;
    pthread_cond_t sp_cv;
    pthread_t sp_thread;
    int sp_started, sp_stop, sp_busy, sp_want, sp_n, sp_fails;
    VkPipelineLayout sp_layout;
    VkShaderModule sp_module;
    VkPipeline sp_pipe[16];
    uint64_t sp_made, sp_given, sp_inline;
    /* refusals (rf_*, under rf_lock): the driver's VK_ERROR_UNKNOWN answers, each kept RF_KEEP_S with its create's exact key */
    struct {
        uint64_t key;
        double t;
    } rf[16];
    unsigned rf_next;
    uint64_t rf_refused, rf_unkeyed, rf_again, rf_saved;
} vkb_guard;
static int sp_settle(vkb_guard *g, double bound); /* the compute stand-in pool (below) */

#define GUARD_RA 6
typedef struct guard_arm {
    sigjmp_buf jb;
    volatile int sig;
    void *volatile addr;
    volatile int code;        /* si_code of the fault (SEGV_ACCERR 2 for a player log), 0 for the watchdog's interrupt */
    volatile uintptr_t pc;    /* the faulting pc, 0 when unknown */
    volatile int timed_out; /* set by the watchdog before it signals the thread */
    int base;               /* a connection thread's base arm (vkb_guard_serve): any fault no specific arm took */
    volatile unsigned snap; /* set by the handler: the calls in flight at the fault (snap_take), 0 none */
    uintptr_t ra[GUARD_RA];   /* set by the handler: the return addresses of the frame records above the fault, newest first */
    int nra;
    uint64_t t_mono, t_wall; /* set by the handler: CLOCK_MONOTONIC / CLOCK_REALTIME ns at the signal (exit timing line) */
    struct guard_arm *prev;
} guard_arm;

static __thread guard_arm *volatile tls_arm;
static __thread int tls_guard_fail; /* a compute create failed by the guard's doing: a contained crash, a time-out, a listed suspect */
static __thread int tls_variant; /* inside a fallback compile (float_controls2 stripped / stand-in) */
static __thread const uint32_t *tls_fb_code; /* FB_ICB: the rewritten compute code being compiled (=spinicb host test) */
static __thread size_t tls_fb_size;
static vkb_guard *guards[MAX_TABLES];
static int process_crashes;
/* a player log (Maleoon 920): 65 short-lived steamwebhelpers each faulted once in vkGetDeviceQueue over 3.5 min; every
 * fault was contained, but the count only grew, so the 65th ended the server and the session for everyone. Each
 * contained fault is charged to its device (table id); when the device goes (its program destroyed it or ended),
 * its charge leaves the count. PROCESS_MAX now limits faults of programs still running (a storm), not the
 * server's lifetime. A driver lock the fault left held is the memory fault watchdog's to catch, as before. */
static int charged[MAX_TABLES];
static int charge(uint32_t id)
{
    if (id < MAX_TABLES) __atomic_add_fetch(&charged[id], 1, __ATOMIC_RELAXED);
    return __atomic_add_fetch(&process_crashes, 1, __ATOMIC_RELAXED);
}
static int guard_off = -1;
static int test_crash = -1;
/* VKBRIDGE_DRIVER_CRASH_ALONE (default on, =0 off): a pipeline that was the ONLY compile in flight when the driver crashed on a
 * thread of its own is the culprit: its stand-in for good (no try in a later run) and its fragment shader condemned at once.
 * A player log (Street Fighter 6, Mali-G925 r49p1): the run after such a crash gave the pipeline its stand-in, the run after
 * that asked the driver again ('try 2 of 3'), the driver's compiler thread faulted on it again and, when a later compile needed
 * that thread, the server died with every program. A fault there cannot be contained: a wrong try costs the whole session.
 * VKBRIDGE_PARK_END (default on, =0 off): after the driver's compiler thread was stopped (vkb_guard_compiler_park), a program whose
 * own compile then faults in the call (the same log: every later compile of the game faulted at 0x0 / 0x8 within 3 s) is ended
 * with the notice (cap_end_thread) at once instead of running on with broken compiles. A stop with no later fault (Forza Horizon
 * 4: the game plays on with the stand-in) is left alone. */
static int alone_on = 1, park_end_on = 1;
static uint64_t cpark_at_ns; /* (tentative: defined with the compiler park below) */

/* no poisoning: at PROCESS_MAX contained faults of running programs, the running program with the most of them is
 * ENDED (vkb_srv_end_proc: its devices answer as lost, its connections close; killed 5 s later if still there) with a plain-words
 * line in vkbridge-notice.txt, as server_vmawatch.c ends the program that fills the mappings, and containment stays ON for the others
 * (before: containment went off and the next fault killed the server and every client with it). The end runs on a thread of its own
 * (never the crashed call's). The session's own programs (cap_infra) are never ended: for them containment goes off as before. */
static int cap_off;    /* no program to end: containment off past PROCESS_MAX, as before */
static int cap_ending; /* an end in progress (one at a time) */
static int cap_infra(const char *comm)
{
    static const char *const names[] = {"gamescope", "Xwayland", "steam", "kwin", "plasmashell", "mangoapp", "xdg-desktop", "droiddeck"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strncmp(comm, names[i], strlen(names[i]))) return 1;
    return 0;
}
typedef struct cap_end { int pid, faults; char comm[32], appid[24], why[120]; } cap_end;
static void *cap_end_thread(void *arg)
{
    cap_end *e = arg;
    int devs = vkb_srv_end_proc(e->pid, "driver crashes");
    VKB_ERR("driver crashes: ended pid %d (%s, steam%s: %d contained driver faults, %s; %d device(s) stopped: they "
            "answer as lost, the other programs go on); containment stays on",
            e->pid, e->comm, e->appid[0] ? e->appid : "-", e->faults, e->why, devs);
    char dir[600], path[700];
    if (vkb_report_dir(dir, sizeof(dir)) && dir[0]) {
        snprintf(path, sizeof(path), "%s/vkbridge-notice.txt", dir);
        FILE *f = fopen(path, "ae");
        if (f) {
            /* t= as every notice line (server_vmawatch.c): the app's reader keys and shows a line by it */
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            fprintf(f, "pid=%d comm=%s appid=%s t=%.1f kind=ended-driver-crashes text=The game was stopped because the graphics driver kept "
                       "crashing on its shaders.\n", e->pid, e->comm, e->appid[0] ? e->appid : "-", ts.tv_sec + ts.tv_nsec / 1e9);
            fclose(f);
        }
    }
    sleep(5);
    if (kill(e->pid, 0) == 0) {
        VKB_WARN("driver crashes: pid %d still there 5 s after it was ended: killed", e->pid);
        kill(e->pid, SIGKILL);
    }
    free(e);
    __atomic_store_n(&cap_ending, 0, __ATOMIC_RELEASE);
    return NULL;
}
/* Start the end of program pid (proc: its record) on a thread of its own; cap_ending held by the caller (cleared by the thread). 1: started */
static int cap_end_start(const vkb_srv_proc *bp, int pid, int faults, const char *why)
{
    cap_end *e = calloc(1, sizeof *e);
    if (!e) return 0;
    e->pid = pid, e->faults = faults;
    snprintf(e->comm, sizeof e->comm, "%s", bp->comm);
    snprintf(e->why, sizeof e->why, "%s", why);
    if (!vkb_preset_appid(bp, e->appid, sizeof e->appid)) e->appid[0] = 0;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int ok = pthread_create(&th, &at, cap_end_thread, e) == 0;
    pthread_attr_destroy(&at);
    if (!ok) free(e);
    return ok;
}
/* The log's word on the process limit for a contained fault that made the total 'total'; past PROCESS_MAX the first such fault starts
 * the end of the program with the most faults (cap_end_thread). */
static const char *cap_reached(int total)
{
    static const char *off = "; containment now off, the next fault kills the process";
    if (total < PROCESS_MAX) return "";
    if (__atomic_load_n(&cap_off, __ATOMIC_RELAXED)) return off;
    if (__atomic_exchange_n(&cap_ending, 1, __ATOMIC_ACQ_REL)) return "; at the limit: a program is being ended (driver crashes)";
    int pids[64], sums[64], n = 0, best = -1;
    vkb_srv_proc *bp = NULL;
    for (int i = 0; i < MAX_TABLES; i++) {
        int c = __atomic_load_n(&charged[i], __ATOMIC_RELAXED);
        vkb_guard *g = c > 0 ? __atomic_load_n(&guards[i], __ATOMIC_ACQUIRE) : NULL;
        if (!g || !g->t || !g->t->proc || g->t->proc->pid <= 0) continue;
        int j = 0;
        while (j < n && pids[j] != g->t->proc->pid) j++;
        if (j == n) { if (n == 64) continue; pids[n] = g->t->proc->pid, sums[n] = 0, n++; }
        sums[j] += c;
        if (best < 0 || sums[j] > sums[best]) best = j, bp = g->t->proc;
    }
    char why[120];
    snprintf(why, sizeof why, "the most of any program, at the limit of %d contained faults", PROCESS_MAX);
    if (best >= 0 && bp && !cap_infra(bp->comm) && cap_end_start(bp, pids[best], sums[best], why))
        return "; at the limit: the program with the most faults is ended (driver crashes), containment stays on";
    __atomic_store_n(&cap_off, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&cap_ending, 0, __ATOMIC_RELEASE);
    return off;
}

static void guard_env(void)
{
    if (guard_off < 0) {
        const char *s = vkb_srv_env_global("VKBRIDGE_NO_CRASH_GUARD");
        guard_off = s && *s && *s != '0';
        /* =spin: marked pipelines spin instead (compile watchdog); =spinfc2: only until their
         * float_controls2 is stripped (the first fallback then compiles); =slow: they take
         * VKBRIDGE_TEST_SLOW_S (3) seconds, then compile (the compute retry); =gs: every pipeline
         * with a geometry stage faults, marked or not (issue #11's r38p1 beta: server_errata_gs.c); =clip:
         * every pipeline a stage of which reaches the driver with a clip or cull distance built-in or
         * capability faults at 0x40, as Mali's compiler did without shaderClipDistance (ULTRAKILL; No
         * Man's Sky, a player log: 0x18 / 0x40); =worker: a marked pipeline's compile has a thread
         * of the "driver" named "mali-compiler" fault (a read at 0x8 inside libc's strlen: the pc outside the
         * server, as a player log's was in libGLES_mali.so) while the call waits for it, as Mali's compile waits on
         * its compiler worker: the guard cannot contain it (no arm on that thread) and the process dies;
         * =workerself: the same thread faults in the server's own code instead (a server bug, not a compile);
         * =stackjob: a marked pipeline's compile (not its fallback) puts a job record on its own stack, hands it to a
         * "mali-compiler" thread and waits for it for ever, as a Mali compile that never ends; the worker reads the
         * record VKBRIDGE_TEST_JOB_LATE_S (4) seconds later, after the watchdog interrupted the call, and faults in
         * libc (as the driver's worker did) when the record is no longer what the call wrote there;
         * =workerq: ONE "mali-compiler" thread of the "driver" serves every pipeline compile (each call hands it a job
         * and waits for it asleep), and a marked pipeline's job (not its fallback's) makes it fault in libc: a driver
         * that needs its compiler thread for every later compile (Forza Horizon 4 on a Mali-G925 r49p1, a player log:
         * one such thread in the process, SIGSEGV 0x40 on it at the pc the contained compile faults hit);
         * =spinicb: a marked pipeline spins while its code still loads from a uniform-block array by an index (any index: the
         * Lies of P compiler hang on the Mali-G925 r49p1 spun on float-made ones; the guard's FB_ICB rewrites those only);
         * =grow: a marked pipeline's compile allocates fast, as the G925's runaway pre-cache compile did (a player log: +2 GB in 2 s,
         * then Scudo's 'internal map failure' abort): VKBRIDGE_TEST_GROW_MB (100) more every VKBRIDGE_TEST_GROW_EVERY_MS (50),
         * busy between, up to VKBRIDGE_TEST_GROW_MAX_MB (2500), then it frees it all and compiles; VKBRIDGE_TEST_GROW_ABORT_MB=n:
         * abort() once n MB are held; VKBRIDGE_TEST_GROW_BLOCK_KB=n: in n-KB blocks (glibc maps each block above 128 KB on its own:
         * the map count rises); =abort: a marked pipeline's compile aborts at once (host/replayguard_test.sh)
         * =tesslevel: a pipeline whose tessellation control shader reaches the driver reading its tess levels back faults at 0x0,
         * as Mali-G720 r44p1's compiler does (libGLES_mali.so+0x20ff820: a D3D game's hull shaders on a G720 tablet), and a marked
         * pipeline (not a fallback's) faults there too (host/tessstandin_test.sh);
         * =race: a marked pipeline's compile (not a fallback's) takes 300 ms, and one that begins while another marked compile is
         * in flight faults at 0x40 at once: the Mali-G925 r49p1 compiler crash of Forza Horizon 4 (a player log: three
         * SIGSEGV 0x40 at libGLES_mali.so+0x1f16be8, each with two compiles in flight; host/fh4retry_test.sh);
         * =vshash: every graphics pipeline whose vertex stage's code hash is in VKBRIDGE_TEST_CRASH_VS (hex, comma-separated) faults at
         * 0x40 after VKBRIDGE_TEST_CRASH_VS_MS (30) ms, whatever its other stages, the guard's stand-ins included, as Forza Horizon 4's two
         * vertex shaders did on the Mali-G925 r49p1 (player logs: the constant-colour stand-in crashed too);
         * a marked pipeline takes 300 ms (a neighbour in flight); host/vsstandin_test.sh
         * =racebreak: =race, and after its first fault the driver stays broken: every later compile of any pipeline (the guard's
         * stand-ins and retries included) faults at 0x40, as in Forza Horizon 4's 0.5.7 player logs on the Mali-G925 r49p1 (the
         * constant-colour stand-in with a stand-in vertex shader crashed alone, ms after the first fault; host/fh4serial_test.sh)
         * =burst: =race, and the marked compile in flight when its neighbour faulted faults too at the end of its 300 ms: one moment
         * of the driver that takes every compile then inside it (25 of 39 Forza Horizon 4 devices in 0.5.5/0.5.7 player logs on the
         * Mali-G925 r49p1: three crashes 13-360 ms apart, several compiles in flight; host/nopoison_test.sh)
         * =fbstage: every create (not only marked ones) with a VkPipelineCreationFeedbackCreateInfo chained writes a feedback for
         * each of its stages (1 for compute, stageCount for graphics) through pPipelineStageCreationFeedbacks, whatever
         * pipelineStageCreationFeedbackCount says: the Mali-G720 r44p1 (X820, NMS, 12-05) SIGSEGV at address 0 in
         * vkCreateComputePipelines with VKBRIDGE_CACHE_FEEDBACK=1, whose structure had count 0 and a NULL array;
         * host/fbstages_test.sh;
         * =spinloop: a marked compute pipeline spins while its code still has a loop-exit test with a literal bound >= 17 (PowerVR's
         * compiler on a 32-step probe loop; the guard's FB_OPAQUE_LOOP makes those bounds opaque). With VKBRIDGE_TEST_PVR=1 the
         * device counts as PowerVR's driver (the retry's rewrite is for that driver only)
         * =spinguard: every pipeline with a stage whose code holds a read guard of robust_ssbo's (its OpModuleProcessed mark and a
         * select it added) spins: the Mali-G925 r49p1's compiler on four compute shaders of Resident Evil 4, which build without the
         * guard (host/guardfallback_test.sh) */
        s = getenv("VKBRIDGE_TEST_CRASH_PIPELINE");
        test_crash = s && *s && *s != '0' ? (!strcmp(s, "spin") ? 2 : !strcmp(s, "spinfc2") ? 3 : !strcmp(s, "slow") ? 4 : !strcmp(s, "gs") ? 5 : !strcmp(s, "clip") ? 6 : !strcmp(s, "worker") ? 7 : !strcmp(s, "workerself") ? 8 : !strcmp(s, "stackjob") ? 9 : !strcmp(s, "workerq") ? 10 : !strcmp(s, "opt") ? 11 : !strcmp(s, "spinicb") ? 12 : !strcmp(s, "grow") ? 13 : !strcmp(s, "abort") ? 14 : !strcmp(s, "tesslevel") ? 15 : !strcmp(s, "race") ? 16 : !strcmp(s, "vshash") ? 17 : !strcmp(s, "abortcall") ? 18 : !strcmp(s, "abortworker") ? 19 : !strcmp(s, "abortlibc") ? 20 : !strcmp(s, "abortassert") ? 21 : !strcmp(s, "racebreak") ? 22 : !strcmp(s, "fbstage") ? 23 : !strcmp(s, "spinloop") ? 24 : !strcmp(s, "spincall") ? 25 : !strcmp(s, "burst") ? 26 : !strcmp(s, "workerbreak") ? 27 : !strcmp(s, "spinguard") ? 28 : 1) : 0;
        if (guard_off) VKB_INFO("driver crash containment off (VKBRIDGE_NO_CRASH_GUARD)");
        if (test_crash) VKB_WARN("VKBRIDGE_TEST_CRASH_PIPELINE: marked pipelines fault on purpose");
    }
}

static unsigned snap_take(void);
static int snap_text(char *buf, size_t cap, unsigned snap);

/* From the crash handler; async-signal-safe up to the jump (TLS reads, plain stores, the copy of the calls in
 * flight). Returns only when the faulting thread is not inside a guarded call. */
/* In the handler: the return addresses of the frame records above the fault (the caller of the faulting function: the
 * contained line alone gave only the pc, and a function with two callers - PowerVR's GrabScissorDepthBiasBuffers, a player log
 * and the 11-13 Pixel run - could not be told apart). Plain loads of the thread's own stack only: a record is followed
 * while it lies above the stack pointer, within 1 MB of it, aligned, and the next one is higher (no read outside the
 * stack the thread is running on). Pointer-authentication bits are stripped (Android arm64: 39-bit addresses). */
static int fault_ras(void *ucv, uintptr_t *ra, int max)
{
    int n = 0;
#if defined(__aarch64__) || (defined(__x86_64__) && defined(REG_RBP))
    if (!ucv) return 0;
    const ucontext_t *uc = ucv;
#if defined(__aarch64__)
    uintptr_t fp = (uintptr_t)uc->uc_mcontext.regs[29], sp = (uintptr_t)uc->uc_mcontext.sp;
#else
    uintptr_t fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP], sp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
#endif
    while (n < max && fp >= sp && fp - sp < (1u << 20) && !(fp & 7)) {
        uintptr_t next = ((const uintptr_t *)fp)[0], r = ((const uintptr_t *)fp)[1];
#if defined(__aarch64__) && defined(__ANDROID__)
        r &= 0x7fffffffffull;
#endif
        if (!r) break;
        ra[n++] = r;
        if (next <= fp) break;
        fp = next;
    }
#else
    (void)ucv;
    (void)ra;
    (void)max;
#endif
    return n;
}

void vkb_guard_fault(int sig, void *addr, int code, uintptr_t pc, void *uc)
{
    guard_arm *a = tls_arm;
    if (!a) return;
    /* the base arm stops containing past the process limit, as the specific ones do (armable) */
    if (a->base && (guard_off || (__atomic_load_n(&cap_off, __ATOMIC_RELAXED) &&
                                  __atomic_load_n(&process_crashes, __ATOMIC_RELAXED) >= PROCESS_MAX))) return;
    tls_arm = a->prev;
    a->sig = sig;
    a->addr = addr;
    a->code = code;
    a->pc = pc;
    a->snap = snap_take();
    a->nra = fault_ras(uc, a->ra, GUARD_RA);
    struct timespec tm, tw; /* clock_gettime is async-signal-safe: the signal's own time, the account below comes 30-95 ms later */
    a->t_mono = clock_gettime(CLOCK_MONOTONIC, &tm) ? 0 : (uint64_t)tm.tv_sec * 1000000000ull + (uint64_t)tm.tv_nsec;
    a->t_wall = clock_gettime(CLOCK_REALTIME, &tw) ? 0 : (uint64_t)tw.tv_sec * 1000000000ull + (uint64_t)tw.tv_nsec;
    siglongjmp(a->jb, 1);
}

/*
 * After a contained fault (not the watchdog's interrupt): what the uncontained crash line says, which
 * the CONTAINED line alone did not (t12-t15: the next RE7/RE8 log would have carried only "signal 11
 * (address ..)" and could not tell which hypothesis of a player log holds): the fault's code and pc as
 * library + offset (the same driver site, libGLES_mali.so+0xa177bc, or another), what the address lies in
 * (/proc/self/maps: scudo's reservation, /dev/mali0, a dma-buf, nothing), the call's arguments (the
 * allocation's path and dma-buf, the bind's image and memory) and the other programs' calls in flight
 * (an import or a destroy racing it). Runs after the jump, in the thread's own context: the calls in flight
 * AT the fault are the handler's copy (snap_take); the list made here, later, is printed after it as
 * "after recovery" (GAP1-SNAP: the only list until then, it named calls that began after the fault).
 */
static void fault_detail(const char *call, const guard_arm *a)
{
    if (a->timed_out || (!a->code && !a->pc)) return;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; /* vkb_crashctx_where has static buffers */
    static char buf[4096];
    pthread_mutex_lock(&lock);
    /* VKBRIDGE_TEST_FAULT_LATE_MS=<ms> (host/faultsnap_test.sh): this account waits that long first, as on the phone,
     * where dladdr, /proc/self/maps and the call's description took 22-30 ms (a player log) */
    static int late_ms = -1;
    if (late_ms < 0) {
        const char *s = getenv("VKBRIDGE_TEST_FAULT_LATE_MS");
        late_ms = s && *s ? atoi(s) : 0;
    }
    if (late_ms > 0) {
        struct timespec ts = {late_ms / 1000, (long)(late_ms % 1000) * 1000000L};
        while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
    }
    Dl_info di;
    memset(&di, 0, sizeof(di));
    int found = a->pc && dladdr((void *)a->pc, &di) && di.dli_fname;
    const char *lib = found ? strrchr(di.dli_fname, '/') : NULL;
    int n = snprintf(buf, sizeof(buf), "vkbridge-server E   fault: code %d%s, pc %p (%s+0x%lx)\n", a->code,
                     a->sig == SIGSEGV && a->code == SEGV_ACCERR ? " (SEGV_ACCERR)" : a->sig == SIGSEGV && a->code == SEGV_MAPERR ? " (SEGV_MAPERR)" : "",
                     (void *)a->pc, found ? (lib ? lib + 1 : di.dli_fname) : "?", found ? (unsigned long)(a->pc - (uintptr_t)di.dli_fbase) : 0ul);
    for (int i = 0; i < a->nra && n > 0 && n < (int)sizeof(buf) - 120; i++) {
        Dl_info ri;
        memset(&ri, 0, sizeof(ri));
        int rf = dladdr((void *)a->ra[i], &ri) && ri.dli_fname;
        const char *rl = rf ? strrchr(ri.dli_fname, '/') : NULL;
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%s%s+0x%lx%s", i ? " <- " : "vkbridge-server E   called from (frame records, newest first): ",
                      rf ? (rl ? rl + 1 : ri.dli_fname) : "?", rf ? (unsigned long)(a->ra[i] - (uintptr_t)ri.dli_fbase) : (unsigned long)a->ra[i],
                      i == a->nra - 1 ? "\n" : "");
    }
    if (n > 0 && n < (int)sizeof(buf) - 1) n += vkb_crashctx_where(buf + n, sizeof(buf) - (size_t)n, a->addr);
    if (n > 0 && n < (int)sizeof(buf) - 1) n += vkb_crashctx_describe(buf + n, sizeof(buf) - (size_t)n, call);
    if (n > 0 && n < (int)sizeof(buf) - 1) n += snap_text(buf + n, sizeof(buf) - (size_t)n, a->snap);
    /* and again now, after the jump and the account above (on the phone 22-30 ms after the fault: a player log): calls that
     * began after the fault are among these, so this list alone never shows what ran at the fault */
    if (n > 0 && n < (int)sizeof(buf) - 1) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, "vkbridge-server E   calls in flight after recovery: ");
        int m = n > 0 && n < (int)sizeof(buf) - 1 ? vkb_srv_crash_others(buf + n, sizeof(buf) - (size_t)n) : 0;
        if (!m && n > 0 && n < (int)sizeof(buf) - 1) m = snprintf(buf + n, sizeof(buf) - (size_t)n, "none");
        n += m;
    }
    if (n < 0) n = 0;
    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
    buf[n] = 0;
    /* one log line per line of the crash handler's text, without its "vkbridge-server E " lead */
    for (char *l = buf; *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        const char *body = !strncmp(l, "vkbridge-server E ", 18) ? l + 18 : l;
        if (*body) VKB_ERR("%s", body);
        if (!e) break;
        l = e + 1;
    }
    pthread_mutex_unlock(&lock);
}

static vkb_guard *find(VkDevice device)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->device == device && t->id < MAX_TABLES && guards[t->id]) return guards[t->id];
    for (int i = 0; i < MAX_TABLES; i++) {
        vkb_guard *g = __atomic_load_n(&guards[i], __ATOMIC_ACQUIRE);
        if (g && g->t->device == device) return g;
    }
    return NULL;
}

static int armable(void)
{
    return !guard_off && (!__atomic_load_n(&cap_off, __ATOMIC_RELAXED) || __atomic_load_n(&process_crashes, __ATOMIC_RELAXED) < PROCESS_MAX);
}

/* After the jump: count, poison, say loudly what died. defer: the pipeline is asked again alone (crash_retry_may), and this
 * crash counts toward the poisoning only if that retry does not build it (crash_retry_strike) */
__thread int vkb_bg_compile; /* a recipe replay's compile on this thread (vkb_server.h) */
__thread int vkb_bg_crashed;
/* one program create of one graphics pipeline is one event toward POISON_AT, whatever it takes: its crash, its retry alone, its
 * stand-in, the stand-in with a stand-in vertex shader (a player log, Forza Horizon 4 on a Mali-G925 r49p1: a stuck-list try and the
 * stand-ins of two pipelines crashed three times in 0.36 s and poisoned the device). tls_strike_id: set by gfx_guarded for its call
 * of one pipeline (0: none, or several pipelines in one call: each crash counts as before); tls_struck: that call has its strike.
 * The same pipeline asked again in ANOTHER create is another event (a driver that keeps crashing on it is still stopped). */
static __thread uint64_t tls_strike_id;
static __thread int tls_struck;
/* a tessellation pipeline's contained crash with VKBRIDGE_TESS_STANDIN on (tess_crash): held, not counted toward POISON_AT,
 * until its stand-in is known: built, it never counts (the game gets a pipeline); not built, it counts then. */
static __thread int tls_tess_hold, tls_tess_held;

static double mono_s(void);
static __thread int tls_serial; /* this thread holds its device's turn (serial_enter) */
/* One crash toward POISON_AT, unless this thread's create already had one counted (*dup = 1) or the compile was in flight with the
 * last counted one, outside the device's turn-taking, within BURST_S of it (*dup = 2: the same moment of the driver). The strikes
 * after it (alone: a crash of a compile that ran alone, never part of a burst). The first counted crash makes the device compile one pipeline at a time from then on (g->serial; *serial_now = 1). */
static int strike_add(vkb_guard *g, int *dup, int *serial_now, int alone)
{
    *serial_now = 0;
    *dup = g->vss && tls_strike_id && tls_struck; /* switch off: every crash counts, as before */
    if (tls_strike_id) tls_struck = 1;
    uint64_t now = (uint64_t)(mono_s() * 1e6), last = __atomic_load_n(&g->strike_us, __ATOMIC_ACQUIRE);
    if (!*dup && !alone && !tls_serial && last && now - last < (uint64_t)(BURST_S * 1e6)) *dup = 2;
    int s = *dup ? __atomic_load_n(&g->strikes, __ATOMIC_RELAXED) : __atomic_add_fetch(&g->strikes, 1, __ATOMIC_RELAXED);
    if (!*dup) __atomic_store_n(&g->strike_us, now ? now : 1, __ATOMIC_RELEASE);
    if (s >= 1 && !__atomic_load_n(&g->serial, __ATOMIC_ACQUIRE) && !__atomic_exchange_n(&g->serial_auto, 1, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&g->serial, 1, __ATOMIC_RELEASE);
        *serial_now = 1;
    }
    /* no poisoning (POISON_AT): a device never stops asking the driver; crash_list makes each pipeline crash at most
     * once a run, and the process cap (PROCESS_MAX) ends the one program that keeps crashing (cap_reached) */
    return s;
}

static void mem_watch_start(void);
static const char *mem_fault_call; /* the last contained memory fault (or driver abort), for the stall watchdog's lines */
static uint32_t mem_fault_dev;
static __thread unsigned tls_contained; /* contained crashes on this thread (a call's own: compared before and after it) */
static __thread const uint64_t *tls_gkey; /* that pipeline's stuck-list key (gfx_guarded's, n == 1), tls_gnkey stages */
static __thread uint32_t tls_gnkey;
static void park_end_check(vkb_guard *g, int mine);
static void contained(vkb_guard *g, const char *call, const guard_arm *a, int defer)
{
    tls_contained++;
    int mine = __atomic_add_fetch(&g->crashes, 1, __ATOMIC_RELAXED);
    int total = charge(g->t->id);
    /* a recipe replay's compile: its crash never counts toward poisoning the game's device; the replay stops on it */
    if (vkb_bg_compile) vkb_bg_crashed = 1;
    int dup = 0, sernow = 0;
    int hold = !defer && tls_tess_hold && !vkb_bg_compile;
    if (hold) tls_tess_held = 1;
    int strikes = defer || hold || vkb_bg_compile ? __atomic_load_n(&g->strikes, __ATOMIC_RELAXED) : strike_add(g, &dup, &sernow, 0);
    char pk[40] = "";
    if (tls_strike_id) snprintf(pk, sizeof(pk), ", pipeline h-%016llx", (unsigned long long)tls_strike_id);
    VKB_ERR("CONTAINED driver crash: signal %d (address %p) in %s on device %u%s - %s, the session lives "
            "(%d on this device, %d in the process; %d counted on the device%s%s%s%s)",
            a->sig, a->addr, call, g->t->id, pk, defer ? "asked again alone" : "the call fails", mine, total, strikes,
            defer ? ", this one not counted unless its retry fails" : hold ? ", this one not counted unless its tessellation stand-in fails" : "",
            dup == 2 ? ", a compile in flight with the last counted one: not counted again"
                     : dup ? ", the same pipeline as a crash already counted: not counted again" : "",
            g->poisoned ? "; device poisoned: no more pipelines from the driver on it (they fail, -3)" : "",
            cap_reached(total));
    if (sernow)
        VKB_WARN("device %u: a contained compile crash: one pipeline compile at a time on this device from now on (the others wait before "
                 "the driver; a crash of one in flight with it counts once)", g->t->id);
    fault_detail(call, a);
    VKB_ERR("  driver locks held at the fault stay held: a hang in a later driver call would be this crash's doing");
    park_end_check(g, mine);
    if (a->sig == SIGABRT) {
        /* the driver's own abort (vkb_guard_driver_abort): its words, then the stall rule for the locks it held */
        char m[700];
        int k = vkb_crashctx_abort_message(m, sizeof(m));
        if (k > 0 && k < (int)sizeof(m)) {
            m[k] = 0;
            char *t = strstr(m, "abort message");
            char *nl = t ? strchr(t, '\n') : NULL;
            if (nl) *nl = 0;
            if (t && !strstr(t, "abort message: none")) VKB_ERR("  %s", t);
        }
        mem_fault_call = call;
        mem_fault_dev = g->t->id;
        mem_watch_start();
    }
    /* after the account: the lines right below CONTAINED stay its detail (tests and readers take them so) */
    vkb_exit_times_at_fault(a->t_mono, a->t_wall, g->t->id, g->t->proc ? g->t->proc->pid : 0, g->t->proc ? g->t->proc->comm : NULL);
}

static void log_stage(const VkPipelineShaderStageCreateInfo *s, uint32_t i, uint32_t n)
{
    VKB_ERR("  pipeline %u/%u stage 0x%x: module %llx, entry %s%s", i, n, (unsigned)s->stage, (unsigned long long)(uintptr_t)s->module,
            s->pName ? s->pName : "(null)",
            vkb_emu_dumping() ? " (its SPIR-V: dump-spirv/*-<module>.spv)" : "");
}

static int marked(const VkPipelineShaderStageCreateInfo *s)
{
    const VkSpecializationInfo *si = s->pSpecializationInfo;
    for (uint32_t i = 0; si && si->pMapEntries && i < si->mapEntryCount; i++)
        if (si->pMapEntries[i].constantID == TEST_CRASH_SPEC_ID) return 1;
    return 0;
}

/* Also when containment is off: the test then sees the process die as before. */
static double mono_s(void);
static uint64_t code_hash(const VkPipelineShaderStageCreateInfo *st);

/* =tesslevel: a TCS that loads any of its outputs back (an access chain on an Output variable, or the variable): the shape the
 * G720 r44p1 compiler crash was reduced to on the device (arithmetic on an output read back, per-vertex or patch) */
static int test_tcs_reads_outputs(const uint32_t *code, size_t size)
{
    spv_mod m;
    if (spv_parse(&m, code, size) < 0 || spv_execution_model(&m) != SpvExecutionModelTessellationControl) {
        spv_free(&m);
        return 0;
    }
    uint32_t bound = m.header[3];
    unsigned char *out = calloc(bound ? bound : 1, 1);
    int r = 0;
    for (uint32_t i = 0; out && i < m.count && !r; i++) {
        const spv_inst *in = &m.ins[i];
        if (in->op == SpvOpVariable && in->n >= 4 && in->w[2] == SpvStorageClassOutput && in->w[1] < bound) out[in->w[1]] = 1;
        if ((in->op == SpvOpAccessChain || in->op == SpvOpInBoundsAccessChain) && in->n >= 4 && in->w[2] < bound && in->w[1] < bound && out[in->w[2]])
            out[in->w[1]] = 1;
        if (in->op == SpvOpLoad && in->n >= 4 && in->w[2] < bound && out[in->w[2]]) r = 1;
    }
    free(out);
    spv_free(&m);
    return r;
}

/* =vshash: a vertex stage whose code hash VKBRIDGE_TEST_CRASH_VS lists */
static int test_vs_listed(const VkPipelineShaderStageCreateInfo *s)
{
    static uint64_t list[8];
    static int nlist = -1;
    if (test_crash != 17 || s->stage != VK_SHADER_STAGE_VERTEX_BIT) return 0;
    if (__atomic_load_n(&nlist, __ATOMIC_ACQUIRE) < 0) {
        const char *e = getenv("VKBRIDGE_TEST_CRASH_VS");
        int n = 0;
        for (const char *p = e; p && *p && n < 8;) {
            char *end;
            unsigned long long v = strtoull(p, &end, 16);
            if (end == p) break;
            list[n++] = v;
            p = *end == ',' ? end + 1 : end;
        }
        __atomic_store_n(&nlist, n, __ATOMIC_RELEASE);
    }
    uint64_t h = code_hash(s);
    for (int i = 0; h && i < nlist; i++)
        if (list[i] == h) return 1;
    return 0;
}

static uint32_t stage_needs(const VkPipelineShaderStageCreateInfo *st);
static uint32_t *test_stage_code(const VkPipelineShaderStageCreateInfo *st, size_t *size, int *owned);

/* =worker / =workerself: the "driver's" compiler thread that faults while the call waits for it */
static void *worker_fault_main(void *self)
{
    pthread_setname_np(pthread_self(), "mali-compiler");
    if (self) *(volatile int *)(uintptr_t)0x8 = 1; /* in the server's own code */
    size_t (*volatile sl)(const char *) = (size_t (*)(const char *))dlsym(RTLD_DEFAULT, "strlen");
    if (sl) sl((const char *)(uintptr_t)0x8); /* in libc: outside the server, as in the driver */
    return NULL;
}

/* =abortcall/=abortworker/=abortlibc/=abortassert: the stand-in driver library VKBRIDGE_TEST_FAKE_DRIVER names (tests/fakemali_drv.c)
 * makes the call, so abort()'s caller is a real module; without it the hook's own code calls abort() */
static void test_fake_drv(const char *fn)
{
    const char *path = getenv("VKBRIDGE_TEST_FAKE_DRIVER");
    void *h = path && *path ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL;
    void (*f)(int) = h ? (void (*)(int))dlsym(h, fn) : NULL;
    if (!f) {
        VKB_WARN("test: no stand-in driver (%s): aborting from the hook itself", path && *path ? dlerror() : "VKBRIDGE_TEST_FAKE_DRIVER unset");
        abort();
    }
    f(0);
}

/* =abortworker: a thread named as Arm's compiler worker calls the stand-in driver's assertion */
static void *worker_abort_main(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "mali-compiler");
    test_fake_drv("fm_assert");
    return NULL;
}

/* =abortcall with VKBRIDGE_TEST_ABORT_LOCK=1: a driver lock taken before the abort stays held after it (the jump never unlocks it);
 * vkDestroyDevice (vkb_guard_device_destroy) takes it then, as a later driver call would */
static pthread_mutex_t test_abort_lock = PTHREAD_MUTEX_INITIALIZER;
static int test_abort_locked;

/* =stackjob: the job record a compile leaves on its own stack for the driver's compiler thread */
#define SJ_WORDS 512
typedef struct sj_job {
    uint64_t id;
    uint64_t pat[SJ_WORDS];
    void (*done)(struct sj_job *);
    volatile int finished;
} sj_job;
typedef struct sj_arg {
    sj_job *job;
    uint64_t id;
    double late;
    uint32_t dev;     /* the call's device (table id), MAX_TABLES when none */
    unsigned dev_gen; /* its teardown count when the job was handed over */
} sj_arg;
static uint64_t sj_seq;
/* =stackjob: each device's teardowns (vkb_guard_device_destroy), so the worker sees its device torn down under its job */
static unsigned sj_dev_gen[MAX_TABLES];

static void sj_done(sj_job *j)
{
    j->finished = 1;
    VKB_WARN("test: the compiler thread finished job %llu; its record on the calling thread's stack was intact", (unsigned long long)j->id);
}

static void *sj_worker(void *p)
{
    sj_arg a = *(sj_arg *)p;
    free(p);
    pthread_setname_np(pthread_self(), "mali-compiler");
    double until = mono_s() + a.late;
    while (mono_s() < until) {
        struct timespec ts = {0, 50 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    if (a.dev < MAX_TABLES && __atomic_load_n(&sj_dev_gen[a.dev], __ATOMIC_ACQUIRE) != a.dev_gen) {
        VKB_ERR("test: the device of the compiler thread's job %llu was torn down while its compile was still in the driver: faulting as the driver did",
                (unsigned long long)a.id);
        size_t (*volatile sl)(const char *) = (size_t (*)(const char *))dlsym(RTLD_DEFAULT, "strlen");
        if (sl) sl((const char *)(uintptr_t)0x8); /* in libc: outside the server, as in the driver */
        return NULL;
    }
    volatile sj_job *j = a.job;
    unsigned bad = j->id != a.id;
    for (unsigned i = 0; i < SJ_WORDS; i++) bad += j->pat[i] != (a.id * 0x9E3779B97F4A7C15ull ^ i);
    if (bad) {
        VKB_ERR("test: the compiler thread's job %llu record on the interrupted call's stack was overwritten (%u of %u words): faulting as the driver did",
                (unsigned long long)a.id, bad, SJ_WORDS + 1);
        size_t (*volatile sl)(const char *) = (size_t (*)(const char *))dlsym(RTLD_DEFAULT, "strlen");
        if (sl) sl((const char *)(uintptr_t)0x8); /* in libc: outside the server, as in the driver */
        return NULL;
    }
    a.job->done(a.job);
    return NULL;
}

__attribute__((noinline)) static void sj_compile(void)
{
    sj_job j;
    uint64_t id = __atomic_add_fetch(&sj_seq, 1, __ATOMIC_RELAXED);
    j.id = id;
    for (unsigned i = 0; i < SJ_WORDS; i++) j.pat[i] = id * 0x9E3779B97F4A7C15ull ^ i;
    j.done = sj_done;
    j.finished = 0;
    sj_arg *a = malloc(sizeof(*a));
    if (!a) return;
    const char *v = getenv("VKBRIDGE_TEST_JOB_LATE_S");
    a->job = &j;
    a->id = id;
    a->late = v && *v ? atof(v) : 4.0;
    vkb_srv_table *ct = vkb_srv_current_table();
    a->dev = ct && ct->id < MAX_TABLES ? ct->id : MAX_TABLES;
    a->dev_gen = a->dev < MAX_TABLES ? __atomic_load_n(&sj_dev_gen[a->dev], __ATOMIC_ACQUIRE) : 0;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, sj_worker, a) != 0) {
        free(a);
        pthread_attr_destroy(&at);
        return;
    }
    pthread_attr_destroy(&at);
    VKB_WARN("test: a compile hands job %llu to the driver's compiler thread and waits for it (the record on this thread's stack) in a %s call",
             (unsigned long long)id, tls_arm ? "guarded" : "UNGUARDED");
    /* VKBRIDGE_TEST_JOB_SPIN=1: it keeps spinning after the worker's read too (a compile that spins on the calling thread for ever) */
    const char *sp = getenv("VKBRIDGE_TEST_JOB_SPIN");
    int forever = sp && *sp == '1';
    /* VKBRIDGE_TEST_JOB_SLEEP=1: it waits asleep instead (as a Mali compile's caller waits on its "mali-compiler" thread: no CPU) */
    const char *sl = getenv("VKBRIDGE_TEST_JOB_SLEEP");
    if (!forever && sl && *sl == '1') {
        while (!__atomic_load_n(&j.finished, __ATOMIC_ACQUIRE)) {
            struct timespec ts = {0, 5 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
        return;
    }
    while (forever || !j.finished) __asm__ __volatile__("" ::: "memory"); /* a compile that never ends: the watchdog interrupts it */
}

/* =workerq: the one compiler thread of the imitated driver and its job queue (one job at a time) */
static pthread_mutex_t wq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wq_cv = PTHREAD_COND_INITIALIZER;
static unsigned wq_asked, wq_done;
static int wq_bad[64]; /* by job number % 64: the job faults */
static void *wq_worker(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "mali-compiler");
    pthread_mutex_lock(&wq_lock);
    for (;;) {
        while (wq_done == wq_asked) pthread_cond_wait(&wq_cv, &wq_lock);
        unsigned job = wq_done + 1;
        int bad = wq_bad[job % 64];
        pthread_mutex_unlock(&wq_lock);
        if (bad) {
            size_t (*volatile sl)(const char *) = (size_t (*)(const char *))dlsym(RTLD_DEFAULT, "strlen");
            if (sl) sl((const char *)(uintptr_t)0x8); /* in libc: outside the server, as in the driver */
        }
        pthread_mutex_lock(&wq_lock);
        wq_done = job;
        pthread_cond_broadcast(&wq_cv);
    }
    return NULL;
}
static void wq_compile(int bad)
{
    static int started;
    pthread_mutex_lock(&wq_lock);
    if (!started) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        started = pthread_create(&th, &at, wq_worker, NULL) == 0;
        pthread_attr_destroy(&at);
    }
    unsigned job = ++wq_asked;
    wq_bad[job % 64] = bad;
    pthread_cond_broadcast(&wq_cv);
    if (bad) VKB_WARN("test: job %u for the driver's one compiler thread faults on purpose (in libc) in a %s call", job, tls_arm ? "guarded" : "UNGUARDED");
    while (wq_done < job) pthread_cond_wait(&wq_cv, &wq_lock); /* asleep, as a Mali compile's caller waits on its compiler thread */
    pthread_mutex_unlock(&wq_lock);
}

/* VKBRIDGE_TEST_CRASH_PIPELINE=opt: a marked COMPUTE pipeline faults only when built with optimisation (family E step 2's
 * later-run try without it builds); the callers below skip the fault for a create carrying DISABLE_OPTIMIZATION */
static int test_noopt_spared(VkPipelineCreateFlags f)
{
    return test_crash == 11 && (f & VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT);
}

static long test_envl(const char *k, long d)
{
    const char *v = getenv(k);
    return v && *v ? atol(v) : d;
}

/* =grow (above): the memory is written (resident), kept in a list until the end, and freed when the compile goes on */
static __thread void *test_grow_head; /* per thread: two growing compiles do not share it */
static void test_grow(void)
{
    long step = test_envl("VKBRIDGE_TEST_GROW_MB", 100), every = test_envl("VKBRIDGE_TEST_GROW_EVERY_MS", 50);
    long max = test_envl("VKBRIDGE_TEST_GROW_MAX_MB", 2500), ab = test_envl("VKBRIDGE_TEST_GROW_ABORT_MB", 0), blk = test_envl("VKBRIDGE_TEST_GROW_BLOCK_KB", 0);
    size_t per = (size_t)(step > 0 ? step : 1) << 20, bsz = blk > 0 ? (size_t)blk << 10 : per;
    VKB_WARN("test: growing on purpose in a %s call (%ld MB every %ld ms up to %ld MB%s, %zu KB blocks)", tls_arm ? "guarded" : "UNGUARDED", step,
             every, max, ab > 0 ? ", then abort" : "", bsz >> 10);
    long held = 0;
    double next = mono_s();
    while (held < max) {
        if (mono_s() < next) continue; /* busy on this thread, as a compiling driver */
        for (size_t done = 0; done < per; done += bsz) {
            char *p = malloc(bsz);
            if (!p) break;
            /* written by this code, not libc's memset: a driver's compile touches what it allocated in its own code, and the
             * time inside libc is then malloc's alone (the stop's deferral, cj_park_here) */
            for (size_t o = 0; o < bsz; o += 4096) ((volatile char *)p)[o] = 0x5a;
            *(void **)p = test_grow_head;
            test_grow_head = p;
        }
        held += step;
        if (ab > 0 && held >= ab) {
            VKB_WARN("test: %ld MB held: aborting on purpose (as Scudo's internal map failure)", held);
            abort();
        }
        next += every / 1000.0;
    }
    while (test_grow_head) {
        void *p = test_grow_head;
        test_grow_head = *(void **)p;
        free(p);
    }
}
static uint32_t *stage_code(const VkPipelineShaderStageCreateInfo *st, uint64_t h, size_t *size, int *owned);

/* =fbstage (above): n create infos of isize bytes each; inside the guarded region, as the driver's own write */
static void test_fbstage(const void *infos, uint32_t n, size_t isize, int compute)
{
    if (test_crash != 23 || !infos) return;
    for (uint32_t i = 0; i < n; i++) {
        const VkBaseInStructure *ci = (const VkBaseInStructure *)((const char *)infos + (size_t)i * isize);
        for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
            if (b->sType != VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) continue;
            const VkPipelineCreationFeedbackCreateInfo *f = (const VkPipelineCreationFeedbackCreateInfo *)b;
            uint32_t nst = compute ? 1 : ((const VkGraphicsPipelineCreateInfo *)ci)->stageCount;
            for (uint32_t k = 0; k < nst; k++) ((volatile VkPipelineCreationFeedback *)f->pPipelineStageCreationFeedbacks)[k].flags = 0;
            break;
        }
    }
}

/* VKBRIDGE_TEST_FAULT_EVERY=N (the cache dir's env file, read at a device's creation; off unless set; the no-poison fix's device check of the
 * no-poison rule on a game that never crashes the driver): a program's own graphics pipeline whose stages' code hashes, xored, are 0
 * modulo N faults at 0x40 in the guarded call, every time it reaches the driver (its retry alone too, as a shader the compiler
 * cannot take); the guard's stand-ins (fallback compiles) never do. About 1 in N distinct pipelines. */
static int test_every;
/* Faults this switch makes are not the driver's: none goes into the cache's bad-stages file (a test row on an X826B left six
 * Elden Ring fragment shaders on file, drawn with the constant-colour stand-in in every later run: white hair). In the run
 * itself the guard acts as before. */
static int bst_keep_on_file(void)
{
    return __atomic_load_n(&test_every, __ATOMIC_RELAXED) <= 0;
}
static void test_fault(const VkPipelineShaderStageCreateInfo *stages, uint32_t n, size_t stride)
{
    int te = __atomic_load_n(&test_every, __ATOMIC_RELAXED);
    if (te > 0 && n >= 2 && stride == sizeof(VkPipelineShaderStageCreateInfo) && !tls_variant && !vkb_bg_compile) {
        uint64_t x = 0;
        for (uint32_t i = 0; i < n; i++) x ^= code_hash(&stages[i]);
        if (x % (uint64_t)te == 0) {
            VKB_WARN("test: VKBRIDGE_TEST_FAULT_EVERY=%d picked this pipeline (h-%016llx): faulting at 0x40 on purpose in a %s call", te,
                     (unsigned long long)x, tls_arm ? "guarded" : "UNGUARDED");
            *(volatile int *)(uintptr_t)0x40 = 1;
        }
    }
    if (!test_crash) return;
    if (test_crash == 13 || test_crash == 14) {
        for (uint32_t i = 0; i < n; i++)
            if (marked((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride))) {
                if (test_crash == 14) {
                    VKB_WARN("test: aborting on purpose in a %s call", tls_arm ? "guarded" : "UNGUARDED");
                    abort();
                }
                test_grow();
                break;
            }
        return;
    }
    if (test_crash >= 18 && test_crash <= 21) { /* =abortcall / =abortworker / =abortlibc / =abortassert */
        for (uint32_t i = 0; i < n; i++)
            if (marked((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride))) {
                if (test_crash == 19) {
                    pthread_t th;
                    VKB_WARN("test: the driver's compiler thread aborts on purpose (imitated driver assertion) during a %s call", tls_arm ? "guarded" : "UNGUARDED");
                    if (pthread_create(&th, NULL, worker_abort_main, NULL) == 0) pthread_join(th, NULL);
                } else if (test_crash == 20) {
                    VKB_WARN("test: the driver frees a block twice on purpose (libc's heap check aborts) in a %s call", tls_arm ? "guarded" : "UNGUARDED");
                    test_fake_drv("fm_double_free");
                } else if (test_crash == 21) {
                    VKB_WARN("test: the driver's assert() through libc fails on purpose in a %s call", tls_arm ? "guarded" : "UNGUARDED");
                    test_fake_drv("fm_libc_assert");
                } else {
                    const char *lk = getenv("VKBRIDGE_TEST_ABORT_LOCK");
                    if (lk && *lk == '1' && !__atomic_exchange_n(&test_abort_locked, 1, __ATOMIC_ACQ_REL)) {
                        pthread_mutex_lock(&test_abort_lock);
                        VKB_WARN("test: a driver lock taken before the abort (held after it)");
                    }
                    VKB_WARN("test: aborting on purpose (imitated driver assertion) in a %s call", tls_arm ? "guarded" : "UNGUARDED");
                    test_fake_drv("fm_assert");
                }
                break;
            }
        return;
    }
    if (test_crash == 17) { /* =vshash */
        int mk = 0;
        for (uint32_t i = 0; i < n; i++) {
            const VkPipelineShaderStageCreateInfo *st = (const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride);
            mk |= marked(st);
            if (!test_vs_listed(st)) continue;
            const char *v = getenv("VKBRIDGE_TEST_CRASH_VS_MS");
            long ms = v && *v ? atol(v) : 30;
            struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
            while (nanosleep(&ts, &ts) && errno == EINTR) {
            }
            VKB_WARN("test: a listed vertex shader (h-%016llx) reached the driver%s: faulting at 0x40 on purpose (imitated Mali-G925 r49p1 "
                     "compiler) in a %s call", (unsigned long long)code_hash(st), tls_variant ? " in a fallback" : "", tls_arm ? "guarded" : "UNGUARDED");
            *(volatile int *)(uintptr_t)0x40 = 1;
        }
        if (mk) {
            struct timespec ts = {0, 300 * 1000000L};
            while (nanosleep(&ts, &ts) && errno == EINTR) {
            }
        }
        return;
    }
    if (test_crash == 16 || test_crash == 22 || test_crash == 26) { /* =race, =racebreak, =burst */
        static int race_in, race_broken, race_faults;
        if (test_crash == 22 && __atomic_load_n(&race_broken, __ATOMIC_ACQUIRE)) {
            VKB_WARN("test: the driver is broken by an earlier fault: faulting on purpose in a %s call", tls_arm ? "guarded" : "UNGUARDED");
            *(volatile int *)(uintptr_t)0x40 = 1;
        }
        int mk = 0;
        for (uint32_t i = 0; i < n && !tls_variant; i++) mk |= marked((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride));
        if (!mk) return;
        if (__atomic_add_fetch(&race_in, 1, __ATOMIC_ACQ_REL) >= 2) {
            __atomic_sub_fetch(&race_in, 1, __ATOMIC_ACQ_REL);
            if (test_crash == 22) __atomic_store_n(&race_broken, 1, __ATOMIC_RELEASE);
            __atomic_add_fetch(&race_faults, 1, __ATOMIC_ACQ_REL);
            VKB_WARN("test: a marked compile began while another was in flight: faulting on purpose in a %s call", tls_arm ? "guarded" : "UNGUARDED");
            *(volatile int *)(uintptr_t)0x40 = 1;
        }
        int f0 = __atomic_load_n(&race_faults, __ATOMIC_ACQUIRE);
        struct timespec ts = {0, 300 * 1000000L};
        while (nanosleep(&ts, &ts) && errno == EINTR) {
        }
        __atomic_sub_fetch(&race_in, 1, __ATOMIC_ACQ_REL);
        if (test_crash == 26 && __atomic_load_n(&race_faults, __ATOMIC_ACQUIRE) != f0) {
            VKB_WARN("test: a marked compile was in flight when its neighbour faulted: faulting on purpose too in a %s call", tls_arm ? "guarded" : "UNGUARDED");
            *(volatile int *)(uintptr_t)0x40 = 1;
        }
        return;
    }
    if (test_crash == 15) { /* =tesslevel */
        for (uint32_t i = 0; i < n; i++) {
            const VkPipelineShaderStageCreateInfo *st = (const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride);
            if (marked(st) && !tls_variant) { /* a marked pipeline (host/tessstandin_test.sh: one without tessellation) */
                VKB_WARN("test: a marked pipeline reached the driver: faulting at 0x0 on purpose in a %s call", tls_arm ? "guarded" : "UNGUARDED");
                volatile uintptr_t zero = 0;
                *(volatile int *)zero = 1;
            }
            if (st->stage != VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT) continue;
            size_t size = 0;
            int own = 0;
            uint32_t *code = stage_code(st, code_hash(st), &size, &own);
            int reads = code && (vkb_spv_tesslevel_reads(code, size) || test_tcs_reads_outputs(code, size));
            if (own) free(code);
            if (!reads) continue;
            VKB_WARN("test: a tessellation control shader that reads its tess levels back reached the driver: faulting at 0x0 on purpose "
                     "(imitated Mali G720 r44p1 compiler) in a %s call", tls_arm ? "guarded" : "UNGUARDED");
            volatile uintptr_t zero = 0;
            *(volatile int *)zero = 1;
        }
        return;
    }
    if (test_crash == 10) {
        int bad = 0;
        for (uint32_t i = 0; i < n && !tls_variant; i++) bad |= marked((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride));
        wq_compile(bad);
        return;
    }
    if (test_crash == 9) {
        for (uint32_t i = 0; i < n && !tls_variant; i++)
            if (marked((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride))) {
                sj_compile();
                break;
            }
        return;
    }
    if (test_crash == 27 && __atomic_load_n(&cpark_at_ns, __ATOMIC_ACQUIRE) && !tls_variant) {
        /* =workerbreak: after a stopped compiler thread every later compile of the programs faults in the call at 0x8 (a player
         * log: Street Fighter 6 on a Mali-G925 r49p1, three in 3 s after the stop) */
        VKB_WARN("test: a compile after the stopped compiler thread faults on purpose at 0x8 in a %s call", tls_arm ? "guarded" : "UNGUARDED");
        *(volatile int *)(uintptr_t)0x8 = 1;
    }
    if (test_crash == 7 || test_crash == 8 || test_crash == 27) {
        for (uint32_t i = 0; i < n; i++)
            if (marked((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride))) {
                pthread_t th;
                VKB_WARN("test: the driver's compiler thread faults on purpose (%s) during a %s call", test_crash == 8 ? "in the server's code" : "in libc",
                         tls_arm ? "guarded" : "UNGUARDED");
                if (pthread_create(&th, NULL, worker_fault_main, test_crash == 8 ? (void *)1 : NULL) == 0) pthread_join(th, NULL);
            }
        return;
    }
    if (test_crash == 6) {
        for (uint32_t i = 0; i < n; i++)
            if (stage_needs((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride)) & (VKB_SPVCAP_CLIP | VKB_SPVCAP_CULL)) {
                VKB_WARN("test: a clip/cull distance built-in reached the driver: faulting on purpose (imitated Mali compiler) in a %s call",
                         tls_arm ? "guarded" : "UNGUARDED");
                *(volatile int *)(uintptr_t)0x40 = 1;
            }
        return;
    }
    for (uint32_t i = 0; i < n && test_crash == 5; i++)
        if (((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride))->stage == VK_SHADER_STAGE_GEOMETRY_BIT) {
            VKB_WARN("test: faulting on purpose on a geometry stage in a %s call", tls_arm ? "guarded" : "UNGUARDED");
            *(volatile int *)(uintptr_t)0x40 = 1;
        }
    if (test_crash == 5) return;
    if (test_crash == 25) { /* =spincall (host/inlinefb_test.sh): a marked stage spins while its code holds an OpFunctionCall (the Mali-G925's
                             * compiler on The Witcher 3's water fragment shader; inlined it builds) */
        for (uint32_t i = 0; i < n; i++) {
            const VkPipelineShaderStageCreateInfo *st = (const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride);
            if (!marked(st)) continue;
            size_t size = tls_fb_code ? tls_fb_size : 0;
            int own = 0;
            const uint32_t *code = tls_fb_code ? tls_fb_code : test_stage_code(st, &size, &own);
            unsigned calls = 0;
            for (size_t w = 5; code && w < size / 4;) {
                uint32_t wc = code[w] >> 16;
                if ((code[w] & 0xffff) == 57 /* OpFunctionCall */) calls++;
                if (!wc) break;
                w += wc;
            }
            if (own) free((void *)code);
            if (!calls) continue;
            VKB_WARN("test: spinning on purpose in a %s call (%u function calls)", tls_arm ? "guarded" : "UNGUARDED", calls);
            for (;;) {
            }
        }
        return;
    }
    if (test_crash == 28) {
        for (uint32_t i = 0; i < n; i++) {
            const VkPipelineShaderStageCreateInfo *st = (const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride);
            size_t size = 0;
            int own = 0, sel = 0;
            const uint32_t *code = test_stage_code(st, &size, &own);
            if (code && memmem(code, size, "mb-robust-ssbo", 14))
                for (size_t w = 5; w < size / 4 && code[w] >> 16; w += code[w] >> 16) sel += (code[w] & 0xffff) == 169 /* OpSelect */;
            if (own) free((void *)code);
            if (!sel) continue;
            VKB_WARN("test: spinning on purpose in a %s call (stage 0x%x holds the read guard)", tls_arm ? "guarded" : "UNGUARDED", st->stage);
            for (;;) {
            }
        }
        return;
    }
    if (test_crash == 24) {
        for (uint32_t i = 0; i < n; i++) {
            const VkPipelineShaderStageCreateInfo *st = (const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride);
            if (!marked(st)) continue;
            size_t size = tls_fb_code ? tls_fb_size : 0;
            int own = 0;
            const uint32_t *code = tls_fb_code ? tls_fb_code : test_stage_code(st, &size, &own);
            int lit = code ? vkb_spv_loopopaque_count(code, size) : 0;
            if (own) free((void *)code);
            if (lit <= 0) continue;
            VKB_WARN("test: spinning on purpose in a %s call (%d loop bounds >= 17 are literals)", tls_arm ? "guarded" : "UNGUARDED", lit);
            for (;;) {
            }
        }
        return;
    }
    if (test_crash == 12) {
        for (uint32_t i = 0; i < n; i++) {
            const VkPipelineShaderStageCreateInfo *st = (const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride);
            if (!marked(st)) continue;
            size_t size = tls_fb_code ? tls_fb_size : 0;
            int own = 0;
            const uint32_t *code = tls_fb_code ? tls_fb_code : test_stage_code(st, &size, &own);
            unsigned any = 0, matched = 0;
            if (code) vkb_spv_icbdyn_count(code, size, &any, &matched);
            if (own) free((void *)code);
            if (!any) continue;
            VKB_WARN("test: spinning on purpose in a %s call (%u uniform-array loads by an index left)", tls_arm ? "guarded" : "UNGUARDED", any);
            for (;;) {
            }
        }
        return;
    }
    for (uint32_t i = 0; i < n; i++)
        if (marked((const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride))) {
            if (test_crash == 3 && tls_variant) continue;
            if (test_crash == 4) {
                const char *v = getenv("VKBRIDGE_TEST_SLOW_S");
                double until = mono_s() + (v && *v ? atof(v) : 3.0);
                VKB_WARN("test: compiling slowly on purpose in a %s call", tls_arm ? "guarded" : "UNGUARDED");
                while (mono_s() < until) {
                }
                continue;
            }
            if (test_crash >= 2 && test_crash != 11) {
                VKB_WARN("test: spinning on purpose in a %s call", tls_arm ? "guarded" : "UNGUARDED");
                /* VKBRIDGE_TEST_SPIN_GROW_MB=n: the spin keeps n MB more every 0.25 s (at most 512 MB in the process), as a runaway
                 * compile that allocates (a player's G925 pre-cache) */
                static size_t grown;
                const char *gv = getenv("VKBRIDGE_TEST_SPIN_GROW_MB");
                size_t gb = gv && *gv ? (size_t)atol(gv) << 20 : 0;
                for (double next = mono_s();;) {
                    if (gb && grown + gb <= (512u << 20) && mono_s() >= next) {
                        static void *volatile kept;
                        char *p = malloc(gb);
                        if (p) {
                            memset(p, 0x5a, gb); /* kept: the driver's memory of a compile it never finishes */
                            *(void **)p = kept;
                            kept = p;
                        }
                        __atomic_add_fetch(&grown, gb, __ATOMIC_RELAXED);
                        next += 0.25;
                    }
                }
            }
            VKB_WARN("test: faulting on purpose in a %s call", tls_arm ? "guarded" : "UNGUARDED");
            *(volatile int *)(uintptr_t)0x40 = 1;
        }
}


/* ------------------------------------------------------------------ compiles that never end */

#define WATCH_SLOTS 64
#define STAGES_MAX 6
#define MOD_BUCKETS 8192
#define STUCK_MAX 256

typedef struct cjob cjob;
typedef struct watch_slot {
    int used;
    pthread_t thread;
    guard_arm *arm; /* the calling thread's arm (signalled at the limit); NULL for a compile runner's job */
    cjob *job;      /* a compile runner's job (cj_*): at the limit its caller goes on, the runner keeps the call */
    int detached;   /* that job's caller went on */
    int park_req;   /* that job's runner was told to stop where it is */
    clockid_t cpu;  /* the runner's CPU clock (busy or waiting on the driver's own threads); a calling thread's when sleepchk */
    double cpu_last, at_last;
    /* a pipeline compile on its calling thread while the compile runners are on (past their cap, or a chain the copy does not
     * know): at its limit it is jumped out of only while it is busy on that thread itself; asleep, the driver's own threads
     * may still use its frames, so it is waited for (cj_watch's test, for the jump) */
    int sleepchk;
    double busy;    /* its share of a core over the last tick; -1 not known yet */
    int asleep_said;
    double start;
    const char *call;
    uint32_t device;
    uint32_t nstages;
    uint64_t hash[STAGES_MAX];
    uint32_t stage[STAGES_MAX];
    const uint32_t *code[STAGES_MAX]; /* inline SPIR-V of the call (valid while the slot is used) */
    VkShaderModule mod[STAGES_MAX];   /* else the stage's module (its code: the module's record) */
    size_t size[STAGES_MAX];
    int warned;
    long anon0;   /* the server's anonymous memory (KB) when the call began; -1 unknown (the warning and limit lines say the change) */
    int mem_said; /* its line at the limit is written */
    double limit; /* vkb_guard_run: its own limit (0: VKBRIDGE_COMPILE_TIMEOUT_S) */
    /* for the crash handler (vkb_guard_crash_suspects): the pipeline's stuck-list key, set only for the
     * program's own pipeline compile (not a fallback's, a module's or vkb_guard_run's) */
    int pipe;   /* 1 graphics, 2 compute, 0 none */
    int trying; /* a listed pipeline asked of the driver again (tls_limit) */
    uint64_t key[STAGES_MAX];
    int pcut;   /* in flight when the driver's compiler thread was stopped: its caller goes on at once (cpark_tick) */
    /* the memory cut (watch_main): a compile for Steam's shader pre-caching (fossilize_replay) that grew the server by
     * VKBRIDGE_COMPILE_GROW_CUT_MB or more since it began - its caller goes on at once with the fallback, its runner is stopped */
    int replay;
    int mcut;
    long mcut_kb;
    double mcut_el;
    int park_said, defer_sent; /* a stop's line is written; the runner's last deferral the watch answered (cj_park_resend) */
    double pk_at, pk_cpu; /* begun after such a stop: the start of its CPU window and its CPU then (cpark_tick) */
    /* for the fault-time copy (snap_take): the thread's kernel id, and the request it serves (vkb_srv_current_cmd: NULL on the
     * server's own threads, "... (in the background)" on the async compile's workers) */
    int tid;
    int rtid; /* a compile runner's job: the runner's kernel id (tid is its caller's, who waits) */
    const char *ctx;
} watch_slot;

/* compile runners (cj_*, below): the types, here for the watch slots */
#define CJ_IDLE_MAX 4
#define CJ_HELD_MAX 8
#define CJ_PARK_FLOOR_S 20.0 /* a runner is stopped for good only past max(2 x its limit, this) busy (VKBRIDGE_COMPILE_PARK_FLOOR_S) */
/*
 * The memory cut (a player log, Mali-G925 r49p1): ONE vkCreateComputePipelines from Steam's shader
 * pre-caching grew the server +708 MB, then +1986 MB a second later; Scudo aborted ('internal map failure (error desc=Out of
 * memory)' with 7.7 GB free), the server died (134) with every client, and the next start did the same. A pre-cache compile
 * (the connection's program is fossilize_replay) that grew the server's anonymous memory by VKBRIDGE_COMPILE_GROW_CUT_MB (768;
 * 0 = off) since it began is cut at the watch's next tick: its caller gets the fallback at once (compute: fails, graphics: the
 * stand-in) and the pipeline goes in stuck-pipelines (x=1: the next start gives the fallback at once), its runner is stopped
 * where it is (the growth stops; what it holds stays until the server ends). Games' own compiles are never cut. A compile
 * asleep on the driver's own threads, or one on its calling thread (no runner), is not stopped: the abort's crash record covers
 * it (vkb_guard_crash_suspects: an abort on a thread inside a compile).
 */
#define GROW_CUT_MB 768
static long grow_cut_kb = GROW_CUT_MB * 1024L;
#define PARK_DEFER_MAX 250 /* deferrals inside libc at the 2 ms re-signal (~0.5 s); past them, one try a watch tick (0.25 s) */
#define CJ_STACK (4u << 20) /* as a connection thread's: the driver's compile runs on it */
#define CJ_HOLDS (STAGES_MAX + 3)
#define CJ_H(x) ((uint64_t)(uintptr_t)(x))
enum { CJS_RUNNING = 0, CJS_DONE, CJS_CRASHED, CJS_DETACHED };
enum { CJH_MODULE = 1, CJH_LAYOUT, CJH_RENDERPASS, CJH_CACHE };
static const char *const cjh_names[] = {"", "shader module", "pipeline layout", "render pass", "pipeline cache"};

typedef struct cj_defer {
    int kind;
    uint64_t h;
    void (*fn)(void);
    VkDevice dev;
    const VkAllocationCallbacks *a;
} cj_defer;

typedef struct cj_runner {
    pthread_t th;
    pthread_cond_t cv;
    cjob *job;
    struct cj_runner *next;
    cpu_set_t aff;
    int have_aff, nice;
    int lowered; /* the watchdog lowered it (nice 19): it ends after its job instead of going back to the pool */
} cj_runner;

struct cjob {
    struct cjob *next; /* cj_jobs */
    int compute;
    VkDevice device;
    uint32_t dev_id;
    VkPipelineCache cache;
    uint32_t n;
    void *infos; /* the copy the driver gets (enc's buffer and the arena) */
    const VkAllocationCallbacks *a;
    VkPipeline *out;
    PFN_vkCreateGraphicsPipelines gfx;
    PFN_vkCreateComputePipelines comp;
    PFN_vkDestroyPipeline destroy_pipe;
    vkb_enc enc;
    vkb_arena arena;
    /* the caller's context, set on the runner for the call */
    vkb_srv_table *table;
    vkb_srv_proc *proc;
    const char *cmd, *call;
    int variant, trying, ctid;
    double tls_limit, limit;
    int late; /* on a late compile thread (tls_late_cap): stopped at its limit (the cap) when busy, not at twice it */
    int abandon; /* its device is being destroyed: its caller goes on now (cj_lock; read by the watch) */
    double norm_limit; /* the limit it would have had without the cap (the destroy's bound uses it) */
    uint64_t h[STAGES_MAX], key[STAGES_MAX];
    uint32_t stg[STAGES_MAX], nh;
    int has_key;
    cpu_set_t aff;
    int have_aff, nice;
    /* what it names: a destroy of one of these waits while it runs past its caller */
    int hkind[CJ_HOLDS];
    uint64_t hold[CJ_HOLDS];
    int nhold;
    cj_defer *defer;
    int ndefer, cdefer;
    /* under cj_lock */
    int state;
    int finishing; /* the late runner lets go: no more destroys wait for it */
    int orphan;    /* its device went before it ended: nothing of it is destroyed by the runner */
    volatile int in_driver, park_req, parked; /* also read and written by the timeout signal's handler */
    volatile int park_defer; /* times the handler did not stop it because it was inside libc (malloc's locks) */
    long mcut_kb;            /* cut for its memory (cj_watch, under cj_lock): its caller's line and stuck-pipelines entry */
    double mcut_el;
    pthread_cond_t cv;
    VkResult r;
    double t_begin, t_end, detach_at;
    double t_sig; /* the caller handed it over (signal or thread start): the cost line's parts */
    int ccpu, rcpu, newthr; /* the core the caller was on at the hand-off, the runner's at its driver call */
    guard_arm fault; /* a contained fault on the runner, for the caller's account */
    cj_runner *rn;
};

typedef struct mod_hash {
    VkShaderModule m;
    uint64_t hash;
    uint32_t needs; /* what the module asks of the device (spirv_caps.h), from its SPIR-V when it was made */
    uint32_t dev;   /* its device's table id: what a dying client left alive goes with its device */
    uint32_t slot, gen; /* its code's place in the ring and that entry's generation (a dropped entry's place is reused) */
} mod_hash;
#define MOD_TOMB ((VkShaderModule)(uintptr_t)~(uintptr_t)0) /* a destroyed module's bucket inside a probe chain */

/* Module code by hash, oldest dropped past CODE_BYTES: what a fallback compile rebuilds a stage
 * from (and the stuck-spirv dump). Identical modules are kept once. The code goes with the last
 * module that has it (vkDestroyShaderModule, or its device's end when a client died with its modules
 * alive): a compile can only name a module that exists, and DXVK and vkd3d-proton destroy theirs right
 * after the pipeline, so the ring held the copies of thousands of dead shaders (up to 96 MB of server
 * memory) for nothing. VKBRIDGE_GUARD_KEEP_CODE=1 keeps the old ring (the code stays until it is dropped). */
#define CODE_MAX 32768
#define CODE_BYTES (96u << 20)
typedef struct code_entry {
    uint64_t hash;
    vkb_code *blob;       /* a reference to the server's one copy of the code (server_codestore.c) */
    const uint32_t *code; /* its words */
    size_t size;
    uint32_t refs; /* module records naming it */
    uint32_t gen;
} code_entry;
static code_entry codes[CODE_MAX];
static unsigned code_next, code_count;
static size_t code_bytes;
static uint32_t code_gen;
static uint64_t code_live; /* module records held (each names its code) */
static int code_keep;      /* VKBRIDGE_GUARD_KEEP_CODE=1 */

/* What the module code costs the server now (the memory line). */
void vkb_guard_code_stats(uint64_t *bytes, uint64_t *modules)
{
    *bytes = __atomic_load_n(&code_bytes, __ATOMIC_RELAXED);
    *modules = __atomic_load_n(&code_live, __ATOMIC_RELAXED);
}

static pthread_mutex_t watch_lock = PTHREAD_MUTEX_INITIALIZER;
static watch_slot slots[WATCH_SLOTS];
/* each slot's change count, outside the slot (watch_begin clears it): odd while watch_begin / watch_end write it under
 * watch_lock, so the signal handler, which takes no lock, can tell a slot it read half-written */
static unsigned slot_seq[WATCH_SLOTS];
static __thread int tls_tid;

/*
 * The calls in flight AT a contained fault (GAP1-SNAP). A player's RE8 logs (a player log, Mali-G615 r44p1) listed the
 * other calls in flight after the fault's jump, 22-30 ms after it, so the calls named had begun after the fault and nothing
 * showed what was in the driver at it. The handler now copies, before the jump, the markers that already exist: each
 * connection's running request and its start (conn->running / running_ns, set for every request) and each guarded compile's
 * watch slot (the async compile's workers, the BC transcoder builds, every pipeline and module). Nothing new on the request
 * path; a compile's slot gains two plain stores of its change count. In the handler: atomic loads and plain copies into a
 * static ring of SNAP_RING copies (a fault takes the next one; no lock, no allocation, no stdio); a marker that changes while
 * it is copied is marked torn, never waited for. fault_detail prints it after the jump.
 * Ages: a request's start is on CLOCK_MONOTONIC_COARSE (kept: it is read for every request; one tick is 4 ms at HZ=250), a
 * compile's on CLOCK_MONOTONIC; each is aged against the handler's reading of the same clock.
 */
#define SNAP_CALLS 24
#define SNAP_RING 8
typedef struct fault_snap {
    unsigned seq; /* 2k+1 while fault k (0-based) writes it, 2k+2 once written */
    int n, more;
    uint64_t at_coarse_ns;
    double at_mono;
    vkb_crash_call c[SNAP_CALLS];
} fault_snap;
static fault_snap snaps[SNAP_RING];
static unsigned snap_count;

static unsigned snap_take(void)
{
    unsigned k = __atomic_fetch_add(&snap_count, 1, __ATOMIC_RELAXED);
    fault_snap *s = &snaps[k % SNAP_RING];
    __atomic_store_n(&s->seq, 2 * k + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    s->at_coarse_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    s->at_mono = (double)ts.tv_sec + ts.tv_nsec / 1e9;
    int self = (int)syscall(SYS_gettid), more = 0;
    int n = vkb_srv_crash_snap(s->c, SNAP_CALLS, self, &more), nreq = n;
    for (int i = 0; i < WATCH_SLOTS; i++) {
        unsigned q1 = __atomic_load_n(&slot_seq[i], __ATOMIC_ACQUIRE);
        if (!__atomic_load_n(&slots[i].used, __ATOMIC_RELAXED)) continue;
        int tid = __atomic_load_n(&slots[i].tid, __ATOMIC_RELAXED);
        if (tid == self || __atomic_load_n(&slots[i].rtid, __ATOMIC_RELAXED) == self) continue; /* the faulting call's own */
        int listed = 0;            /* a connection thread's compile: its request is listed already */
        for (int j = 0; j < nreq && !listed; j++) listed = s->c[j].tid == tid;
        if (listed) continue;
        double start = slots[i].start;
        const char *call = slots[i].call, *ctx = slots[i].ctx;
        uint32_t dev = slots[i].device;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        unsigned q2 = __atomic_load_n(&slot_seq[i], __ATOMIC_RELAXED);
        if (n >= SNAP_CALLS) {
            more++;
            continue;
        }
        vkb_crash_call *o = &s->c[n++];
        o->tid = tid;
        o->pid = 0;
        o->cmd = 0;
        o->device = dev;
        o->since_ns = start > 0 ? (uint64_t)(start * 1e9) : 0;
        o->call = call;
        o->ctx = ctx;
        o->comm[0] = 0;
        o->torn = (q1 & 1) || q1 != q2;
    }
    s->n = n;
    s->more = more;
    __atomic_store_n(&s->seq, 2 * k + 2, __ATOMIC_RELEASE);
    return k + 1;
}

/* After the jump: the copy as one line, "vkbridge-server E   calls in flight at the fault: ...\n". */
static int snap_text(char *buf, size_t cap, unsigned snap)
{
    int n = snprintf(buf, cap, "vkbridge-server E   calls in flight at the fault: ");
    if (n < 0 || (size_t)n >= cap) return n < 0 ? 0 : (int)cap - 1;
#define SNAP_ADD(...)                                                                         \
    do {                                                                                      \
        if (n >= 0 && (size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, __VA_ARGS__); \
    } while (0)
    const fault_snap *s = snap ? &snaps[(snap - 1) % SNAP_RING] : NULL;
    unsigned seq = s ? __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE) : 0;
    if (!s) SNAP_ADD("not copied");
    else if (seq != 2 * (snap - 1) + 2) SNAP_ADD("not kept (written over by a later fault's copy)");
    else if (!s->n && !s->more) SNAP_ADD("none");
    else {
        int reqs = 0;
        for (int i = 0; i < s->n; i++) {
            const vkb_crash_call *c = &s->c[i];
            if (c->cmd) {
                reqs++;
                SNAP_ADD("%s%s (pid %d, thread %d) %s %llu ms%s", i ? "; " : "", c->comm[0] ? c->comm : "?", c->pid, c->tid,
                         vkb_cmd_names[c->cmd - 1],
                         (unsigned long long)(s->at_coarse_ns > c->since_ns ? (s->at_coarse_ns - c->since_ns) / 1000000ull : 0),
                         c->torn ? " (changing as it was read)" : "");
            } else {
                double ms = c->since_ns ? (s->at_mono - c->since_ns / 1e9) * 1e3 : 0;
                SNAP_ADD("%scompile %s on device %u (thread %d, %s) %.0f ms%s", i ? "; " : "", c->call ? c->call : "?", c->device, c->tid,
                         c->ctx ? c->ctx : "the server's own", ms > 0 ? ms : 0, c->torn ? " (changing as it was read)" : "");
            }
        }
        if (s->more) SNAP_ADD("; %d more", s->more);
        if (reqs) SNAP_ADD(" (a request's age on the coarse clock: a few ms)");
    }
    SNAP_ADD("\n");
#undef SNAP_ADD
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int)cap - 1;
    return n;
}
/* The G925's normal compiles of Stray's shaders took < 2 s. Performance mode waits longer before
 * it gives a pipeline a fallback (a slow compile there is more likely to finish than to spin). */
#define WARN_S 5.0
#define TIMEOUT_SAFE_S 10.0
#define TIMEOUT_PERF_S 20.0
static double warn_s = WARN_S, timeout_s = TIMEOUT_SAFE_S;
static int watch_started, timeout_sig;
/* The driver's compiler thread stopped after its own fault (vkb_guard_compiler_park): read by the crash handler, so only
 * plain atomics. cpark_on: VKBRIDGE_COMPILER_PARK (on unless 0), -1 until the compile watchdog read it (then off). */
#define CPARK_MAX 2
static int cpark_on = -1, cpark_n, cpark_seen, cpark_release;
/* A driver abort() handled as that driver's fault (vkb_guard_driver_abort): VKBRIDGE_DRIVER_ABORT (on unless 0), -1 until read */
static int dabort_on = -1;
static uint64_t cpark_at_ns; /* CLOCK_MONOTONIC of the last stop, 0 none */
static double cpark_stall_s = 15, cpark_idle_s = 2;
static void cpark_watch_start(void);
static mod_hash mods[MOD_BUCKETS];
static uint64_t stuck[STUCK_MAX][STAGES_MAX];
static uint32_t stuck_n[STUCK_MAX], nstuck;
static int stuck_mode[STUCK_MAX]; /* FB_*: what this pipeline gets instead */
/* Crash suspects (x= in the file; older builds read past it): 1 = in flight when the driver crashed on a
 * thread the guard cannot contain (written by the crash handler): its stand-in (a compute pipeline: a failed
 * one) at once, not asked of the driver in that run; 2 = given that in a run: a later run asks the driver
 * again once (written first, as every try); built, it leaves the list (m=5 t=1); 3 = crashed the driver again
 * while asked: the stand-in for good (t=RETRY_MAX). 0 = not from a crash. */
static unsigned char stuck_crash[STUCK_MAX];
/* i=1 in the file: a listed compute pipeline (m=0) whose uniform-array loads by a float-made index were turned into selects
 * (FB_ICB, spirv_icbdyn.c) and asked of the driver once, without success: not tried that way again */
static unsigned char stuck_icb[STUCK_MAX];
/* f= in the file (FB_INLINE,  12-10): f=1 = built with every function inlined (spirv_inline.c vkb_spv_inline_all) where the driver never
 * finished the original (The Witcher 3's water fragment shader on a Mali-G925 r49p1: > 80 s, inlined 0.15 s); written as m=2 (the constant-colour
 * stand-in) so an older build, which reads past f=, gives it the stand-in, never 'fails at once' (load_stuck_file: an unknown m is FB_FAIL);
 * this build reads m=2 f=1 back as FB_INLINE. f=2 = the inlined pipeline was asked once and did not build either: not asked that way again. */
static unsigned char stuck_inl[STUCK_MAX];
/* d-<hex> in the file: the driver build (vendor, device, driverVersion, name: vkb_guard.dkey) a crash suspect's line was written
 * on. A suspect whose tries ran out gets one more try on another driver build (an update may fix the crash); a line without
 * one (an older build's) is stamped with the driver it meets, not asked. 0: none known. */
static uint64_t stuck_dkey[STUCK_MAX];
/* The pipeline layout of the create whose contained crash put the key on the list in THIS run (x=2 written by compute_guarded).
 * The list's key is the stage (code + specialization), not the layout: a create of the same stage with ANOTHER layout in this run is
 * another pipeline and goes to the driver as before (pcache_wedge_test: YCbCr pipeline faults, plain ones of the same shader must
 * still be asked - their spin is how the wedged cache is found); the same layout again (GitHub #78: one pipeline asked twice) is
 * not asked again. 0: none this run. */
static uint64_t stuck_crash_layout[STUCK_MAX];
static __thread uint64_t tls_dkey; /* the calling device's driver build, for the lines this thread writes */
static char crash_path[700]; /* <cache dir>/stuck-pipelines.2 for the crash handler, set when the list is loaded */

enum { FB_FAIL = 0, FB_RELAXED = 1, FB_STANDIN = 2, FB_NOGS = 3, FB_LUT = 4, FB_SLOW = 5, FB_NOOPT = 6, FB_ICB = 7, FB_VSSTANDIN = 8, FB_OPAQUE_LOOP = 9, FB_INLINE = 10, FB_UNGUARD = 11, FB_COUNT };
static const char *const fb_names[] = {"fails", "float_controls2 stripped", "constant-colour stand-in fragment shader",
                                       "pass-through geometry stage folded into the vertex shader",
                                       "neutral colour-grading LUT stand-in (UE4 CombineLUTs)", "built with a longer limit",
                                       "built without optimisation (the driver crashed on it optimised)",
                                       "uniform-array loads by a float-made index turned into selects (spirv_icbdyn.c)",
                                       "constant-colour stand-in with a stand-in vertex shader (nothing drawn)",
                                       "literal loop bounds >= 17 made opaque (spirv_loopopaque.c; PowerVR)",
                                       "every function inlined (spirv_inline.c: the same code, no calls)",
                                       "read guard taken out (spirv_robustssbo.c: the shader as the game made it)"};
/* A compute pipeline no fallback built is tried again in later runs (once per run), each time with
 * twice the limit (10 s in safe mode: 20, then 40), before it fails at once for good: a slow compile
 * is not a spinning one, and Unreal games draw black without it (Little Nightmares III on the
 * Dimensity 9500, 2026-10-22: three compute pipelines failed at once in every run after one slow
 * start). The try is written down before it starts, so one that hangs the driver is not repeated
 * for ever; one that builds is kept as FB_SLOW, built with that limit from then on. t=<tries>. */
#define RETRY_MAX 3
static int stuck_tries[STUCK_MAX];
static unsigned char stuck_retried[STUCK_MAX]; /* tried again in this run already */
static int retry_cut;                          /* a try of a listed pipeline ran out of time in this run */
static int retry_busy;                         /* a stand-in's try is running (they go one at a time: at most one interrupt) */
static __thread double tls_limit;              /* a retry's own limit (armed_compute) */
static __thread int tls_trying;                /* a listed pipeline is asked of the driver again (for the crash handler) */
/* VKBRIDGE_LATE_COMPILE (server_async.c late mode): a background compile thread whose caller already got a stand-in at the
 * normal limit. Its compiles get this long limit instead (VKBRIDGE_LATE_COMPILE_CAP_S, 300 s): no fallback starts while
 * the original compile is still in the driver (the God of War fallback cascade on a G720: the fallback, started beside the
 * abandoned compile, timed out too and the pipeline was lost), and a runner still busy at the cap is stopped there (a
 * spin) instead of at twice the limit. 0: a normal thread. */
static __thread double tls_late_cap;
void vkb_guard_set_thread_late_cap(double s) { tls_late_cap = s > 0 ? s : 0; }
double vkb_guard_thread_late_cap(void) { return tls_late_cap; }
/* The server's own compiles (the BC converters, server_emu_bcn.c): tls_own = this thread's compute creates are not the program's. They
 * are not looked up in the stuck-pipelines list and a cut is not written to it (a listed converter was refused at once in the same
 * run, so its retry in the background could never run; the converters have their own retry and a cache of their own), and no
 * fallback compile starts after a cut (none applies to our shaders). tls_cut: a compile on this thread was cut at its limit since it
 * was last asked (vkb_guard_cut_take): a cut says the compile took longer than the limit, not that the shader is bad. */
static __thread int tls_own, tls_cut;
void vkb_guard_set_thread_own(int on) { tls_own = on != 0; }
int vkb_guard_cut_take(void)
{
    int c = tls_cut;
    tls_cut = 0;
    return c;
}
/* The limit a compile on this thread gets: on a late thread, the cap in place of any shorter limit (none stays none). */
static double late_lim(double l)
{
    if (tls_late_cap <= 0) return l;
    double b = l > 0 ? l : l < 0 ? 0 : timeout_s;
    return b > 0 && b < tls_late_cap ? tls_late_cap : l;
}
/* This driver's compiler spins on UE4's colour-grading LUT shape, not just compiles it slowly: a LUT
 * pipeline's retry with twice the limit ran out of time too (a stuck-pipelines line m=4 t=2, and no
 * graphics stand-in ever built with a longer limit, m=5 t>=2). From then on every LUT pipeline gets
 * its stand-in at once: no further retries, no timeout for a variant not seen before. Stray on the
 * Mali-G925 r49p1 (a player log-11-10): each new CombineLUTs variant froze the game 10 s,
 * and each one's retry in the next run 20 s more - 7 of 7 retries spun to the end, none built.
 * lut_cut: a LUT pipeline ran out of time in this run; other LUT pipelines of this run get the
 * stand-in at once too (each is retried once in a later run until lut_spins is known). */
static int lut_spins, lut_spins_blocked, lut_cut;
/* lut_inl_cut: an inlined LUT pipeline ran out of time too in this run: no more inlined LUT tries before the neutral stand-in ( 12-10) */
static int lut_inl_cut;
/* lut_inl: a LUT pipeline ran out of time here and its inlined form built (in this run, or a line m=4 f=1 of the list): every other LUT
 * pipeline is asked inlined first, on any device, without a wait of its own. lut_cut alone missed this: it is set when the neutral
 * stand-in was used, so after an inlined build the next variant waited the whole limit again (Stray on a Mali-G925, 12-19: 4 x 20 s in
 * a first run, one of them in play). One with nothing to inline still goes to the driver. Off while lut_spins_blocked or
 * lut_inl_blocked (the list: a pipeline sharing a stage with an inlined LUT built with a longer limit, so slow, not spinning). */
static int lut_inl, lut_inl_blocked;
static int inline_on(void);
static int lut_inl_may(void)
{
    return inline_on() && !__atomic_load_n(&lut_spins_blocked, __ATOMIC_RELAXED) && !__atomic_load_n(&lut_inl_blocked, __ATOMIC_RELAXED);
}
/* FB_INLINE noted for a UE4 LUT pipeline (stuck_inl 3): its line is written m=4 f=1, so a build before FB_INLINE gives the neutral LUT */
static __thread int tls_inl_lut;
/* stuck-pipelines lines carry the version of the fallback list that chose them: a line from an
 * older list is tried again (2117ebc's constant colour whited out Stray's picture). */
#define STUCK_VERSION 3
/* The list's file. A build before 0.5.7 (v0.5.6) read "stuck-pipelines" and took every mode it did not know (m=6, m=7: FB_NOOPT,
 * FB_ICB) as m=0, 'this pipeline fails at once' (its load_stuck: mode >= FB_COUNT -> FB_FAIL): after a downgrade it lost its device
 * at load on the list a newer build had written. The list of this build is written under its own name, which an older build never
 * opens; what v0.5.6 wrote under the old name is still read (before it, so a later line of the new file wins) and is carried into
 * the new file when that is first written (the 'known before the file was removed' lines). The old file is never written. */
#define STUCK_FILE "stuck-pipelines.2"
#define STUCK_FILE_V056 "stuck-pipelines"

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint64_t spirv_hash(const uint32_t *code, size_t size)
{
    return vkb_spv_app_hash(code, size); /* FNV-1a; a module an erratum rewrote by the app's code */
}

/* Called with watch_lock held. */
static code_entry *code_find(uint64_t h)
{
    for (unsigned i = 0; h && i < code_count; i++) {
        code_entry *e = &codes[(code_next + CODE_MAX - 1 - i) % CODE_MAX];
        if (e->hash == h && e->code) return e;
    }
    return NULL;
}

/* Whether SPIR-V code writes buffer or image memory: an OpImageWrite, or an OpStore / atomic through a pointer into the Uniform
 * (BufferBlock), Image, StorageBuffer or PhysicalStorageBuffer storage class (followed through variables, access chains, loads,
 * copies, casts). For the loss record (server_lostlog.c): a driver 'Write' fault rules out pipelines that only read.
 * 1 yes, 0 no, -1 not readable. */
static int spirv_writes(const uint32_t *w, size_t bytes)
{
    size_t n = bytes / 4;
    if (n < 5 || w[0] != 0x07230203u) return -1;
    uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return -1;
    uint8_t *mem = calloc(bound, 1); /* per id: a pointer type, or a pointer value, into memory a store can write */
    if (!mem) return -1;
    int writes = 0;
    for (size_t i = 5; i < n && !writes;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) break;
        if (op == 32 && len >= 4 && w[i + 1] < bound) { /* OpTypePointer: result, storage class, type */
            uint32_t sc = w[i + 2];
            mem[w[i + 1]] = sc == 2 || sc == 11 || sc == 12 || sc == 5349;
        } else if ((op == 59 || op == 61 || op == 65 || op == 66 || op == 67 || op == 70 || op == 83 || op == 120 || op == 124) &&
                   len >= 3 && w[i + 1] < bound && w[i + 2] < bound) { /* variable, load, access chains, copy, casts: type, result */
            if (mem[w[i + 1]]) mem[w[i + 2]] = 1;
        } else if (op == 62 && len >= 3 && w[i + 1] < bound) { /* OpStore: pointer, object */
            writes = mem[w[i + 1]];
        } else if (op == 228 && len >= 2 && w[i + 1] < bound) { /* OpAtomicStore: pointer, ... */
            writes = mem[w[i + 1]];
        } else if (op >= 229 && op <= 242 && len >= 4 && w[i + 3] < bound) { /* other atomics: type, result, pointer, ... */
            writes = mem[w[i + 3]];
        } else if (op == 99) { /* OpImageWrite */
            writes = 1;
        }
        i += len;
    }
    free(mem);
    return writes;
}

/* Called with watch_lock held: the entry with this hash AND this content (a hash match alone is not the same code). */
static code_entry *code_find_same(uint64_t h, const uint32_t *code, size_t size)
{
    for (unsigned i = 0; h && i < code_count; i++) {
        code_entry *e = &codes[(code_next + CODE_MAX - 1 - i) % CODE_MAX];
        if (e->hash == h && e->code && e->size == size && !memcmp(e->code, code, size)) return e;
    }
    return NULL;
}

/* Called with watch_lock held: the code a live module was made from (its own record's entry), or NULL. */
static code_entry *code_of_module_locked(VkShaderModule m);

/* A copy of the stored code (the caller frees it), or NULL. */
static uint32_t *code_get(uint64_t h, size_t *size)
{
    uint32_t *c = NULL;
    pthread_mutex_lock(&watch_lock);
    code_entry *e = code_find(h);
    if (e && (c = malloc(e->size))) {
        memcpy(c, e->code, e->size);
        *size = e->size;
    }
    pthread_mutex_unlock(&watch_lock);
    return c;
}

/* Called with watch_lock held: one module record lets go of its code; the code goes with the last one.
 * Freed entries are holes in the ring; those at its old end leave it at once (code_find's length). */
static void code_unref_locked(mod_hash *e)
{
    if (__atomic_load_n(&code_keep, __ATOMIC_RELAXED)) { /* the ring drops it, as before */
        if (code_live) code_live--;
        return;
    }
    code_entry *c = &codes[e->slot % CODE_MAX];
    if (c->code && c->gen == e->gen && c->hash == e->hash && c->refs && !--c->refs) {
        code_bytes -= c->size;
        vkb_code_unref(c->blob);
        memset(c, 0, sizeof(*c));
        while (code_count && !codes[(code_next + CODE_MAX - code_count) % CODE_MAX].code) code_count--;
    }
    if (code_live) code_live--;
}

/* Called with watch_lock held: the module's record goes (and its code with it, unless another module
 * has the same). A tombstone keeps the probe chains of the records after it; one with nothing after
 * it becomes empty again, and so do the tombstones just before it. */
static void mod_forget_locked(VkShaderModule m)
{
    if (!m || m == MOD_TOMB) return;
    unsigned b = (unsigned)(((uintptr_t)m >> 4) * 2654435761u) % MOD_BUCKETS;
    for (unsigned i = 0; i < MOD_BUCKETS; i++) {
        unsigned at = (b + i) % MOD_BUCKETS;
        mod_hash *e = &mods[at];
        if (!e->m) break;
        if (e->m != m) continue;
        code_unref_locked(e);
        memset(e, 0, sizeof(*e));
        e->m = MOD_TOMB;
        if (!mods[(at + 1) % MOD_BUCKETS].m)
            for (unsigned k = 0; k < MOD_BUCKETS && mods[(at + MOD_BUCKETS - k) % MOD_BUCKETS].m == MOD_TOMB; k++)
                mods[(at + MOD_BUCKETS - k) % MOD_BUCKETS].m = VK_NULL_HANDLE;
        break;
    }
}

/* Modules are remembered by handle (their hash) while the compile watchdog is on; a stale entry is
 * replaced when the driver hands the handle out again. dev: the device's table id. */
static void mod_remember(VkShaderModule m, const VkShaderModuleCreateInfo *ci, uint32_t dev)
{
    if (!m || m == MOD_TOMB || !ci || !ci->pCode) return;
    uint64_t h = spirv_hash(ci->pCode, ci->codeSize);
    uint32_t needs = vkb_spv_caps(ci->pCode, ci->codeSize); /* the preamble only: before the lock */
    unsigned b = (unsigned)(((uintptr_t)m >> 4) * 2654435761u) % MOD_BUCKETS;
    int keep = __atomic_load_n(&code_keep, __ATOMIC_RELAXED);
    vkb_code *blob = vkb_code_put(ci->pCode, ci->codeSize); /* a reference to the server's copy, taken if no entry here has it */
    pthread_mutex_lock(&watch_lock);
    if (!keep) mod_forget_locked(m); /* the driver handing a handle out again: the old module is gone */
    mod_hash *e = NULL;
    for (unsigned i = 0; i < MOD_BUCKETS; i++) {
        e = &mods[(b + i) % MOD_BUCKETS];
        if (e->m && e->m != m && e->m != MOD_TOMB && i < MOD_BUCKETS - 1) continue;
        break;
    }
    if (e->m && e->m != MOD_TOMB) code_unref_locked(e); /* the same handle again (KEEP_CODE), or the table full: that record goes */
    e->m = m;
    e->hash = h;
    e->needs = needs;
    e->dev = dev;
    code_live++;
    code_entry *have = code_find_same(h, ci->pCode, ci->codeSize);
    if (have) {
        have->refs++;
        e->slot = (unsigned)(have - codes);
        e->gen = have->gen;
    } else {
        e->slot = 0;
        e->gen = 0;
        while (code_count && (code_count == CODE_MAX || code_bytes + ci->codeSize > CODE_BYTES)) {
            code_entry *o = &codes[(code_next + CODE_MAX - code_count) % CODE_MAX];
            code_bytes -= o->size;
            vkb_code_unref(o->blob);
            memset(o, 0, sizeof(*o));
            code_count--;
        }
        vkb_code *copy = blob; /* made before the lock (the store's own lock and its compare) */
        blob = NULL;
        if (copy) {
            code_entry *c = &codes[code_next];
            e->slot = code_next;
            code_next = (code_next + 1) % CODE_MAX;
            c->hash = h;
            c->blob = copy;
            c->code = vkb_code_words(copy);
            c->size = ci->codeSize;
            c->refs = 1;
            c->gen = e->gen = ++code_gen ? code_gen : ++code_gen; /* 0 never names an entry */
            code_bytes += ci->codeSize;
            code_count++;
        }
    }
    pthread_mutex_unlock(&watch_lock);
    vkb_code_unref(blob); /* an entry here had the code already (or none was made) */
}

/* The module is going: its record, and its code unless another module has the same. */
static void mod_forget(VkShaderModule m)
{
    if (!m) return;
    pthread_mutex_lock(&watch_lock);
    mod_forget_locked(m);
    pthread_mutex_unlock(&watch_lock);
}

/* A device's end: the records of the modules its client left alive (a client that died or quit without
 * destroying them: the server's clean-up destroys them in the driver beneath this layer). */
static void mod_forget_device(uint32_t dev)
{
    unsigned n = 0;
    if (__atomic_load_n(&code_keep, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&watch_lock);
    for (unsigned i = 0; i < MOD_BUCKETS; i++)
        if (mods[i].m && mods[i].m != MOD_TOMB && mods[i].dev == dev) {
            mod_forget_locked(mods[i].m);
            n++;
        }
    pthread_mutex_unlock(&watch_lock);
    if (n) VKB_INFO("device %u: the code of %u shader module(s) it left alive is no longer kept for compile fallbacks", dev, n);
}

static code_entry *code_of_module_locked(VkShaderModule m)
{
    if (!m || m == MOD_TOMB) return NULL;
    unsigned b = (unsigned)(((uintptr_t)m >> 4) * 2654435761u) % MOD_BUCKETS;
    for (unsigned i = 0; i < MOD_BUCKETS; i++) {
        mod_hash *e = &mods[(b + i) % MOD_BUCKETS];
        if (!e->m) break;
        if (e->m != m) continue;
        code_entry *c = &codes[e->slot % CODE_MAX];
        return c->code && c->gen == e->gen && c->hash == e->hash ? c : NULL;
    }
    return NULL;
}

/* A copy of a stage module's code (the caller frees it): its own record's, else (a record gone: the table was full) the
 * code stored under its hash. */
static uint32_t *code_get_module(VkShaderModule m, uint64_t h, size_t *size)
{
    uint32_t *c = NULL;
    pthread_mutex_lock(&watch_lock);
    code_entry *e = code_of_module_locked(m);
    if (e && (c = malloc(e->size))) {
        memcpy(c, e->code, e->size);
        *size = e->size;
    }
    pthread_mutex_unlock(&watch_lock);
    return c ? c : code_get(h, size);
}

static uint64_t mix(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

/* The stage's SPIR-V hash: an inline module (maintenance5) or a remembered one; 0 if unknown. */
static uint64_t code_hash(const VkPipelineShaderStageCreateInfo *st)
{
    for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *ci = (const VkShaderModuleCreateInfo *)b;
            return ci->pCode ? spirv_hash(ci->pCode, ci->codeSize) : 0;
        }
    if (!st->module) return 0;
    unsigned b = (unsigned)(((uintptr_t)st->module >> 4) * 2654435761u) % MOD_BUCKETS;
    uint64_t h = 0;
    pthread_mutex_lock(&watch_lock);
    for (unsigned i = 0; i < MOD_BUCKETS; i++) {
        mod_hash *e = &mods[(b + i) % MOD_BUCKETS];
        if (!e->m) break;
        if (e->m == st->module) {
            h = e->hash;
            break;
        }
    }
    pthread_mutex_unlock(&watch_lock);
    return h;
}

/* What the stage's SPIR-V asks of the device (spirv_caps.h): an inline module scanned now, a module
 * by what was found when it was made; 0 if unknown. */
static uint32_t stage_needs(const VkPipelineShaderStageCreateInfo *st)
{
    for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *ci = (const VkShaderModuleCreateInfo *)b;
            return vkb_spv_caps(ci->pCode, ci->codeSize);
        }
    if (!st->module) return 0;
    unsigned b = (unsigned)(((uintptr_t)st->module >> 4) * 2654435761u) % MOD_BUCKETS;
    uint32_t needs = 0;
    pthread_mutex_lock(&watch_lock);
    for (unsigned i = 0; i < MOD_BUCKETS; i++) {
        mod_hash *e = &mods[(b + i) % MOD_BUCKETS];
        if (!e->m) break;
        if (e->m == st->module) {
            needs = e->needs;
            break;
        }
    }
    pthread_mutex_unlock(&watch_lock);
    return needs;
}

/* What the stage compiles: the SPIR-V hash (the name of its dump) and, kept apart, the entry
 * point and specialization constants (the same module specialized otherwise is another compile). */
static uint64_t stage_hash(const VkPipelineShaderStageCreateInfo *st, uint64_t *variant)
{
    uint64_t h = code_hash(st), v = 0xcbf29ce484222325ull;
    if (st->pName) v = mix(v, st->pName, strlen(st->pName));
    const VkSpecializationInfo *si = st->pSpecializationInfo;
    if (si) {
        if (si->pMapEntries) v = mix(v, si->pMapEntries, si->mapEntryCount * sizeof(*si->pMapEntries));
        if (si->pData) v = mix(v, si->pData, si->dataSize);
    }
    *variant = v;
    return h;
}

/* The stage's SPIR-V also into the session folder (sdir: the report directory, read by the caller BEFORE watch_lock: the report
 * code calls into the guard under its own lock), as failed-spv/stuck-h-<hash>.spv once per session folder: <cache dir>/stuck-spirv/
 * is internal storage, so Send logs never carried an interrupted compile's shader (a player's whole-server crash on the driver's
 * compiler thread came 0.3 s after one). */
static int save_spirv_session_as(const char *sdir, const char *kind, uint64_t h, const uint32_t *code, size_t size)
{
    if (!sdir || !*sdir || !code || !size) return 0;
    char path[800];
    snprintf(path, sizeof(path), "%s/failed-spv", sdir);
    mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/failed-spv/%s-h-%016llx.spv", sdir, kind, (unsigned long long)h);
    if (access(path, F_OK) == 0) return 0;
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(code, 1, size, f) == size;
    if (fclose(f) != 0) ok = 0;
    if (!ok) unlink(path); /* a short one would be taken for the whole module */
    return ok;
}

static void save_spirv_session(const char *sdir, uint64_t h, const uint32_t *code, size_t size)
{
    save_spirv_session_as(sdir, "stuck", h, code, size);
}

/* A compute stage given the stand-in (below), into the session folder as failed-spv/standin-h-<hash>.spv, once per stage and
 * STANDIN_SAVE_MAX per server. The stand-in answers VK_SUCCESS, so the SPIR-V layer's save of a failed create (server_spvfix.c,
 * r < 0 only) never runs for it: a player log (GTA V Enhanced, Mali-G925 r49p1) had one compute stage crash the compiler at every
 * try, the effect went missing, and no upload carried the shader to find what in it the compiler cannot take. Called without
 * watch_lock (code_get_module takes it; the report directory is read first, as save_spirv_session's callers do). */
#define STANDIN_SAVE_MAX 16
static unsigned standin_saved;

static void save_standin_spirv(const VkPipelineShaderStageCreateInfo *st, uint64_t h)
{
    if (!h || __atomic_load_n(&standin_saved, __ATOMIC_RELAXED) >= STANDIN_SAVE_MAX) return;
    char sdir[620];
    if (!vkb_report_dir(sdir, sizeof(sdir)) || !*sdir) return;
    const uint32_t *code = NULL;
    size_t size = 0;
    uint32_t *copy = NULL;
    for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *mi = (const VkShaderModuleCreateInfo *)b;
            code = mi->pCode;
            size = mi->codeSize;
            break;
        }
    if (!code) code = copy = code_get_module(st->module, h, &size);
    if (code && save_spirv_session_as(sdir, "standin", h, code, size)) {
        __atomic_add_fetch(&standin_saved, 1, __ATOMIC_RELAXED);
        /* not 'compute stand-in:' at its start: tests and readers count stand-ins by that prefix (host/familye_test.sh) */
        VKB_INFO("stand-in stage saved: h-%016llx to failed-spv/standin-h-%016llx.spv (%zu bytes)", (unsigned long long)h,
                 (unsigned long long)h, size);
    }
    free(copy);
}

/* Called with watch_lock held; code: the call's inline SPIR-V for this stage, if any; m: its module; sdir: see save_spirv_session. */
static void save_spirv(uint64_t h, const uint32_t *code, size_t size, VkShaderModule m, const char *sdir)
{
    const char *dir = vkb_pcache_dir();
    if (!dir || !h) return;
    code_entry *e = code ? NULL : code_of_module_locked(m);
    if (!code && !e) e = code_find(h);
    if (e) {
        code = e->code;
        size = e->size;
    }
    if (!code) return;
    save_spirv_session(sdir, h, code, size);
    char path[700];
    if (vkb_cache_subdir("stuck-spirv") != 0) { /* the cache directory made again if it was removed */
        vkb_cache_write_failed("stuck-spirv", errno);
        return;
    }
    snprintf(path, sizeof(path), "%s/stuck-spirv/h-%016llx.spv", dir, (unsigned long long)h);
    if (access(path, F_OK) == 0) return;
    FILE *f = fopen(path, "wb");
    if (!f) {
        vkb_cache_write_failed("stuck-spirv", errno);
        return;
    }
    int ok = fwrite(code, 1, size, f) == size;
    int err = errno;
    if (fclose(f) != 0 && ok) {
        ok = 0;
        err = errno;
    }
    if (!ok) {
        unlink(path); /* a short one would be taken for the whole module */
        vkb_cache_write_failed("stuck-spirv", err);
    }
}

static void stages_text(const uint64_t *h, const uint32_t *stage, uint32_t n, char *out, size_t cap)
{
    size_t o = 0;
    out[0] = 0;
    for (uint32_t i = 0; i < n && o + 32 < cap; i++)
        o += (size_t)snprintf(out + o, cap - o, "%s0x%x=h-%016llx", i ? " " : "", stage ? stage[i] : 0, (unsigned long long)h[i]);
}

/* 0: not known; else FB_* + 1. */
static int is_stuck(const uint64_t *h, uint32_t n)
{
    int hit = 0;
    pthread_mutex_lock(&watch_lock);
    for (uint32_t k = 0; k < nstuck && !hit; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == h[i] && h[i];
        /* m=5 t=1: built when the driver was asked again with the ordinary limit: no longer stuck */
        if (same == n && n) hit = stuck_mode[k] == FB_SLOW && stuck_tries[k] <= 1 ? 0 : stuck_mode[k] + 1;
    }
    pthread_mutex_unlock(&watch_lock);
    return hit;
}

/* For a failed compute pipeline due another try in this run (marked as tried), or a slow one: its
 * tries so far (the limit is the base doubled that many times); 0 otherwise. */
static int stuck_tries_take(const uint64_t *key, uint32_t n, int mode)
{
    int tries = 0;
    pthread_mutex_lock(&watch_lock);
    for (uint32_t k = 0; k < nstuck && !tries; k++) {
        if (stuck_n[k] != n || stuck_mode[k] != mode) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same != n || !n) continue;
        if (stuck_crash[k] == 1) break; /* the run after the crash: its stand-in, no try */
        if (mode == FB_FAIL && (stuck_retried[k] || stuck_tries[k] >= RETRY_MAX)) break;
        /* a graphics pipeline that got the LUT stand-in (UE4 CombineLUTs): one try in a later run, with twice the limit */
        if (mode == FB_LUT && (stuck_retried[k] || stuck_tries[k] >= 2)) break;
        /* the constant-colour stand-in draws wrong: up to the compute limit; one that ran out of time ends this run's */
        if (mode == FB_STANDIN && (stuck_retried[k] || stuck_tries[k] >= RETRY_MAX || __atomic_load_n(&retry_cut, __ATOMIC_RELAXED) ||
                                   __atomic_exchange_n(&retry_busy, 1, __ATOMIC_ACQ_REL)))
            break;
        stuck_retried[k] = 1;
        tries = stuck_tries[k] > 0 ? stuck_tries[k] : 1;
    }
    pthread_mutex_unlock(&watch_lock);
    return tries;
}

/* key: per stage, SPIR-V hash ^ entry/specialization hash. note: a comment for the file (NULL:
 * not written, as when loading it). */
/* Stuck graphics pipelines that no fallback built, asked of the driver again this run (once each) */
#define RETRIED_MAX 256
static uint64_t retried[RETRIED_MAX];
static uint32_t nretried;
static pthread_mutex_t retried_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t tried_key(const uint64_t *key, uint32_t nh)
{
    uint64_t k = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < nh; i++) k = (k ^ key[i]) * 0x100000001b3ull;
    return k;
}
/* Stuck pipelines the driver built when asked again: the rest of this run, the driver as usual */
static uint64_t healed[RETRIED_MAX];
static uint32_t nhealed;
static int is_healed(const uint64_t *key, uint32_t nh)
{
    uint64_t k = tried_key(key, nh);
    int found = 0;
    pthread_mutex_lock(&retried_lock);
    for (uint32_t i = 0; i < nhealed && !found; i++) found = healed[i] == k;
    pthread_mutex_unlock(&retried_lock);
    return found;
}
static void heal(const uint64_t *key, uint32_t nh)
{
    uint64_t k = tried_key(key, nh);
    pthread_mutex_lock(&retried_lock);
    if (nhealed < RETRIED_MAX) healed[nhealed++] = k;
    pthread_mutex_unlock(&retried_lock);
}
static __thread int tls_retrying; /* inside the one retry: the stuck list is not read */
static __thread int tls_retry_cut; /* the watchdog cut the retry off: what came back is a fallback */

/* 1: not tried this run (now marked); a pipeline that got stuck in this run counts as tried */
static int retry_once(const uint64_t *key, uint32_t nh)
{
    uint64_t k = tried_key(key, nh);
    int fresh = 1;
    pthread_mutex_lock(&retried_lock);
    for (uint32_t i = 0; i < nretried && fresh; i++) fresh = retried[i] != k;
    if (fresh) {
        if (nretried < RETRIED_MAX) retried[nretried++] = k;
        else fresh = 0; /* past the cap: the fallbacks' answer stands */
    }
    pthread_mutex_unlock(&retried_lock);
    return fresh;
}

/*
 * Bad fragment stages (bst_*, <cache dir>/bad-stages). The stuck list is keyed by a whole pipeline, all its stages and their
 * specialization, so a fragment shader that crashed the driver was asked of it again in every other pairing: a player log
 * (Forza Horizon 4, Mali-G925 r49p1, two uploads) had fragment shader h-acb315bb1873bc3b fault CONTAINED in one run, and the
 * next run died on the driver's compiler thread with that shader in flight beside ANOTHER vertex shader. Now:
 *   - a contained compile crash (the fault on the compiling thread itself: that compile's doing) condemns its pipeline's
 *     fragment shader (SPIR-V code hash) on this device + driver, in this run at once and in later runs;
 *   - a crash on the driver's compiler thread condemns the fragment shaders of the compiles then in flight only at a second
 *     such fault (another run, or later in this one): two were in flight in the player log, one of them innocent;
 *   - a later graphics pipeline with a condemned fragment shader and OTHER stages gets the constant-colour stand-in for it
 *     at once, without asking the driver, one line per hit naming the shader. A pipeline with the very stages that crashed
 *     (another specialization) is still the driver's: the stuck list covers the exact pipeline, and a crash can hang on the
 *     specialization (host tests mark pipelines that way). Only the fragment stage: the stand-in replaces it and nothing
 *     else, and a vertex shader is shared by hundreds of pipelines (failing them all would empty the scene).
 * Lines: "h-<fragment shader> p-<its partners' hash> d-<device+driver> o=c|s e-<event> # note"; a new driver (an update)
 * starts clean; delete the file to retry everything. VKBRIDGE_BAD_STAGES=0: none of it.
 */
#define BST_MAX 256
#define BST_PARTS 4
typedef struct bstage {
    uint64_t fs, dkey, part[BST_PARTS], ev[2];
    int nparts, nev, contained;
} bstage;
static bstage bst[BST_MAX];
static int nbst, bst_hits_said;
static int bst_on = -1;
static char bst_path[700];
static pthread_mutex_t bst_lock = PTHREAD_MUTEX_INITIALIZER;
/* condemned vertex shaders (vsb_*, below), with their driver (device + driver build) */
static uint64_t vsb_hash[BST_MAX], vsb_dkey[BST_MAX];
static int nvsb;

static int vsb_known_locked(uint64_t vs, uint64_t dkey)
{
    for (int i = 0; i < nvsb; i++)
        if (vsb_hash[i] == vs && vsb_dkey[i] == dkey) return 1;
    return 0;
}


/* the fragment stage's code hash (0: none) and a hash of the other stages' code hashes */
static uint64_t bst_split(const uint64_t *h, const uint32_t *stg, uint32_t nh, uint64_t *part)
{
    uint64_t fs = 0, p = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < nh; i++) {
        if (stg[i] == VK_SHADER_STAGE_FRAGMENT_BIT && !fs) {
            fs = h[i];
            continue;
        }
        p = (p ^ h[i]) * 0x100000001b3ull;
        p = (p ^ stg[i]) * 0x100000001b3ull;
    }
    *part = p;
    return fs;
}

static int bst_active(const bstage *b) { return b->contained || b->nev >= 2; }

/* A pipeline with a tessellation stage: its fragment shader is not condemned for a crash. Bright Memory: Infinite on the
 * Tab S10+ (Mali-G720 r44p1): the TCS + TES faulted the compiler with no fragment stage at all (VS+TCS+TES, a depth pass),
 * then again with one, and that innocent fragment shader got the stand-in in every other pipeline it is in (wrong draws),
 * in that run and every later one. */
static int bst_tess(const uint32_t *stg, uint32_t nh)
{
    for (uint32_t i = 0; i < nh; i++)
        if (stg[i] & (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)) return 1;
    return 0;
}

/* bst_lock held */
static bstage *bst_add_locked(uint64_t fs, uint64_t part, uint64_t dkey, int contained, uint64_t ev)
{
    bstage *b = NULL;
    for (int i = 0; i < nbst && !b; i++)
        if (bst[i].fs == fs && bst[i].dkey == dkey) b = &bst[i];
    if (!b) {
        if (nbst >= BST_MAX) return NULL;
        b = &bst[nbst++];
        memset(b, 0, sizeof(*b));
        b->fs = fs;
        b->dkey = dkey;
    }
    int have = 0;
    for (int i = 0; i < b->nparts; i++) have |= b->part[i] == part;
    if (!have && b->nparts < BST_PARTS) b->part[b->nparts++] = part;
    if (contained) b->contained = 1;
    else if (b->nev < 2 && (!b->nev || b->ev[0] != ev)) b->ev[b->nev++] = ev;
    return b;
}

static void bst_load(void)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_BAD_STAGES");
    int on = !(v && *v == '0');
    const char *dir = vkb_pcache_dir();
    if (dir) snprintf(bst_path, sizeof(bst_path), "%s/bad-stages", dir);
    if (!on) VKB_INFO("bad fragment stages: off (VKBRIDGE_BAD_STAGES=0)");
    if (on && dir) {
        FILE *f = fopen(bst_path, "r");
        char line[512];
        int n = 0;
        while (f && fgets(line, sizeof(line), f)) {
            unsigned long long fs, part, dkey, ev;
            char o;
            if (sscanf(line, "h-%llx p-%llx d-%llx o=%c e-%llx", &fs, &part, &dkey, &o, &ev) != 5 || !fs) continue;
            pthread_mutex_lock(&bst_lock);
            if (o == 'v') { /* a condemned vertex shader (vsb_*) */
                if (!vsb_known_locked(fs, dkey) && nvsb < BST_MAX) vsb_hash[nvsb] = fs, vsb_dkey[nvsb] = dkey, nvsb++;
            } else
                bst_add_locked(fs, part, dkey, o == 'c', ev);
            pthread_mutex_unlock(&bst_lock);
            n++;
        }
        if (f) fclose(f);
        int act = 0;
        for (int i = 0; i < nbst; i++) act += bst_active(&bst[i]);
        if (n) VKB_WARN("bad fragment stages: %d fragment shader(s) crashed the driver in earlier runs (%d line(s)): a new pairing of them gets "
                        "the stand-in at once on that driver (%s; delete it to retry)", act, n, bst_path);
    }
    __atomic_store_n(&bst_on, on, __ATOMIC_RELEASE);
}

/* After a contained crash of a program's own pipeline (not a fallback's): its fragment shader is condemned */
static void bst_contained(vkb_guard *g, const uint64_t *h, const uint32_t *stg, uint32_t nh)
{
    if (__atomic_load_n(&bst_on, __ATOMIC_ACQUIRE) != 1 || tls_variant || !nh || vkb_bg_compile) return;
    uint64_t part, fs = bst_split(h, stg, nh, &part);
    if (!fs) return;
    if (bst_tess(stg, nh)) {
        VKB_ERR("  fragment shader h-%016llx not condemned (device %u): the pipeline has tessellation stages, which crash the driver "
                "without a fragment stage too", (unsigned long long)fs, g->t->id);
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ev = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    /* already on file as a contained crash with these very partners (the same pipeline faulting again in a later run:
     * it stays the driver's): no new line, the file does not grow a line per run */
    int known = 0;
    pthread_mutex_lock(&bst_lock);
    for (int i = 0; i < nbst && !known; i++)
        if (bst[i].fs == fs && bst[i].dkey == g->dkey && bst[i].contained)
            for (int k = 0; k < bst[i].nparts; k++) known |= bst[i].part[k] == part;
    bst_add_locked(fs, part, g->dkey, 1, ev);
    pthread_mutex_unlock(&bst_lock);
    VKB_ERR("  fragment shader h-%016llx crashed the driver in its own compile (device %u): a pipeline pairing it with other stages gets "
            "the stand-in at once, in this run and later ones (bad-stages%s)", (unsigned long long)fs, g->t->id,
            known ? "; already on file" : "");
    if (!bst_path[0] || known) return;
    if (!bst_keep_on_file()) {
        VKB_WARN("  test switch: not kept in bad-stages (VKBRIDGE_TEST_FAULT_EVERY made this fault; later runs compile h-%016llx for real)",
                 (unsigned long long)fs);
        return;
    }
    FILE *f = fopen(bst_path, "a");
    if (!f) {
        vkb_cache_write_failed("bad-stages", errno);
        return;
    }
    fprintf(f, "h-%016llx p-%016llx d-%016llx o=c e-%016llx # contained compile crash, device %u\n", (unsigned long long)fs,
            (unsigned long long)part, (unsigned long long)g->dkey, (unsigned long long)ev, g->t->id);
    if (fclose(f) != 0) vkb_cache_write_failed("bad-stages", errno);
}

/* In this run, for a stopped compiler thread (cpark_after): the fragment shaders in flight at its fault, one event */
static void bst_suspect(uint64_t fs, uint64_t part, uint64_t dkey, uint64_t ev, int certain)
{
    if (__atomic_load_n(&bst_on, __ATOMIC_ACQUIRE) != 1 || !fs) return;
    pthread_mutex_lock(&bst_lock);
    bstage *b = bst_add_locked(fs, part, dkey, certain, ev);
    int now_on = b && bst_active(b);
    pthread_mutex_unlock(&bst_lock);
    if (now_on)
        VKB_ERR("  fragment shader h-%016llx was in flight at %s of the driver's compiler thread: a pipeline pairing it "
                "with other stages gets the stand-in at once (bad-stages)", (unsigned long long)fs,
                certain ? "a crash, the only compile in flight," : "a second crash");
}

/* 1: a condemned fragment shader with other stages than any it crashed with (*fs: the shader) */
static int bst_hit(const vkb_guard *g, const uint64_t *h, const uint32_t *stg, uint32_t nh, uint64_t *fsout)
{
    if (__atomic_load_n(&bst_on, __ATOMIC_ACQUIRE) != 1 || !__atomic_load_n(&nbst, __ATOMIC_ACQUIRE) || !nh) return 0;
    uint64_t part, fs = bst_split(h, stg, nh, &part);
    if (!fs) return 0;
    int hit = 0;
    pthread_mutex_lock(&bst_lock);
    for (int i = 0; i < nbst && !hit; i++) {
        const bstage *b = &bst[i];
        if (b->fs != fs || b->dkey != g->dkey || !bst_active(b)) continue;
        int same = 0;
        for (int k = 0; k < b->nparts; k++) same |= b->part[k] == part;
        hit = !same;
    }
    pthread_mutex_unlock(&bst_lock);
    *fsout = fs;
    return hit;
}

/* condemned vertex stages (bad-stages lines with o=v, by stage key: code, entry and specialization, as the stuck list keys a
 * stage: another specialization of the shader is still the driver's): a vertex stage whose constant-colour stand-in crashed the driver too
 * (Forza Horizon 4 on a Mali-G925 r49p1, a player log: two of them, in every pairing). Every vertex + fragment pipeline with one on
 * that driver gets FB_VSSTANDIN at once. A build before this one reads such a line as one suspect event of a fragment shader with
 * that hash, which no fragment shader has (a vertex shader's code): nothing changes for it. */
static int vs_fs_only(const uint32_t *stg, uint32_t nh, uint32_t *vs);

static void vsb_condemn(vkb_guard *g, uint64_t vs)
{
    if (!vs) return;
    pthread_mutex_lock(&bst_lock);
    int known = vsb_known_locked(vs, g->dkey);
    if (!known && nvsb < BST_MAX) vsb_hash[nvsb] = vs, vsb_dkey[nvsb] = g->dkey, __atomic_store_n(&nvsb, nvsb + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&bst_lock);
    if (known || __atomic_load_n(&bst_on, __ATOMIC_ACQUIRE) != 1 || !bst_path[0] || !bst_keep_on_file()) return;
    FILE *f = fopen(bst_path, "a");
    if (!f) {
        vkb_cache_write_failed("bad-stages", errno);
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(f, "h-%016llx p-0000000000000000 d-%016llx o=v e-%016llx # vertex stage key: its constant-colour stand-in crashed the driver too, "
            "device %u\n", (unsigned long long)vs, (unsigned long long)g->dkey,
            (unsigned long long)((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec), g->t->id);
    if (fclose(f) != 0) vkb_cache_write_failed("bad-stages", errno);
}

/* 1: a vertex + fragment pipeline whose vertex shader is condemned on this driver (*vsout: the shader) */
static int vsb_hit(const vkb_guard *g, const uint64_t *h, const uint64_t *key, const uint32_t *stg, uint32_t nh, uint64_t *vsout)
{
    uint32_t vi = 0;
    if (__atomic_load_n(&bst_on, __ATOMIC_ACQUIRE) != 1 || !__atomic_load_n(&nvsb, __ATOMIC_ACQUIRE) || !vs_fs_only(stg, nh, &vi)) return 0;
    pthread_mutex_lock(&bst_lock);
    int hit = vsb_known_locked(key[vi], g->dkey);
    pthread_mutex_unlock(&bst_lock);
    *vsout = h[vi];
    return hit;
}

/* The crash-suspect state of a listed pipeline (stuck_crash), 0 if none */
static int crash_of(const uint64_t *key, uint32_t n)
{
    int x = 0;
    pthread_mutex_lock(&watch_lock);
    for (uint32_t k = 0; k < nstuck && n; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) {
            x = stuck_crash[k];
            break;
        }
    }
    pthread_mutex_unlock(&watch_lock);
    return x;
}

static void add_stuck_x(const uint64_t *key, uint32_t n, int mode, int tries, int crash, const char *note);
static void add_stuck(const uint64_t *key, uint32_t n, int mode, int tries, const char *note)
{
    add_stuck_x(key, n, mode, tries, 0, note);
}

/* FB_ICB on a listed failed pipeline: tried once (i=1); with a note the line is written now, before the try */
static void icb_mark(const uint64_t *key, uint32_t n, const char *note)
{
    int k, mode = FB_FAIL, tries = 1, crash = 0;
    pthread_mutex_lock(&watch_lock);
    for (k = 0; k < (int)nstuck; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) break;
    }
    if (k < (int)nstuck) stuck_icb[k] = 1, mode = stuck_mode[k], tries = stuck_tries[k], crash = stuck_crash[k];
    pthread_mutex_unlock(&watch_lock);
    if (note && k < (int)nstuck) add_stuck_x(key, n, mode, tries, crash, note);
}

/* t= in the file. An FB_INLINE line is written as m=2 (the stand-in) with its tries SPENT (RETRY_MAX): a build before FB_INLINE reads it as a
 * stand-in it must not ask again, so a player who goes back to it gets the stand-in at once instead of the full compile timeout at every
 * launch ( 12-10: s8h3 on the G925 tablet read 'm=2 t=1 f=1' as a stand-in to retry, W3's water 40 s per launch,  05:07).
 * This build reads m=2 f=1 back as FB_INLINE and does not count its tries. */
static int file_tries(int mode, int tries) { return mode == FB_INLINE && tries < RETRY_MAX ? RETRY_MAX : tries; }

/* m= in the file: FB_INLINE is written as what an older build should give it, the neutral LUT (m=4) for a UE4 LUT pipeline, else the
 * constant-colour stand-in (m=2); this build reads either back with f=1 as FB_INLINE */
static int file_mode(int mode, int lut) { return mode == FB_INLINE ? (lut ? FB_LUT : FB_STANDIN) : mode; }

/* FB_INLINE asked once and not built (f=2): not asked that way again; with a note the line is written now */
static void inl_mark(const uint64_t *key, uint32_t n, const char *note)
{
    int k, mode = FB_STANDIN, tries = 1, crash = 0;
    pthread_mutex_lock(&watch_lock);
    for (k = 0; k < (int)nstuck; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) break;
    }
    int lut = 0;
    if (k < (int)nstuck) lut = stuck_inl[k] == 3, stuck_inl[k] = 2, mode = stuck_mode[k], tries = stuck_tries[k], crash = stuck_crash[k];
    pthread_mutex_unlock(&watch_lock);
    if (note && k < (int)nstuck) add_stuck_x(key, n, file_mode(mode, lut), tries, crash, note);
}

static int inl_failed(const uint64_t *key, uint32_t n)
{
    int r = 0;
    pthread_mutex_lock(&watch_lock);
    for (uint32_t k = 0; k < nstuck && !r; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        r = same == n && stuck_inl[k] == 2;
    }
    pthread_mutex_unlock(&watch_lock);
    return r;
}

/* VKBRIDGE_COMPILE_INLINE (default 1; 0: off): a graphics pipeline the driver never finishes is asked once more with every function of
 * its modules inlined (FB_INLINE) before the constant-colour stand-in; a listed stand-in one (m=2) gets that one try too */
static int inline_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_COMPILE_INLINE");
        v = !(e && *e && !strcmp(e, "0"));
    }
    return v;
}

static int icb_tried(const uint64_t *key, uint32_t n)
{
    int r = 0;
    pthread_mutex_lock(&watch_lock);
    for (uint32_t k = 0; k < nstuck && n; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) {
            r = stuck_icb[k];
            break;
        }
    }
    pthread_mutex_unlock(&watch_lock);
    return r;
}

static int stuck_find_locked(const uint64_t *key, uint32_t n)
{
    for (uint32_t k = 0; k < nstuck && n; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) return (int)k;
    }
    return -1;
}

static void crash_layout_set(const uint64_t *key, uint32_t n, uint64_t layout)
{
    pthread_mutex_lock(&watch_lock);
    int k = stuck_find_locked(key, n);
    if (k >= 0) stuck_crash_layout[k] = layout;
    pthread_mutex_unlock(&watch_lock);
}

static uint64_t crash_layout_of(const uint64_t *key, uint32_t n)
{
    pthread_mutex_lock(&watch_lock);
    int k = stuck_find_locked(key, n);
    uint64_t l = k >= 0 ? stuck_crash_layout[k] : 0;
    pthread_mutex_unlock(&watch_lock);
    return l;
}

static void dkey_set(const uint64_t *key, uint32_t n, uint64_t dkey)
{
    pthread_mutex_lock(&watch_lock);
    for (uint32_t k = 0; k < nstuck && n; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) {
            stuck_dkey[k] = dkey;
            break;
        }
    }
    pthread_mutex_unlock(&watch_lock);
}

/* A crash suspect met on a device: a line without a driver build is stamped with this one (written, nothing asked); one whose
 * tries ran out (t >= RETRY_MAX, or x=3) on ANOTHER driver build gets one more try in this run (x=2, t one short of the limit); a
 * line with tries left is stamped by its try's own line. 1:
 * that try is owed now. */
static int crash_driver_check(const uint64_t *key, uint32_t n, uint64_t dkey, const uint64_t *h, const uint32_t *stg, const char *call)
{
    int k, stamp = 0, retry = 0, mode = FB_FAIL, tries = 1, crash = 0;
    if (!dkey || !n) return 0;
    pthread_mutex_lock(&watch_lock);
    for (k = 0; k < (int)nstuck; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) break;
    }
    if (k < (int)nstuck && stuck_crash[k] >= 2) {
        int spent = stuck_crash[k] == 3 || (stuck_mode[k] == FB_FAIL && stuck_tries[k] >= RETRY_MAX);
        if (!stuck_dkey[k]) stamp = spent; /* one with tries left is stamped by its own try's line */
        else if (stuck_dkey[k] != dkey && spent) {
            retry = 1;
            stuck_crash[k] = 2, stuck_tries[k] = RETRY_MAX - 1, stuck_retried[k] = 0;
        }
        mode = stuck_mode[k], tries = stuck_tries[k], crash = stuck_crash[k];
    }
    pthread_mutex_unlock(&watch_lock);
    if (!stamp && !retry) return 0;
    char st[400], note[560];
    stages_text(h, stg, n, st, sizeof(st));
    if (retry) {
        VKB_WARN("%s stage h-%016llx: the driver changed since it crashed on it: asked once more without optimisation", call, (unsigned long long)h[0]);
        snprintf(note, sizeof(note), "%s, stages %s, the driver changed since it crashed on it: one more try", call, st);
    } else
        snprintf(note, sizeof(note), "%s, stages %s, its driver build noted", call, st);
    add_stuck_x(key, n, mode, tries, crash, note); /* the line takes this driver (tls_dkey) */
    return retry;
}

/* A crash suspect (x=1) given its stand-in or failure in this run: x=2 (written once), a later run asks again */
static void crash_given(const uint64_t *key, uint32_t n, int mode, const uint64_t *h, const uint32_t *stg, const char *call)
{
    int first = 0;
    pthread_mutex_lock(&watch_lock);
    for (uint32_t k = 0; k < nstuck && n; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) {
            if (stuck_crash[k] == 1) stuck_crash[k] = 2, stuck_retried[k] = 1, first = 1;
            break;
        }
    }
    pthread_mutex_unlock(&watch_lock);
    if (!first) return;
    char st[400], note[480];
    stages_text(h, stg, n, st, sizeof(st));
    snprintf(note, sizeof(note), "%s, stages %s, given at once after the driver's crash; asked again in a later run", call, st);
    add_stuck_x(key, n, mode, 1, 2, note);
}

/* the no-poison fix: a graphics pipeline whose own compile crashed the driver (counted, not to be asked again alone): a crash suspect (x=1), so a
 * game that asks for it again (Forza Horizon 4: the same failed pipeline 2-8 times in a second) gets its constant-colour stand-in at
 * once instead of another crash of the driver, in this run and the next (stuck-pipelines), then one try in a later run (crash_given).
 * Without it each ask was one more crash toward POISON_AT. Once per pipeline. */
static void crash_list(vkb_guard *g, const uint64_t *key, uint32_t nh, const uint64_t *h, const uint32_t *stg)
{
    if (!key || !nh || tls_variant || vkb_bg_compile || !g) return;
    if (crash_of(key, nh)) return;
    char st[400], note[480];
    stages_text(h, stg, nh, st, sizeof(st));
    snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, its own compile crashed the driver (device %u)", st, g->t->id);
    add_stuck_x(key, nh, FB_STANDIN, 1, 1, note);
    VKB_ERR("  pipeline (stages %s): asked again, its stand-in at once, not the driver (this run and the next; stuck-pipelines)", st);
}

static void add_stuck_x(const uint64_t *key, uint32_t n, int mode, int tries, int crash, const char *note)
{
    if (!n) return;
    /* the device's cache wedged the driver (a contained crash, then this): not this pipeline's doing, nothing noted
     * (server_pcache.c set the cache aside; the next run builds it as any other) */
    if (note && vkb_pcache_aside(vkb_srv_current_table())) {
        static int told;
        if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
            VKB_WARN("compile watchdog: pipelines that time out on a device whose pipeline cache wedged the driver are not noted as stuck (%s)", note);
        return;
    }
    if (note) retry_once(key, n); /* stuck in this run: not asked again before the next */
    pthread_mutex_lock(&watch_lock);
    int k;
    for (k = 0; k < (int)nstuck; k++) {
        if (stuck_n[k] != n) continue;
        uint32_t same = 0;
        for (uint32_t i = 0; i < n; i++) same += stuck[k][i] == key[i];
        if (same == n) break;
    }
    if (k == (int)nstuck && nstuck < STUCK_MAX) {
        memcpy(stuck[nstuck], key, n * sizeof(*key));
        stuck_retried[nstuck] = note != NULL; /* one that failed in this run waits for the next */
        stuck_n[nstuck++] = n;
    }
    /* a crash suspect whose compile was cut off in the run that stopped the driver's compiler thread (its caller went on with
     * the fallback): still a crash suspect, the x= state kept (a built one, m=5, leaves it as before) */
    if (k < (int)nstuck && note && !crash && mode != FB_SLOW && stuck_crash[k]) crash = stuck_crash[k];
    /* a crash suspect kept for good (x=3, tries spent: VKBRIDGE_DRIVER_CRASH_ALONE or asked again and in flight) stays for good when the
     * compile watchdog then cuts its call off in the same run (that line says tries 1; before, the run asked the driver again at once) */
    if (k < (int)nstuck && note && mode != FB_SLOW && stuck_crash[k] == 3 && crash == 3 && stuck_tries[k] >= RETRY_MAX && tries < RETRY_MAX)
        tries = stuck_tries[k];
    if (k < (int)nstuck) stuck_mode[k] = mode, stuck_tries[k] = tries, stuck_crash[k] = (unsigned char)crash; /* the last word wins (a later line in the file too) */
    if (k < (int)nstuck && mode == FB_INLINE && (tls_inl_lut || stuck_inl[k] == 3)) stuck_inl[k] = 3; /* inlined, a LUT pipeline */
    else if (k < (int)nstuck && mode == FB_INLINE && stuck_inl[k] != 2) stuck_inl[k] = 0;
    if (k < (int)nstuck && note && crash && tls_dkey) stuck_dkey[k] = tls_dkey; /* written on this driver build */
    pthread_mutex_unlock(&watch_lock);
    const char *dir = vkb_pcache_dir();
    if (!note || !dir) return;
    if (crash && !bst_keep_on_file()) return; /* a crash VKBRIDGE_TEST_FAULT_EVERY made: in this run only, never on file */
    char path[700];
    snprintf(path, sizeof(path), "%s/" STUCK_FILE, dir);
    int gone = access(path, F_OK) != 0;
    FILE *f = fopen(path, "a");
    if (!f && errno == ENOENT && vkb_cache_dir_ensure()) f = fopen(path, "a"); /* the cache directory was removed */
    if (!f) {
        vkb_cache_write_failed(STUCK_FILE, errno);
        return;
    }
    if (gone) {
        /* A new file: what this run knew from the old one (removed with the cache directory, or
         * never written) goes back in, so the next start does not wait on those compiles again. */
        pthread_mutex_lock(&watch_lock);
        for (int j = 0; j < (int)nstuck; j++) {
            if (j == k) continue;
            for (uint32_t i = 0; i < stuck_n[j]; i++) fprintf(f, "%sk-%016llx", i ? "," : "", (unsigned long long)stuck[j][i]);
            fprintf(f, " m=%d v=%d t=%d", file_mode(stuck_mode[j], stuck_inl[j] == 3), STUCK_VERSION, file_tries(stuck_mode[j], stuck_tries[j]));
            if (stuck_crash[j]) fprintf(f, " x=%d", stuck_crash[j]);
            if (stuck_icb[j]) fprintf(f, " i=1");
            if (stuck_mode[j] == FB_INLINE) fprintf(f, " f=1");
            else if (stuck_inl[j] == 2) fprintf(f, " f=2");
            if (stuck_crash[j] && stuck_dkey[j]) fprintf(f, " d-%016llx", (unsigned long long)stuck_dkey[j]);
            fprintf(f, " # %s: known before the file was removed\n", fb_names[stuck_mode[j]]);
        }
        pthread_mutex_unlock(&watch_lock);
    }
    for (uint32_t i = 0; i < n; i++) fprintf(f, "%sk-%016llx", i ? "," : "", (unsigned long long)key[i]);
    fprintf(f, " m=%d v=%d t=%d", file_mode(mode, k < (int)nstuck && stuck_inl[k] == 3), STUCK_VERSION, file_tries(mode, tries));
    if (crash) fprintf(f, " x=%d", crash);
    if (k < (int)nstuck && stuck_icb[k] && mode == FB_FAIL) fprintf(f, " i=1");
    if (mode == FB_INLINE) fprintf(f, " f=1");
    else if (k < (int)nstuck && stuck_inl[k] == 2) fprintf(f, " f=2");
    if (crash && k < (int)nstuck && stuck_dkey[k]) fprintf(f, " d-%016llx", (unsigned long long)stuck_dkey[k]);
    fprintf(f, " # %s: %s\n", fb_names[mode], note);
    int ok = fflush(f) == 0 && !ferror(f);
    int e = errno;
    if (fclose(f) != 0 && ok) {
        ok = 0;
        e = errno;
    }
    if (!ok) vkb_cache_write_failed(STUCK_FILE, e);
}

static int stuck_applied = -1;
/* One list file's lines into the stuck table (the parse v0.5.6 had, for the lines it understands). 1: the file was there. */
static int load_stuck_file(const char *path)
{
    char line[700];
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *m = strstr(line, "m="), *ver = strstr(line, "v="), *t = strstr(line, "t="), *x = strstr(line, " x="), *ic = strstr(line, " i=");
        char *fi = strstr(line, " f=");
        int fval = fi ? atoi(fi + 3) : 0;
        char *dk = strstr(line, " d-");
        uint64_t ldkey = dk ? strtoull(dk + 3, NULL, 16) : 0;
        if (!m || !ver || atoi(ver + 2) < STUCK_VERSION) continue; /* an older fallback list chose it: tried again */
        int mode = atoi(m + 2), tries = t ? atoi(t + 2) : 1, crash = x ? atoi(x + 3) : 0;
        if (crash < 0 || crash > 3) crash = 0;
        *m = 0;
        if (mode < FB_FAIL || mode >= FB_COUNT) mode = FB_FAIL;
        int lut_inl = mode == FB_LUT && fval == 1;
        if ((mode == FB_STANDIN || mode == FB_LUT) && fval == 1) mode = FB_INLINE; /* written as m=2 f=1 (m=4 f=1 for a UE4 LUT pipeline) */
        uint64_t h[STAGES_MAX];
        uint32_t n = 0;
        for (char *p = line; *p && n < STAGES_MAX;) {
            while (*p == ',' || *p == ' ' || *p == 'k' || *p == '-') p++;
            char *end;
            unsigned long long v = strtoull(p, &end, 16);
            if (end == p) break;
            h[n++] = v;
            p = end;
        }
        tls_inl_lut = lut_inl;
        add_stuck_x(h, n, mode, tries, crash, NULL);
        tls_inl_lut = 0;
        if (ic && atoi(ic + 3) == 1) icb_mark(h, n, NULL);
        if (fval == 2) inl_mark(h, n, NULL);
        if (ldkey) dkey_set(h, n, ldkey);
    }
    fclose(f);
    return 1;
}

/* What the list says, once, in the log (path: the list this build writes). */
static void stuck_report(const char *path)
{
    for (uint32_t k = 0; k < nstuck; k++) {
        if (stuck_crash[k] != 1 && stuck_crash[k] != 3) continue;
        char keys[200];
        int o = 0;
        keys[0] = 0;
        for (uint32_t i = 0; i < stuck_n[k] && o < (int)sizeof(keys) - 24; i++) o += snprintf(keys + o, sizeof(keys) - (size_t)o, "%sk-%016llx", i ? "," : "", (unsigned long long)stuck[k][i]);
        const char *what = stuck_mode[k] == FB_FAIL ? "fails at once" : "gets its stand-in at once";
        if (stuck_crash[k] == 1)
            VKB_WARN("pipeline %s was being compiled when the driver crashed in an earlier run: it %s in this run (asked of the driver again in a later run)", keys, what);
        else
            VKB_WARN("pipeline %s crashed the driver again when it was asked again: it %s for good (delete stuck-pipelines.2 and stuck-pipelines to retry it)", keys, what);
    }
    uint32_t unbuilt = 0, lut_spun = 0;
    for (uint32_t k = 0; k < nstuck; k++) {
        unbuilt += stuck_mode[k] != FB_SLOW; /* m=5: built, by their longer limit or the ordinary one */
        if (stuck_n[k] > 1 && stuck_mode[k] == FB_LUT && stuck_tries[k] >= 2) lut_spun++;
    }
    /* A LUT stand-in's retry that built (m=5, twice tried) means the shape is slow here, not spinning: the guard stays off. Only an
     * entry of the LUT shape counts - one sharing a stage with a LUT entry; any other slow-built pipeline says nothing about it. */
    for (uint32_t k = 0; k < nstuck && !lut_spins_blocked; k++) {
        if (!(stuck_n[k] > 1 && stuck_mode[k] == FB_SLOW && stuck_tries[k] >= 2)) continue;
        for (uint32_t j = 0; j < nstuck && !lut_spins_blocked; j++) {
            if (stuck_mode[j] != FB_LUT) continue;
            for (uint32_t a = 0; a < stuck_n[k] && !lut_spins_blocked; a++)
                for (uint32_t b = 0; b < stuck_n[j]; b++)
                    if (stuck[k][a] == stuck[j][b]) {
                        lut_spins_blocked = 1;
                        break;
                    }
        }
    }
    if (lut_spun && !lut_spins_blocked) {
        lut_spins = 1;
        VKB_WARN("UE4 colour-grading LUT pipelines get their neutral stand-in at once: this driver's compiler did not finish %u of "
                 "them with twice the limit either, none built (delete %s to compile them again)", lut_spun, path);
    }
    uint32_t inl = 0;
    for (uint32_t j = 0; j < nstuck; j++) {
        if (stuck_mode[j] != FB_INLINE || stuck_inl[j] != 3) continue;
        inl++;
        for (uint32_t k = 0; k < nstuck && !lut_inl_blocked; k++)
            for (uint32_t a = 0; stuck_n[k] > 1 && stuck_mode[k] == FB_SLOW && stuck_tries[k] >= 2 && a < stuck_n[k]; a++)
                for (uint32_t b = 0; b < stuck_n[j]; b++) lut_inl_blocked |= stuck[k][a] == stuck[j][b];
    }
    if (inl && lut_inl_may()) {
        lut_inl = 1;
        VKB_WARN("UE4 colour-grading LUT pipelines are built with every function inlined at once: %u of them ran out of time here and built "
                 "that way (delete %s to compile them as they are)", inl, path);
    }
    stuck_applied = (int)unbuilt;
    if (unbuilt) VKB_WARN("%u pipeline(s) the driver never finished compiling get their fallback at once (%s, and stuck-pipelines of v0.5.6; delete both to retry them)", unbuilt, path);
}

static void load_stuck(void)
{
    const char *dir = vkb_pcache_dir();
    if (!dir) return;
    char path[700], opath[700];
    snprintf(path, sizeof(path), "%s/" STUCK_FILE, dir);
    snprintf(opath, sizeof(opath), "%s/" STUCK_FILE_V056, dir);
    snprintf(crash_path, sizeof(crash_path), "%s", path);
    /* the file v0.5.6 wrote first (nothing of this build is in it: a later word in STUCK_FILE wins) */
    int read_old = load_stuck_file(opath);
    int read_new = load_stuck_file(path);
    if (!read_old && !read_new) return;
    stuck_applied = 0; /* a list was read (the session card tells 'none' from 'read, 0 applied') */
    stuck_report(path);
}

/* the session card (server_report.c): -1 = no stuck-pipelines file read, else the pipelines it gave their fallback at once */
int vkb_guard_stuck_applied(void) { return __atomic_load_n(&stuck_applied, __ATOMIC_RELAXED); }

/* ------------------------------------------------------------------ fallbacks */

#define SPV_OP_EXTENSION 10
#define SPV_OP_CAPABILITY 17
#define SPV_OP_DECORATE 71
#define SPV_OP_EXECUTION_MODE_ID 331
#define SPV_CAP_FLOAT_CONTROLS2 6029
#define SPV_EM_FP_FAST_MATH_DEFAULT 6028
#define SPV_DEC_NO_CONTRACTION 42
#define SPV_DEC_FP_FAST_MATH_MODE 40

/* SPV_KHR_float_controls2 taken out (DXVK and vkd3d-proton emit it where the driver has
 * VK_KHR_shader_float_controls2; the Mali-G925's compiler spun on two of Stray's shaders that use
 * it, the G720 has no such extension). FPFastMathDefault goes (the default without it is what
 * every driver did before); an op marked FPFastMathMode None (exact) becomes NoContraction, the
 * decoration DXVK used for such ops before; other FPFastMathMode masks only allowed more freedom
 * and go. NULL when the module has no float_controls2. */
static uint32_t *spv_relax_fc2(const uint32_t *code, size_t size, size_t *out_size)
{
    size_t n = size / 4;
    if (n < 5 || code[0] != 0x07230203) return NULL;
    int has = 0;
    for (size_t i = 5; i < n;) {
        uint32_t wc = code[i] >> 16, op = code[i] & 0xffff;
        if (!wc || i + wc > n) return NULL;
        if (op == SPV_OP_CAPABILITY && wc >= 2 && code[i + 1] == SPV_CAP_FLOAT_CONTROLS2) has = 1;
        i += wc;
    }
    if (!has) return NULL;
    uint32_t *o = malloc(size);
    if (!o) return NULL;
    memcpy(o, code, 20);
    size_t w = 5;
    for (size_t i = 5; i < n;) {
        uint32_t wc = code[i] >> 16, op = code[i] & 0xffff;
        const uint32_t *ins = code + i;
        i += wc;
        if (op == SPV_OP_CAPABILITY && ins[1] == SPV_CAP_FLOAT_CONTROLS2) continue;
        if (op == SPV_OP_EXTENSION && wc >= 2 && !strncmp((const char *)(ins + 1), "SPV_KHR_float_controls2", (wc - 1) * 4)) continue;
        if (op == SPV_OP_EXECUTION_MODE_ID && wc >= 3 && ins[2] == SPV_EM_FP_FAST_MATH_DEFAULT) continue;
        if (op == SPV_OP_DECORATE && wc >= 3 && ins[2] == SPV_DEC_FP_FAST_MATH_MODE) {
            if (wc >= 4 && ins[3] == 0) {
                o[w++] = (3u << 16) | SPV_OP_DECORATE;
                o[w++] = ins[1];
                o[w++] = SPV_DEC_NO_CONTRACTION;
            }
            continue;
        }
        memcpy(o + w, ins, wc * 4);
        w += wc;
    }
    *out_size = w * 4;
    return o;
}

/* glslc -O: layout(location = 0) out vec4 o; void main() { o = vec4(0.5, 0.5, 0.5, 1.0); } */
static const uint32_t standin_fs[] = {
    0x07230203, 0x00010000, 0x000d000a, 0x0000000d, 0x00000000, 0x00020011, 0x00000001, 0x0006000b, 0x00000001, 0x4c534c47,
    0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001, 0x0006000f, 0x00000004, 0x00000004, 0x6e69616d,
    0x00000000, 0x00000009, 0x00030010, 0x00000004, 0x00000007, 0x00040047, 0x00000009, 0x0000001e, 0x00000000, 0x00020013,
    0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006,
    0x00000004, 0x00040020, 0x00000008, 0x00000003, 0x00000007, 0x0004003b, 0x00000008, 0x00000009, 0x00000003, 0x0004002b,
    0x00000006, 0x0000000a, 0x3f000000, 0x0004002b, 0x00000006, 0x0000000b, 0x3f800000, 0x0007002c, 0x00000007, 0x0000000c,
    0x0000000a, 0x0000000a, 0x0000000a, 0x0000000b, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8,
    0x00000005, 0x0003003e, 0x00000009, 0x0000000c, 0x000100fd, 0x00010038};

/* the stand-in vertex shader, with the constant-colour stand-in fragment shader only (FB_VSSTANDIN; it reads no input, so no
 * interface is kept). gl_Position = (2, 2, 2, 1) for every vertex, outside the clip volume: every primitive is culled and the draw
 * draws nothing; PointSize = 1 (a point list's vertex shader writes it). No inputs, no descriptors, the built-ins on plain Output
 * variables (as dxil-spirv writes them). Hand-assembled (SPIR-V 1.0):
 *   OpCapability Shader; OpMemoryModel Logical GLSL450; OpEntryPoint Vertex %1 "main" %8 %9;
 *   OpDecorate %8 BuiltIn Position; OpDecorate %9 BuiltIn PointSize; %2 void; %3 fn %2; %4 float 32; %5 vec4 %4;
 *   %6 ptr Output %5; %7 ptr Output %4; %8 var %6 Output; %9 var %7 Output; %10 = 2.0; %11 = 1.0; %12 = (%10 %10 %10 %11);
 *   %1 = OpFunction %2 None %3; OpLabel; OpStore %8 %12; OpStore %9 %11; OpReturn; OpFunctionEnd */
static const uint32_t standin_vs[] = {
    0x07230203, 0x00010000, 0x00000000, 0x0000000e, 0x00000000, 0x00020011, 0x00000001, 0x0003000e, 0x00000000, 0x00000001,
    0x0007000f, 0x00000000, 0x00000001, 0x6e69616d, 0x00000000, 0x00000008, 0x00000009, 0x00040047, 0x00000008, 0x0000000b,
    0x00000000, 0x00040047, 0x00000009, 0x0000000b, 0x00000001, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
    0x00030016, 0x00000004, 0x00000020, 0x00040017, 0x00000005, 0x00000004, 0x00000004, 0x00040020, 0x00000006, 0x00000003,
    0x00000005, 0x00040020, 0x00000007, 0x00000003, 0x00000004, 0x0004003b, 0x00000006, 0x00000008, 0x00000003, 0x0004003b,
    0x00000007, 0x00000009, 0x00000003, 0x0004002b, 0x00000004, 0x0000000a, 0x40000000, 0x0004002b, 0x00000004, 0x0000000b,
    0x3f800000, 0x0007002c, 0x00000005, 0x0000000c, 0x0000000a, 0x0000000a, 0x0000000a, 0x0000000b, 0x00050036, 0x00000002,
    0x00000001, 0x00000000, 0x00000003, 0x000200f8, 0x0000000d, 0x0003003e, 0x00000008, 0x0000000c, 0x0003003e, 0x00000009,
    0x0000000b, 0x000100fd, 0x00010038};

/* the pipeline's stages are one vertex and one fragment stage (FB_VSSTANDIN applies); *vs: the vertex stage's index */
static int vs_fs_only(const uint32_t *stg, uint32_t nh, uint32_t *vs)
{
    if (nh != 2) return 0;
    for (uint32_t i = 0; i < 2; i++)
        if (stg[i] == VK_SHADER_STAGE_VERTEX_BIT && stg[1 - i] == VK_SHADER_STAGE_FRAGMENT_BIT) {
            if (vs) *vs = i;
            return 1;
        }
    return 0;
}

/* server/shaders/ue4_lut_standin.frag (glslc -O --target-env=vulkan1.0) */
static const uint32_t lut_standin_fs[] = {
#include "ue4_lut_standin.inc"
};

typedef struct fb_build {
    VkPipelineShaderStageCreateInfo st[STAGES_MAX];
    VkShaderModule tmp[STAGES_MAX];
    uint32_t ntmp;
    unsigned icb_loads; /* FB_ICB: loads rewritten; FB_OPAQUE_LOOP: loop bounds made opaque */
    uint32_t *icb_code; /* FB_ICB / FB_OPAQUE_LOOP under =spinicb / =spinloop: the code the driver got */
    size_t icb_size;
} fb_build;

static void fb_free(vkb_guard *g, VkDevice device, fb_build *b)
{
    for (uint32_t i = 0; i < b->ntmp; i++) g->t->real.vkDestroyShaderModule(device, b->tmp[i], NULL);
    b->ntmp = 0;
    free(b->icb_code);
    b->icb_code = NULL;
}

static VkShaderModule fb_module(vkb_guard *g, VkDevice device, fb_build *b, const uint32_t *code, size_t size)
{
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (g->module(device, &ci, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    b->tmp[b->ntmp++] = m;
    return m;
}

static uint32_t *stage_code(const VkPipelineShaderStageCreateInfo *st, uint64_t h, size_t *size, int *owned)
{
    for (const VkBaseInStructure *p = st->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            *size = ((const VkShaderModuleCreateInfo *)p)->codeSize;
            *owned = 0;
            return (uint32_t *)((const VkShaderModuleCreateInfo *)p)->pCode;
        }
    *owned = 1;
    return code_get_module(st->module, h, size);
}

static uint32_t *test_stage_code(const VkPipelineShaderStageCreateInfo *st, size_t *size, int *owned)
{
    uint64_t v = 0;
    return stage_code(st, stage_hash(st, &v), size, owned);
}

/* The stages of one pipeline with the fallback applied (b->st, *nout of them); 0 when it changes
 * nothing or cannot be applied. */
static int fb_stages(vkb_guard *g, VkDevice device, const VkPipelineShaderStageCreateInfo *st, uint32_t n, const uint64_t *h, int mode,
                     fb_build *b, uint32_t *nout)
{
    if (n > STAGES_MAX) return 0;
    int changed = 0;
    b->ntmp = 0;
    b->icb_loads = 0;
    b->icb_code = NULL;
    b->icb_size = 0;
    *nout = 0;
    if (mode == FB_NOGS) {
        int vs = -1, gs = -1;
        for (uint32_t i = 0; i < n; i++) {
            if (st[i].stage == VK_SHADER_STAGE_VERTEX_BIT) vs = (int)i;
            if (st[i].stage == VK_SHADER_STAGE_GEOMETRY_BIT) gs = (int)i;
        }
        if (vs < 0 || gs < 0) return 0;
        size_t gsz = 0, vsz = 0, nsz = 0;
        int gown = 0, vown = 0;
        uint32_t *gc = stage_code(&st[gs], h[gs], &gsz, &gown), *vc = stage_code(&st[vs], h[vs], &vsz, &vown);
        uint32_t loc = 0, *nv = NULL;
        if (gc && vc && vkb_gs_layer_passthrough(gc, gsz, &loc)) nv = vkb_vs_write_layer(vc, vsz, loc, &nsz);
        if (gown) free(gc);
        if (vown) free(vc);
        if (!nv) return 0;
        VkShaderModule m = fb_module(g, device, b, nv, nsz);
        free(nv);
        if (!m) return 0;
        for (uint32_t i = 0; i < n; i++) {
            if ((int)i == gs) continue;
            b->st[*nout] = st[i];
            if ((int)i == vs) {
                b->st[*nout].module = m;
                b->st[*nout].pNext = NULL;
            }
            (*nout)++;
        }
        return 1;
    }
    for (uint32_t i = 0; i < n; i++) {
        b->st[i] = st[i];
        if (mode == FB_LUT && st[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
            size_t size = 0;
            int own = 0;
            uint32_t *code = stage_code(&st[i], h[i], &size, &own);
            int lut = code && vkb_fs_is_ue4_lut(code, size);
            if (own) free(code);
            if (!lut) break;
            VkShaderModule m = fb_module(g, device, b, lut_standin_fs, sizeof(lut_standin_fs));
            if (!m) break;
            b->st[i].module = m;
            b->st[i].pNext = NULL;
            b->st[i].pName = "main";
            b->st[i].pSpecializationInfo = NULL;
            changed = 1;
            continue;
        }
        if (mode == FB_VSSTANDIN && n == 2 && (st[i].stage == VK_SHADER_STAGE_VERTEX_BIT || st[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) &&
            st[1 - i].stage == (st[i].stage == VK_SHADER_STAGE_VERTEX_BIT ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT)) {
            int vs = st[i].stage == VK_SHADER_STAGE_VERTEX_BIT;
            VkShaderModule m = vs ? fb_module(g, device, b, standin_vs, sizeof(standin_vs)) : fb_module(g, device, b, standin_fs, sizeof(standin_fs));
            if (!m) break;
            b->st[i].module = m;
            b->st[i].pNext = NULL;
            b->st[i].pName = "main";
            b->st[i].pSpecializationInfo = NULL;
            b->st[i].flags = 0;
            changed++;
            continue;
        }
        if (mode == FB_STANDIN && st[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
            VkShaderModule m = fb_module(g, device, b, standin_fs, sizeof(standin_fs));
            if (!m) break;
            b->st[i].module = m;
            b->st[i].pNext = NULL;
            b->st[i].pName = "main";
            b->st[i].pSpecializationInfo = NULL;
            changed = 1;
            continue;
        }
        if (mode == FB_ICB) {
            size_t size = 0, rs = 0;
            int own = 0;
            unsigned loads = 0;
            const char *why = NULL;
            uint32_t *code = stage_code(&st[i], h[i], &size, &own), *icb = NULL;
            int r = code ? vkb_spv_icbdyn(code, size, &icb, &rs, &loads, &why) : 0;
            if (own) free(code);
            if (r < 0) VKB_INFO("compile fallback (icb) for stage h-%016llx: not possible (%s)", (unsigned long long)h[i], why ? why : "?");
            if (r == 1) {
                VkShaderModule m = fb_module(g, device, b, icb, rs);
                if (m) {
                    b->st[i].module = m;
                    b->st[i].pNext = NULL;
                    changed = 1;
                    b->icb_loads += loads;
                    if (test_crash == 12) { /* the host test looks at the code the driver gets */
                        free(b->icb_code);
                        b->icb_code = icb, b->icb_size = rs, icb = NULL;
                    }
                }
            }
            free(icb);
            continue;
        }
        if (mode == FB_INLINE) {
            size_t size = 0, rs = 0;
            int own = 0;
            unsigned calls = 0, funcs = 0;
            const char *why = NULL;
            uint32_t *code = stage_code(&st[i], h[i], &size, &own), *il = NULL;
            int r = code ? vkb_spv_inline_all(code, size, &il, &rs, &calls, &funcs, &why) : 0;
            if (own) free(code);
            if (r < 0) VKB_INFO("compile fallback (inline) for stage h-%016llx: not possible (%s)", (unsigned long long)h[i], why ? why : "?");
            if (r == 1) {
                VkShaderModule m = fb_module(g, device, b, il, rs);
                if (m) {
                    b->st[i].module = m;
                    b->st[i].pNext = NULL;
                    changed = 1;
                    VKB_INFO("compile fallback (inline) for stage h-%016llx: %u calls inlined, %u functions dropped", (unsigned long long)h[i], calls,
                             funcs);
                    if (test_crash == 25) { /* the host test looks at the code the driver gets */
                        free(b->icb_code);
                        b->icb_code = il, b->icb_size = rs, il = NULL;
                    }
                }
            }
            free(il);
            continue;
        }
        if (mode == FB_UNGUARD) {
            size_t size = 0, rs = 0;
            int own = 0;
            unsigned guards = 0;
            const char *why = NULL;
            uint32_t *code = stage_code(&st[i], h[i], &size, &own), *ug = NULL;
            int r = code ? vkb_spv_robust_ssbo_undo(code, size, &ug, &rs, &guards, &why) : 0;
            if (own) free(code);
            if (r < 0) VKB_INFO("compile fallback (read guard) for stage h-%016llx: not possible (%s)", (unsigned long long)h[i], why ? why : "?");
            if (r == 1) {
                VkShaderModule m = fb_module(g, device, b, ug, rs);
                if (m) {
                    b->st[i].module = m;
                    b->st[i].pNext = NULL;
                    changed = 1;
                    b->icb_loads += guards;
                }
            }
            free(ug);
            continue;
        }
        if (mode == FB_OPAQUE_LOOP) {
            size_t size = 0, rs = 0;
            int own = 0;
            unsigned bounds = 0;
            const char *why = NULL;
            uint32_t *code = stage_code(&st[i], h[i], &size, &own), *lo = NULL;
            int r = code ? vkb_spv_loopopaque(code, size, &lo, &rs, &bounds, &why) : 0;
            if (own) free(code);
            if (r < 0) VKB_INFO("compile fallback (opaque loop) for stage h-%016llx: not possible (%s)", (unsigned long long)h[i], why ? why : "?");
            if (r == 1) {
                VkShaderModule m = fb_module(g, device, b, lo, rs);
                if (m) {
                    b->st[i].module = m;
                    b->st[i].pNext = NULL;
                    changed = 1;
                    b->icb_loads += bounds;
                    if (test_crash == 24) { /* the host test looks at the code the driver gets */
                        free(b->icb_code);
                        b->icb_code = lo, b->icb_size = rs, lo = NULL;
                    }
                }
            }
            free(lo);
            continue;
        }
        if (mode != FB_RELAXED) continue;
        size_t size = 0;
        int own = 0;
        uint32_t *code = stage_code(&st[i], h[i], &size, &own);
        size_t rs = 0;
        uint32_t *relaxed = code ? spv_relax_fc2(code, size, &rs) : NULL;
        if (!relaxed && test_crash == 3 && code) { /* host test: shaders without it */
            relaxed = malloc(size);
            if (relaxed) memcpy(relaxed, code, rs = size);
        }
        if (relaxed) {
            VkShaderModule m = fb_module(g, device, b, relaxed, rs);
            if (m) {
                b->st[i].module = m;
                b->st[i].pNext = NULL;
                changed = 1;
            }
            free(relaxed);
        }
        if (own) free(code);
    }
    *nout = n;
    if (mode == FB_VSSTANDIN && changed != 2) changed = 0; /* both stages or nothing */
    if (!changed) fb_free(g, device, b);
    return changed;
}

static void cj_park_here(void *uc);
static int cj_enabled(void);
static double cj_cpu_s(clockid_t c);
static void on_timeout_sig(int sig, siginfo_t *si, void *uc)
{
    (void)si;
    cj_park_here(uc); /* a compile runner past its second limit or cut: stops here for good (returns otherwise) */
    guard_arm *a = tls_arm;
    if (!a || !a->timed_out) return;
    tls_arm = a->prev;
    a->sig = sig;
    a->addr = NULL;
    a->code = 0;
    a->pc = 0;
    siglongjmp(a->jb, 1);
}

static void cj_watch(watch_slot *w, double now, double el, double lim);
static void cj_env(void);
static void cpark_tick(double now);
static void cpark_after(void);
static int cj_park_resend(int tick);

/* libc's code (malloc and its locks live there; Android: Scudo): a runner told to stop while inside it is not stopped there
 * (a stop inside malloc would keep an allocator lock held for good: every later allocation of that pool would wait); the
 * watch signals it again 2 ms later, PARK_DEFER_MAX times, then once a tick: never stopped inside libc (the brief's rule: an
 * allocator lock held for good hangs the whole server, worse than the abort, whose crash record still saves the next start). */
#define LIBC_SEGS 4
static uintptr_t libc_lo[LIBC_SEGS], libc_hi[LIBC_SEGS];
static int libc_nseg;
static const char *libc_name;
static int libc_seg_cb(struct dl_phdr_info *info, size_t sz, void *arg)
{
    (void)sz;
    (void)arg;
    if (!info->dlpi_name || !libc_name || strcmp(info->dlpi_name, libc_name) != 0) return 0;
    for (int i = 0; i < info->dlpi_phnum && libc_nseg < LIBC_SEGS; i++)
        if (info->dlpi_phdr[i].p_type == PT_LOAD && (info->dlpi_phdr[i].p_flags & PF_X)) {
            libc_lo[libc_nseg] = (uintptr_t)info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
            libc_hi[libc_nseg] = libc_lo[libc_nseg] + info->dlpi_phdr[i].p_memsz;
            libc_nseg++;
        }
    return 1;
}
static void libc_text_find(void)
{
    Dl_info di;
    void *(*m)(size_t) = malloc;
    if (!dladdr((void *)(uintptr_t)m, &di) || !di.dli_fname) return;
    libc_name = di.dli_fname;
    dl_iterate_phdr(libc_seg_cb, NULL);
    if (!libc_nseg) VKB_INFO("compile runners: libc's code not found (%s): a stop is never deferred", libc_name);
}
static int in_libc(void *uc)
{
    uintptr_t pc = 0;
#if defined(__aarch64__)
    if (uc) pc = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.pc;
#elif defined(__x86_64__) && defined(REG_RIP)
    if (uc) pc = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    for (int i = 0; pc && i < libc_nseg; i++)
        if (pc >= libc_lo[i] && pc < libc_hi[i]) return 1;
    return 0;
}

static void *watch_main(void *arg)
{
    (void)arg;
    int park_busy = 0; /* the last tick's re-signals filled it: the next tick comes at once, no 250 ms gap in them */
    for (;;) {
        struct timespec ts = {0, park_busy ? 10000000 : 250000000};
        nanosleep(&ts, NULL);
        double now = mono_s();
        char sdir[620] = "";
        vkb_report_dir(sdir, sizeof(sdir)); /* before watch_lock (save_spirv_session) */
        pthread_mutex_lock(&watch_lock);
        long tick_anon = -2; /* read once a tick, only when a pre-cache compile is old enough to be looked at */
        for (int i = 0; i < WATCH_SLOTS; i++) {
            watch_slot *w = &slots[i];
            if (!w->used) continue;
            double el = now - w->start;
            if (w->job && w->replay && w->pipe && !w->detached && !w->mcut && grow_cut_kb > 0 && w->anon0 >= 0 && el >= 0.25) {
                if (tick_anon == -2) tick_anon = vkb_hk_anon_kb();
                if (tick_anon >= 0 && tick_anon - w->anon0 >= grow_cut_kb) {
                    w->mcut = 1;
                    w->mcut_kb = tick_anon - w->anon0;
                    w->mcut_el = el;
                }
            }
            char st[400];
            double lim = w->limit > 0 ? w->limit : w->limit < 0 ? 0 : timeout_s;
            long anow = w->anon0 >= 0 && ((el >= warn_s && !w->warned) || (lim > 0 && el >= lim && !w->mem_said)) ? vkb_hk_anon_kb() : -1;
            char mem[96] = "";
            if (anow >= 0) snprintf(mem, sizeof(mem), "; the server's memory %+ld MB since it started (%ld MB now)", (anow - w->anon0) / 1024, anow / 1024);
            if (el >= warn_s && !w->warned) {
                w->warned = 1;
                stages_text(w->hash, w->stage, w->nstages, st, sizeof(st));
                VKB_WARN("%s on device %u still running after %.1f s (the driver's compiler; stages %s)%s%s", w->call, w->device, el, st, mem,
                         lim > 0 ? "" : " - VKBRIDGE_COMPILE_TIMEOUT_S=0: not interrupted");
                for (uint32_t k = 0; k < w->nstages; k++) save_spirv(w->hash[k], w->code[k], w->size[k], w->mod[k], sdir);
            }
            if (lim > 0 && el >= lim && !w->mem_said) {
                w->mem_said = 1;
                if (mem[0])
                    VKB_WARN("%s on device %u at its limit (%.1f s): the server's memory %+ld MB since it started (%ld MB now)", w->call, w->device, el,
                             (anow - w->anon0) / 1024, anow / 1024);
            }
            if (w->job) {
                cj_watch(w, now, el, lim);
                continue;
            }
            if (w->sleepchk) {
                double c = cj_cpu_s(w->cpu);
                w->busy = c >= 0 && w->cpu_last >= 0 && now > w->at_last ? (c - w->cpu_last) / (now - w->at_last) : -1;
                w->cpu_last = c;
                w->at_last = now;
            }
            if (lim > 0 && el >= lim && timeout_sig && w->arm && !w->arm->timed_out) {
                if (w->sleepchk && w->busy >= 0 && w->busy < 0.1) {
                    /* asleep in the driver (on its own compiler threads): a jump would leave them the call's frames */
                    if (!w->asleep_said) {
                        w->asleep_said = 1;
                        stages_text(w->hash, w->stage, w->nstages, st, sizeof(st));
                        VKB_WARN("%s on device %u past its limit and asleep in the driver after %.1f s, on its calling thread (no compile "
                                 "runner free): not interrupted - the driver's own threads may still use the call's frames; it waits for "
                                 "the driver (interrupted only if it turns busy on this thread; stages %s)",
                                 w->call, w->device, el, st);
                    }
                    continue;
                }
                w->arm->timed_out = 1;
                pthread_kill(w->thread, timeout_sig);
            }
        }
        cpark_tick(now);
        pthread_mutex_unlock(&watch_lock);
        cpark_after();
        /* runners told to stop while inside libc: signalled again every 2 ms (cj_park_resend) */
        park_busy = 0;
        for (int t = 0; t < 120 && cj_park_resend(t == 0); t++) {
            struct timespec two = {0, 2000000};
            nanosleep(&two, NULL);
            park_busy = t == 119;
        }
    }
    return NULL;
}

/* preset: with the game's preset on a client's thread (a device's own limit), else server-wide */
static double timeout_for(int mode, const char **why, int preset)
{
    int src = VKB_ENV_SRC_NONE;
    const char *v = preset ? vkb_srv_env_src("VKBRIDGE_COMPILE_TIMEOUT_S", &src) : vkb_srv_env_global("VKBRIDGE_COMPILE_TIMEOUT_S");
    if (v && *v) {
        if (why)
            *why = src == VKB_ENV_SRC_PRESET_FILE      ? "VKBRIDGE_COMPILE_TIMEOUT_S, the game's preset file"
                   : src == VKB_ENV_SRC_PRESET_BUILTIN ? "VKBRIDGE_COMPILE_TIMEOUT_S, the game's built-in preset"
                                                       : "VKBRIDGE_COMPILE_TIMEOUT_S";
        return atof(v);
    }
    if (why) *why = mode == VKB_MODE_PERFORMANCE ? "performance mode" : "safe mode";
    return mode == VKB_MODE_PERFORMANCE ? TIMEOUT_PERF_S : TIMEOUT_SAFE_S;
}

double vkb_guard_timeout_s(int mode, const char **why) { return timeout_for(mode, why, 0); }

/* The switches again at each device (and probe): the mode or <cache dir>/env may have changed */
static void watch_env(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_COMPILE_WARN_S");
    warn_s = v && *v ? atof(v) : WARN_S;
    const char *why;
    double t = vkb_guard_timeout_s(vkb_mode(), &why);
    if (watch_started && t != timeout_s) VKB_INFO("compile watchdog: interrupt after %.0f s now (%s)", t, why);
    timeout_s = t;
    if (watch_started) return;
    watch_started = 1;
    cj_env();
    {
        const char *pv = vkb_srv_env_global("VKBRIDGE_COMPILER_PARK"), *sv = vkb_srv_env_global("VKBRIDGE_COMPILER_PARK_STALL_S");
        if (sv && *sv && atof(sv) > 0) cpark_stall_s = atof(sv);
        const char *iv = vkb_srv_env_global("VKBRIDGE_COMPILER_PARK_IDLE_S");
        if (iv && *iv && atof(iv) > 0) cpark_idle_s = atof(iv);
        __atomic_store_n(&cpark_on, !(pv && *pv == '0'), __ATOMIC_RELEASE);
        const char *alv = vkb_srv_env_global("VKBRIDGE_DRIVER_CRASH_ALONE"), *pev = vkb_srv_env_global("VKBRIDGE_PARK_END");
        alone_on = !(alv && *alv == '0');
        park_end_on = !(pev && *pev == '0');
        if (pv && *pv == '0') VKB_INFO("driver compiler thread stop: off (VKBRIDGE_COMPILER_PARK=0): a fault on it ends the server, as before");
        const char *av = vkb_srv_env_global("VKBRIDGE_DRIVER_ABORT");
        __atomic_store_n(&dabort_on, !(av && *av == '0'), __ATOMIC_RELEASE);
        if (av && *av == '0') VKB_INFO("driver abort in a compile: not contained (VKBRIDGE_DRIVER_ABORT=0): it ends the server, as before");
    }
    /* A real-time signal nobody else handles (ART and bionic keep the first few). */
    for (int s = SIGRTMIN + 4; s <= SIGRTMAX && !timeout_sig; s++) {
        struct sigaction old;
        if (sigaction(s, NULL, &old) != 0) continue;
        if ((old.sa_flags & SA_SIGINFO) || (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN)) continue;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_timeout_sig;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        if (sigaction(s, &sa, NULL) == 0) timeout_sig = s;
    }
    libc_text_find();
    load_stuck();
    bst_load();
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, watch_main, NULL) != 0) VKB_WARN("compile watchdog: no thread");
    pthread_attr_destroy(&at);
    VKB_INFO("compile watchdog: warn after %.0f s, interrupt after %.0f s (%s; signal %d)", warn_s, timeout_s, why, timeout_sig);
}

static watch_slot *watch_begin(guard_arm *arm, cjob *job, const char *call, uint32_t device, double limit, const uint64_t *h,
                               const uint32_t *stage, uint32_t n, const VkPipelineShaderStageCreateInfo *stages, uint32_t nst, const uint64_t *key,
                               int pipe)
{
    watch_slot *w = NULL;
    pthread_mutex_lock(&watch_lock);
    for (int i = 0; i < WATCH_SLOTS && !w; i++)
        if (!slots[i].used) w = &slots[i];
    unsigned *seq = w ? &slot_seq[w - slots] : NULL;
    if (w) {
        if (!tls_tid) tls_tid = (int)syscall(SYS_gettid);
        __atomic_store_n(seq, *seq + 1, __ATOMIC_RELAXED); /* odd: being written (snap_take) */
        __atomic_thread_fence(__ATOMIC_RELEASE);
        memset(w, 0, sizeof(*w));
        w->tid = job ? job->ctid : tls_tid;
        w->rtid = job ? tls_tid : 0;
        w->ctx = vkb_srv_current_cmd;
        {
            const vkb_srv_proc *pr = vkb_srv_current_proc();
            w->replay = pr && !strncmp(pr->comm, "fossilize_repla", 15); /* comm keeps 15 characters */
        }
        w->used = 1;
        w->thread = pthread_self();
        w->arm = arm;
        w->job = job;
        w->cpu = (clockid_t)-1;
        w->busy = -1;
        w->cpu_last = -1;
        if (job && pthread_getcpuclockid(pthread_self(), &w->cpu) != 0) w->cpu = (clockid_t)-1;
        /* a pipeline compile on its calling thread with the runners on: its CPU is looked at before the jump (watch_main) */
        if (!job && arm && pipe && cj_enabled() && pthread_getcpuclockid(pthread_self(), &w->cpu) == 0) w->sleepchk = 1;
        w->start = mono_s();
        w->anon0 = vkb_hk_anon_kb();
        w->call = call;
        w->device = device;
        w->limit = limit;
        w->nstages = n < STAGES_MAX ? n : STAGES_MAX;
        if (h) memcpy(w->hash, h, w->nstages * sizeof(*h));
        if (stage) memcpy(w->stage, stage, w->nstages * sizeof(*stage));
        if (key && pipe) {
            memcpy(w->key, key, w->nstages * sizeof(*key));
            w->trying = tls_trying || tls_limit > 0;
            __atomic_store_n(&w->pipe, pipe, __ATOMIC_RELEASE); /* last: the handler reads without the lock */
        }
        for (uint32_t i = 0; stages && i < w->nstages && i < nst; i++) {
            w->mod[i] = stages[i].module;
            for (const VkBaseInStructure *b = stages[i].pNext; b; b = b->pNext)
                if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                    w->code[i] = ((const VkShaderModuleCreateInfo *)b)->pCode;
                    w->size[i] = ((const VkShaderModuleCreateInfo *)b)->codeSize;
                }
        }
        __atomic_store_n(seq, *seq + 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&watch_lock);
    return w;
}

/*
 * From the crash handler (server_main.c on_crash), for a fault the guard did not contain: the compiles in flight
 * go in stuck-pipelines as crash suspects (x=1), so the next start gives them their stand-in at once instead of
 * dying at the same spot. a player log (Street Fighter 6, Mali-G1-Ultra r54p1) and a player log (POCO X7 Pro): SIGSEGV
 * on the driver's own "mali-compiler" thread while the game's pipelines compiled; the arm is per thread, so
 * nothing could catch it. Which faults count: SIGSEGV/SIGBUS/SIGILL/SIGFPE with the pc outside the server's own
 * code (in that player log libGLES_mali.so; a fault in our code is our bug, not the compile's), on a thread that is
 * not inside some other Vulkan call (a submit faulting in the driver is not a compile's doing); the faulting
 * thread's own compile (containment off past the process limit) counts alone. Nothing but plain reads of the
 * slots and open/write/close: no lock (the dying thread may hold none of ours, another may hold watch_lock),
 * no fsync (the page cache outlives the process). A slot read half-written gives one wrong suspect, which the
 * next runs clear (one stand-in run, one try). Nothing is written by a run that does not crash, and a kill
 * (SIGKILL: low memory, force stop) runs no handler: those leave no suspect.
 */
void vkb_guard_crash_suspects(int sig, const char *lib, int in_call, int drv_abort)
{
    if (sig != SIGSEGV && sig != SIGBUS && sig != SIGILL && sig != SIGFPE && sig != SIGABRT) return;
    if (!crash_path[0] || guard_off > 0 || !bst_keep_on_file()) return;
    if (lib && strstr(lib, "vkbridge")) return;
    if (__atomic_load_n(&cpark_release, __ATOMIC_ACQUIRE)) return; /* a stopped compiler thread let go: written at its stop */
    pthread_t self = pthread_self();
    int own = -1;
    for (int i = 0; i < WATCH_SLOTS; i++)
        if (slots[i].used && __atomic_load_n(&slots[i].pipe, __ATOMIC_ACQUIRE) && pthread_equal(slots[i].thread, self)) own = i;
    if (own < 0 && in_call) return;
    /* an abort (a player log: Scudo's 'internal map failure' inside a G925 pre-cache compile, on its runner) counts only on the
     * thread that is inside the compile itself: the pc is libc's, the driver called it; an abort anywhere else is not a compile's,
     * unless the driver called it on a thread of its own (drv_abort: vkb_guard_driver_abort; then, as a fault there, every compile in
     * flight is a suspect) */
    if (sig == SIGABRT && own < 0 && !drv_abort) return;
    /* on a thread of the driver's own: ONE compile in flight is the culprit (alone_on): for good, its fragment shader condemned */
    int inflight = 0;
    for (int i = 0; own < 0 && i < WATCH_SLOTS; i++) {
        watch_slot *w = &slots[i];
        if (!w->used || !__atomic_load_n(&w->pipe, __ATOMIC_ACQUIRE)) continue;
        uint32_t n = w->nstages < STAGES_MAX ? w->nstages : STAGES_MAX;
        int zero = !n;
        for (uint32_t k = 0; k < n; k++) zero |= !w->key[k];
        inflight += !zero;
    }
    int alone = own < 0 && inflight == 1 && alone_on;
    int fd = -1, marked = 0, again = 0, bfd = -1;
    uint64_t bev = 0;
    char said[400];
    int so = 0;
    said[0] = 0;
    for (int i = 0; i < WATCH_SLOTS; i++) {
        watch_slot *w = &slots[i];
        if (own >= 0 && i != own) continue;
        int pipe = __atomic_load_n(&w->pipe, __ATOMIC_ACQUIRE);
        if (!w->used || !pipe) continue;
        uint32_t n = w->nstages < STAGES_MAX ? w->nstages : STAGES_MAX;
        int zero = !n;
        for (uint32_t k = 0; k < n; k++) zero |= !w->key[k];
        if (zero) continue; /* a stage whose SPIR-V is not known: the list cannot match it */
        int confirmed = w->trying || alone;
        int mode = pipe == 1 ? FB_STANDIN : FB_FAIL;
        char line[900];
        int o = 0;
        for (uint32_t k = 0; k < n && o < (int)sizeof(line) - 24; k++) o += snprintf(line + o, sizeof(line) - (size_t)o, "%sk-%016llx", k ? "," : "", (unsigned long long)w->key[k]);
        char st[400];
        stages_text(w->hash, w->stage, n, st, sizeof(st));
        if (o > 0 && o < (int)sizeof(line))
            o += snprintf(line + o, sizeof(line) - (size_t)o, " m=%d v=%d t=%d x=%d # %s: %s when the driver %s (signal %d, pc in %s), %s, stages %s\n", mode,
                          STUCK_VERSION, confirmed ? RETRY_MAX : 1, confirmed ? 3 : 1, fb_names[mode], alone ? "the only compile in flight" : confirmed ? "asked again and in flight" : "in flight",
                          sig == SIGABRT ? (drv_abort ? "aborted (its own abort)" : "aborted (an allocator's abort: Scudo ...)") : "crashed", sig, lib ? lib : "?", pipe == 1 ? "vkCreateGraphicsPipelines" : "vkCreateComputePipelines", st);
        if (o <= 0 || o >= (int)sizeof(line)) continue;
        if (fd < 0) fd = open(crash_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) break;
        if (write(fd, line, (size_t)o) != o) break;
        marked++;
        /* its fragment shader: one suspect event in bad-stages (condemned at a second, bst_*) */
        if (pipe == 1 && bst_path[0] && __atomic_load_n(&bst_on, __ATOMIC_ACQUIRE) == 1 && bst_keep_on_file()) {
            uint64_t part = 0, fs = bst_tess(w->stage, n) ? 0 : bst_split(w->hash, w->stage, n, &part);
            vkb_guard *gg = w->device < MAX_TABLES ? __atomic_load_n(&guards[w->device], __ATOMIC_ACQUIRE) : NULL;
            if (fs && gg) {
                if (!bev) {
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    bev = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
                }
                char bl[200];
                int bo = snprintf(bl, sizeof(bl), "h-%016llx p-%016llx d-%016llx o=%c e-%016llx # %s at a crash on a driver thread\n",
                                  (unsigned long long)fs, (unsigned long long)part, (unsigned long long)gg->dkey, alone ? 'c' : 's',
                                  (unsigned long long)bev, alone ? "the only compile in flight" : "in flight");
                if (bfd < 0) bfd = open(bst_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
                if (bfd >= 0 && bo > 0 && bo < (int)sizeof(bl) && write(bfd, bl, (size_t)bo) != bo) {}
            }
        }
        again += confirmed && !alone;
        if (so < (int)sizeof(said) - 40) so += snprintf(said + so, sizeof(said) - (size_t)so, "%s%s", so ? "; " : "", st);
    }
    if (fd >= 0) close(fd);
    if (bfd >= 0) close(bfd);
    if (!marked) return;
    char msg[700];
    int k = snprintf(msg, sizeof(msg),
                     "vkbridge-server E   %d pipeline compile(s) in flight at this crash marked as suspects in stuck-pipelines: the next start "
                     "gives them the stand-in at once%s (stages %s)\n",
                     marked, alone ? "; the only compile in flight: it keeps it for good and its fragment shader is condemned"
                                   : again ? "; one asked again after an earlier crash keeps it for good" : "", said);
    vkb_crash_log_raw(msg, k > 0 && k < (int)sizeof(msg) ? (size_t)k : sizeof(msg) - 1);
}

/*
 * The driver's own compiler thread faulted (from the crash handler, server_main.c on_crash, after the suspects above are
 * written). A player log (Forza Horizon 4, Mali-G925 r49p1, two uploads): SIGSEGV 0x40 on thread "mali-compiler" at
 * libGLES_mali.so+0x1f16048, the pc where two compiles on the compile runners had faulted (contained) 55 s before; the run
 * after it died the same way 111 s in. That thread has no arm to jump back to (it is the driver's, not ours), and its
 * fault ended every program. Now it is stopped where it is, as a lost device's event thread is (server_lost.c): its signals
 * blocked, it sleeps in the handler, its frames and whatever it held stay. The server goes on:
 *   - the compiles in flight at the fault (one of them was waiting on that thread) are crash suspects in this run already,
 *     and their callers go on half a second after the stop with the fallback (the stand-in), as at the compile limit; the
 *     driver keeps their calls on the runners;
 *   - the memory fault watchdog starts: a call that is not a compile and gets stuck behind a lock the thread held ends its
 *     program, a second stuck program the server (as a contained memory fault's lock does);
 *   - if the driver needs that thread after all, a compile that began after the stop waits for it: one asleep in the driver
 *     (its thread's CPU under 5%) for VKBRIDGE_COMPILER_PARK_IDLE_S (2) - one with no CPU clock: in the driver
 *     VKBRIDGE_COMPILER_PARK_STALL_S (15) - lets the thread go, and it dies of its own fault as before (the suspects are not
 *     written twice). The worst case is the old outcome about 3 s later (the cut at 0.5 s, the fallback's compile, 2 s of
 *     its sleep, the watchdog's 0.25 s tick); a call that is not a compile, stuck behind what the thread held, ends its
 *     program after the memory fault watchdog's 30 s (the others go on).
 * Which faults: SIGSEGV/SIGBUS on a thread named "mali-compiler" (never one of the server's: those carry a request or are
 * ours), not inside a Vulkan call of the server, the pc in Arm's driver (host tests: outside the server). At most CPARK_MAX
 * threads; past that, as before. VKBRIDGE_COMPILER_PARK=0 or VKBRIDGE_NO_CRASH_GUARD=1: as before.
 */
void vkb_guard_compiler_park(int sig, const void *addr, uintptr_t pc, const char *lib, const char *lib_name, uintptr_t lib_off, int drv_abort)
{
    if (sig != SIGSEGV && sig != SIGBUS && !(sig == SIGABRT && drv_abort)) return;
    if (__atomic_load_n(&cpark_on, __ATOMIC_ACQUIRE) != 1 || guard_off > 0) return;
    if (__atomic_load_n(&cpark_release, __ATOMIC_ACQUIRE)) return; /* let go: it dies as before */
    if (vkb_srv_current_cmd) return;                               /* a thread serving a request: not the driver's */
    char name[17] = "";
    prctl(PR_GET_NAME, name, 0, 0, 0);
    name[16] = 0;
    if (strcmp(name, "mali-compiler") != 0) return;
    int driver = drv_abort || (lib && strstr(lib, "mali") && !strstr(lib, "vkbridge")); /* an abort: its caller was (drv_abort) */
    if (!driver && (test_crash == 7 || test_crash == 10 || test_crash == 27)) driver = lib && !strstr(lib, "vkbridge"); /* host tests: libc */
    if (!driver) return;
    if (__atomic_add_fetch(&cpark_n, 1, __ATOMIC_ACQ_REL) > CPARK_MAX) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    __atomic_store_n(&cpark_at_ns, (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, __ATOMIC_RELEASE);
    char line[600];
    int k = snprintf(line, sizeof(line),
                     "vkbridge-server E driver compiler thread %ld \"%s\" faulted (signal %d%s, address %p, pc %p %s+0x%lx): stopped where "
                     "it is, the server goes on; the compiles in flight get their fallback (if the driver needs this thread, a compile "
                     "begun after it that sleeps %.0f s in the driver lets it die of its fault as before)\n",
                     (long)syscall(SYS_gettid), name, sig, drv_abort ? ": the driver's own abort" : "", addr, (void *)pc, lib_name ? lib_name : "?",
                     (unsigned long)lib_off, cpark_idle_s);
    vkb_crash_log_raw(line, k > 0 && k < (int)sizeof(line) ? (size_t)k : sizeof(line) - 1);
    if (drv_abort) { /* the driver's own words, if it left any (bionic's "abort message") */
        char m[700];
        int mk = vkb_crashctx_abort_message(m, sizeof(m));
        if (mk > 0 && mk < (int)sizeof(m)) vkb_crash_log_raw(m, (size_t)mk);
    }
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    while (!__atomic_load_n(&cpark_release, __ATOMIC_ACQUIRE)) {
        struct timespec one = {0, 200000000};
        nanosleep(&one, NULL);
    }
    sigdelset(&all, sig);
    pthread_sigmask(SIG_SETMASK, &all, NULL); /* dies of its own signal next */
}

/*
 * A driver that calls abort() inside a compile (player logs, Mali-G2-Ultra r56p0: crash-frame #00 libc.so (abort),
 * #01 libGLES_mali.so, the same driver offset in every run, memory free; Steam's shader pre-cache reached it within 12 s of every
 * start, games reached it too, and each ended every program): its own assertion, handled as a fault of the driver is. The abort's
 * caller (vkb_crash_abort_caller, server_crashsym.c: the frame after abort()'s own) must be Arm's driver (a library named *mali*,
 * not the server): an abort from libc itself (an allocator's heap check, Scudo, FORTIFY: a damaged heap) is never one, it ends the
 * server as before. Then, from the crash handler:
 *   - on the thread inside the compile (it owns the compile's watch slot): vkb_guard_abort_fault jumps back to the call's arm as a
 *     contained fault does (the fallback, the stuck list; abort() blocked the other signals, the arm's sigsetjmp gives them back);
 *   - on the driver's own "mali-compiler" thread: the compiles in flight are suspects and the thread is stopped where it is, as
 *     after its fault (vkb_guard_compiler_park, with its rule that lets it die as before when the driver needs it);
 *   - anywhere else: as before.
 * Locks the driver held at its abort stay held, as at a contained fault. A device without such an abort runs none of this.
 * After a contained one on the compiling thread the memory fault watchdog's stall rule runs (contained()): a later call stuck on a
 * lock the abort left held ends its program, a second stuck program the server - never a silent freeze. A deterministic assertion
 * is not asked again alone (crash_retry_may's retry would only abort a second time). The abort's message, if the driver left one,
 * is quoted on the CONTAINED / stop line's detail.
 * VKBRIDGE_DRIVER_ABORT=0 or VKBRIDGE_NO_CRASH_GUARD=1: as before. Host tests: a stand-in driver library (tests/fakemali_drv.c).
 */
int vkb_guard_driver_abort(const char *caller)
{
    if (!caller || __atomic_load_n(&dabort_on, __ATOMIC_ACQUIRE) != 1 || guard_off > 0) return 0;
    const char *b = strrchr(caller, '/');
    b = b ? b + 1 : caller;
    /* never ours: the server, our layers (libVkLayer_malibridge_*), our host shims (libvkb_*) */
    return strstr(b, "mali") != NULL && !strstr(b, "vkbridge") && !strstr(b, "malibridge") && !strstr(b, "vkb_");
}

/* Before the stack walk (crash handler, every SIGABRT): only plain loads and one prctl. 1 when an abort here could be the driver's
 * own as vkb_guard_driver_abort takes it: the switch on, the guard on, and this thread inside a pipeline compile (it owns a compile
 * slot) or the driver's "mali-compiler" thread outside any request of the server. Any other abort is left to the old path untouched
 * (its crash line and suspects first, nothing walked before them). */
int vkb_guard_driver_abort_may(void)
{
    if (__atomic_load_n(&dabort_on, __ATOMIC_ACQUIRE) != 1 || guard_off > 0) return 0;
    pthread_t self = pthread_self();
    for (int i = 0; i < WATCH_SLOTS; i++)
        if (slots[i].used && __atomic_load_n(&slots[i].pipe, __ATOMIC_ACQUIRE) && pthread_equal(slots[i].thread, self)) return 1;
    if (vkb_srv_current_cmd) return 0;
    char name[17] = "";
    prctl(PR_GET_NAME, name, 0, 0, 0);
    name[16] = 0;
    return strcmp(name, "mali-compiler") == 0;
}

void vkb_guard_abort_fault(int sig, void *addr, int code, uintptr_t pc, void *uc)
{
    pthread_t self = pthread_self();
    for (int i = 0; i < WATCH_SLOTS; i++)
        if (slots[i].used && __atomic_load_n(&slots[i].pipe, __ATOMIC_ACQUIRE) && pthread_equal(slots[i].thread, self)) {
            vkb_guard_fault(sig, addr, code, pc, uc); /* returns when no arm takes it */
            return;
        }
}

/* What the compile watchdog does about a stop, each tick (watch_lock held): the stop's suspects (taken here, written by
 * cpark_after), the cut of the compiles in flight at it, the stall rule. */
#define CPARK_KEYS 16
static uint64_t cpark_key[CPARK_KEYS][STAGES_MAX];
static uint32_t cpark_kn[CPARK_KEYS];
static uint64_t cpark_kfs[CPARK_KEYS], cpark_kpart[CPARK_KEYS], cpark_kdkey[CPARK_KEYS];
static int cpark_kmode[CPARK_KEYS], cpark_kx[CPARK_KEYS], cpark_nkeys, cpark_new, cpark_cut, cpark_said_cut, cpark_let_go;
static int cpark_alone; /* the stop's suspects were ONE compile in flight (VKBRIDGE_DRIVER_CRASH_ALONE): certain, for good */
static double cpark_stuck_el;
static char cpark_stuck_call[64];
static void cpark_tick(double now)
{
    uint64_t at = __atomic_load_n(&cpark_at_ns, __ATOMIC_ACQUIRE);
    if (!at) return;
    double pat = at / 1e9;
    int n = __atomic_load_n(&cpark_n, __ATOMIC_ACQUIRE);
    if (n != cpark_seen) {
        cpark_seen = n;
        cpark_new = 1;
        int k0 = cpark_nkeys;
        for (int i = 0; i < WATCH_SLOTS; i++) {
            watch_slot *w = &slots[i];
            if (!w->used || w->start > pat) continue;
            if (w->pipe && cpark_nkeys < CPARK_KEYS) {
                uint32_t ns = w->nstages < STAGES_MAX ? w->nstages : STAGES_MAX, zero = !ns;
                for (uint32_t k = 0; k < ns; k++) zero |= !w->key[k];
                if (!zero) {
                    memcpy(cpark_key[cpark_nkeys], w->key, ns * sizeof(w->key[0]));
                    cpark_kn[cpark_nkeys] = ns;
                    cpark_kmode[cpark_nkeys] = w->pipe == 1 ? FB_STANDIN : FB_FAIL;
                    vkb_guard *gg = w->device < MAX_TABLES ? __atomic_load_n(&guards[w->device], __ATOMIC_ACQUIRE) : NULL;
                    cpark_kfs[cpark_nkeys] = w->pipe == 1 && gg ? bst_split(w->hash, w->stage, ns, &cpark_kpart[cpark_nkeys]) : 0;
                    cpark_kdkey[cpark_nkeys] = gg ? gg->dkey : 0;
                    cpark_kx[cpark_nkeys++] = w->trying ? 3 : 1;
                }
            }
        }
        cpark_alone = alone_on && cpark_nkeys - k0 == 1;
        if (cpark_alone) cpark_kx[k0] = 3;
    }
    if (now - pat >= 0.5)
        for (int i = 0; i < WATCH_SLOTS; i++) {
            watch_slot *w = &slots[i];
            if (w->used && w->start <= pat && w->job && !w->detached && !w->pcut) w->pcut = 1, cpark_cut++;
        }
    /* A compile begun after the stop that sleeps in the driver (its thread's CPU under 5% for VKBRIDGE_COMPILER_PARK_IDLE_S, 2 s):
     * waiting on the stopped thread, or on what it held - the driver needs it. One without a CPU clock (a module, a compile on
     * its calling thread): VKBRIDGE_COMPILER_PARK_STALL_S (15) in the driver. A busy one is compiling (a spin is the compile
     * limit's business, not this). */
    for (int i = 0; i < WATCH_SLOTS && !cpark_let_go; i++) {
        watch_slot *w = &slots[i];
        if (!w->used || w->start <= pat) continue;
        double c = w->cpu != (clockid_t)-1 ? cj_cpu_s(w->cpu) : -1;
        int asleep = 0;
        if (c >= 0) {
            if (w->pk_at <= 0) {
                w->pk_at = now;
                w->pk_cpu = c;
                continue;
            }
            if (now - w->pk_at < cpark_idle_s) continue;
            double busy = (c - w->pk_cpu) / (now - w->pk_at);
            if (busy >= 0.05) {
                w->pk_at = now;
                w->pk_cpu = c;
                continue;
            }
            asleep = 1;
        } else if (now - w->start < cpark_stall_s)
            continue;
        cpark_let_go = 1;
        cpark_stuck_el = now - w->start;
        snprintf(cpark_stuck_call, sizeof(cpark_stuck_call), "%s%s", w->call ? w->call : "?", asleep ? " (asleep)" : "");
    }
}

static void cpark_after(void)
{
    pthread_mutex_lock(&watch_lock);
    int fresh = cpark_new, nk = cpark_nkeys, cut = cpark_cut - cpark_said_cut, go = cpark_let_go == 1;
    uint64_t key[CPARK_KEYS][STAGES_MAX];
    uint32_t kn[CPARK_KEYS];
    int km[CPARK_KEYS], kx[CPARK_KEYS];
    uint64_t kfs[CPARK_KEYS], kpart[CPARK_KEYS], kdk[CPARK_KEYS];
    uint64_t kev = __atomic_load_n(&cpark_at_ns, __ATOMIC_ACQUIRE);
    if (fresh) {
        memcpy(kfs, cpark_kfs, sizeof(kfs));
        memcpy(kpart, cpark_kpart, sizeof(kpart));
        memcpy(kdk, cpark_kdkey, sizeof(kdk));
        memcpy(key, cpark_key, sizeof(key));
        memcpy(kn, cpark_kn, sizeof(kn));
        memcpy(km, cpark_kmode, sizeof(km));
        memcpy(kx, cpark_kx, sizeof(kx));
        cpark_new = 0;
        cpark_nkeys = 0;
    }
    cpark_said_cut = cpark_cut;
    if (go) cpark_let_go = 2;
    double el = cpark_stuck_el;
    char call[64];
    snprintf(call, sizeof(call), "%s", cpark_stuck_call);
    pthread_mutex_unlock(&watch_lock);
    if (fresh) {
        int alone_now = nk == 1 && cpark_alone; /* the only compile in flight: for good in this run too (no try: RETRY_MAX) */
        for (int i = 0; i < nk; i++) add_stuck_x(key[i], kn[i], km[i], alone_now ? RETRY_MAX : 1, kx[i], NULL); /* this run: suspects (the file has them) */
        for (int i = 0; i < nk; i++) bst_suspect(kfs[i], kpart[i], kdk[i], kev, alone_now); /* one event; alone: certain */
        VKB_ERR("driver compiler thread stopped (%d in the process): %d pipeline compile(s) in flight at its fault are crash suspects "
                "in this run too; their callers get the fallback now; a call stuck behind what it held ends its program (memory "
                "fault watchdog); a compile begun after it that sleeps %.0f s in the driver (or stays %.0f s without a CPU clock) lets it "
                "die of its fault as before",
                __atomic_load_n(&cpark_n, __ATOMIC_ACQUIRE), nk, cpark_idle_s, cpark_stall_s);
        cpark_watch_start();
    }
    if (cut > 0)
        VKB_WARN("driver compiler thread stopped: %d compile(s) in flight at its fault cut off now (their callers go on with the "
                 "fallback; the driver keeps the calls)", cut);
    if (go) {
        VKB_ERR("driver compiler thread stopped, but %s has been in the driver %.1f s since it began after the stop: the driver "
                "needs its compiler thread; it now dies of its fault as it would have", call, el);
        __atomic_store_n(&cpark_release, 1, __ATOMIC_RELEASE);
    }
}

/* F2a (VKBRIDGE_PARK_END): a contained fault in a program's own compile after the driver's compiler thread was stopped: its
 * compiles are broken from then on; the program is ended with the notice (once per program; infra never), not left to crash on */
static void park_end_check(vkb_guard *g, int mine)
{
    static int ended_pid;
    if (!park_end_on || vkb_bg_compile || !g || !g->t || !g->t->proc || g->t->proc->pid <= 0) return;
    if (!__atomic_load_n(&cpark_at_ns, __ATOMIC_ACQUIRE) || __atomic_load_n(&cpark_release, __ATOMIC_ACQUIRE)) return;
    const vkb_srv_proc *pr = g->t->proc;
    if (cap_infra(pr->comm) || __atomic_load_n(&ended_pid, __ATOMIC_ACQUIRE) == pr->pid) return;
    if (__atomic_exchange_n(&cap_ending, 1, __ATOMIC_ACQ_REL)) return;
    char why[120];
    snprintf(why, sizeof why, "its compiles fault after the driver's compiler thread was stopped (%d on this device)", mine);
    if (cap_end_start(pr, pr->pid, mine, why)) {
        __atomic_store_n(&ended_pid, pr->pid, __ATOMIC_RELEASE);
        VKB_ERR("  driver compiler thread stopped and this program's compile faulted after it: the program is ended with a notice "
                "(VKBRIDGE_PARK_END=0: it runs on)");
    } else
        __atomic_store_n(&cap_ending, 0, __ATOMIC_RELEASE);
}

/* Before the arm goes out of scope: a signal already on its way finds timed_out unset on the next
 * arm, or no arm, and returns. */
static void watch_end(watch_slot *w)
{
    if (!w) return;
    pthread_mutex_lock(&watch_lock);
    unsigned *seq = &slot_seq[w - slots];
    __atomic_store_n(seq, *seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    w->pipe = 0;
    w->used = 0;
    w->job = NULL;
    __atomic_store_n(seq, *seq + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&watch_lock);
}

/* Stage hashes of a batch: one pipeline's stages (DXVK and vkd3d-proton create one at a time);
 * of a larger batch, the first pipeline's. */
__attribute__((noinline)) static uint32_t gfx_hashes(const VkGraphicsPipelineCreateInfo *infos, uint32_t n, uint64_t *h, uint32_t *stage,
                                                     uint64_t *key)
{
    if (!n) return 0;
    uint32_t c = infos[0].stageCount < STAGES_MAX ? infos[0].stageCount : STAGES_MAX;
    for (uint32_t i = 0; i < c; i++) {
        uint64_t v;
        h[i] = stage_hash(&infos[0].pStages[i], &v);
        key[i] = h[i] ? h[i] ^ v : 0;
        stage[i] = infos[0].pStages[i].stage;
    }
    return c;
}

static void timed_out(vkb_guard *g, const char *call, const uint64_t *h, const uint64_t *key, const uint32_t *stage, uint32_t nh,
                      double el, int runner)
{
    char st[400];
    tls_cut = 1;
    stages_text(h, stage, nh, st, sizeof(st));
    VKB_ERR("TIMED OUT: %s on device %u ran %.1f s in the driver and was interrupted - the session lives "
            "(stages %s; their SPIR-V in stuck-spirv/)", call, g->t->id, el, st);
    if (runner)
        VKB_ERR("  the driver keeps the call on its compile runner (its stack, create info and objects kept until it returns; "
                "stopped for good if it is still busy at twice the limit)");
    else
        VKB_ERR("  driver locks held by the spinning compile stay held: a hang in a later driver call would be this one's doing");
    /* after a contained crash on this device: the driver may be wedged by its pipeline cache's data */
    if (__atomic_load_n(&g->crashes, __ATOMIC_RELAXED) > 0) vkb_pcache_wedged(g->t, call);
}

static void remember(const char *call, const uint64_t *h, const uint64_t *key, const uint32_t *stage, uint32_t nh, int mode)
{
    char st[400], note[480];
    stages_text(h, stage, nh, st, sizeof(st));
    snprintf(note, sizeof(note), "%s, stages %s", call, st);
    add_stuck(key, nh, mode, 1, note);
}

static VkPipelineCreationFeedbackCreateInfo *chained_feedback(const void *pnext);

/* the caller's line for a compile cut for its memory (cj_watch; tls_mcut_*): with the memory map (the limit it would have hit) */
static void mcut_line(vkb_guard *g, const char *call, const uint64_t *h, const uint32_t *stage, uint32_t nh, long kb, double el)
{
    char st[400], map[112];
    stages_text(h, stage, nh, st, sizeof(st));
    vkb_mem_map_text(map, sizeof(map));
    long now = vkb_hk_anon_kb();
    VKB_ERR("compile cut: %s from fossilize_repla on device %u grew +%ld MB in %.2f s (the server's memory %ld MB now; %s): its "
            "runner told to stop, its caller got the fallback, listed in stuck-pipelines (stages %s)",
            call, g->t->id, kb / 1024, el, now >= 0 ? now / 1024 : -1, map, st);
}
/* ------------------------------------------------------------------ compile runners */
/*
 * A compile the watchdog interrupts is not left with a jump any more: its driver call runs on a compile runner thread, and
 * at the limit only the CALLER stops waiting and goes on as before (TIMED OUT, the fallback, the stuck list), at the same
 * second. Two player logs (v0.5.6: a game on a Dimensity phone, Steam's shader pre-caching on a G925) crashed on the
 * driver's own "mali-compiler" thread 4.7 s and 0.5 s after such an interrupt: the jump abandons the driver's frames, and
 * the calling thread reuses that stack at once (the fallback compile, timed_out's own lines) or unmaps it when the
 * connection ends, so whatever the driver's worker still had there (its job, a completion record) was garbage
 * (host/compthread_test.sh imitates it). Now nothing of the call is reused while the driver may still read it:
 *   - its stack is the runner's, which keeps the call until the driver returns;
 *   - what it reads is the runner's own deep copy of the create infos (the wire encoder + decoder that already copy every
 *     create info from the client): the caller's are on its stack (fallbacks), in the request's arena (reset by the next
 *     request) or on the heap (fb_wrap), and the promote layer beneath writes the module code pointers into them before
 *     the driver call and back after it. The results (handles, creation feedback) go back only when the call ends in time;
 *   - the objects it names (shader modules, pipeline layout, render pass, pipeline cache) are not destroyed while it runs
 *     past its caller: the guard's destroy hooks do such a destroy when the runner lets go (as the async compile layer does
 *     for its queued compiles);
 *   - a device's teardown waits for its interrupted compiles to end or stop first (vkb_guard_device_settle): a program's own
 *     vkDestroyDevice / vkDestroyInstance waits bounded and then leaves the device alive (a compile still in the driver); its
 *     process's clean-up waits until they ended, so a device is never destroyed under a compile asleep in the driver.
 * A late end is logged ("ended in the driver after X s"), its pipeline destroyed. A runner still busy in the driver at twice
 * the limit AND at least CJ_PARK_FLOOR_S (20 s; VKBRIDGE_COMPILE_PARK_FLOOR_S for tests) busy (a compile that spins on the
 * calling thread: Stray on the G925, 20-40 s at the default limits) is stopped where it is: the timeout signal's handler
 * waits in sigsuspend for good (no CPU; its frames stay); one waiting on the driver's own threads costs nothing and is left
 * to end. A stopped runner never lets go. The floor: at a lowered limit (0.3 s, the G720 tablet's RE Village, T7) twice the limit
 * stopped HEALTHY compiles still busy at 0.6 s; they filled the held runners for good, and the compiles after them on the
 * calling thread were left asleep in the driver (the game froze). At the default limits (10 / 20 s) twice the limit is
 * already past the floor: nothing changes there. A late-compile thread is stopped at its cap (300 s) as before. Lowered to
 * nice 19 at the limit. A stopped runner's device is destroyed as before when it goes.
 * At most VKBRIDGE_COMPILE_HELD_MAX (8) runners are held past their callers; past that, and for a chain with a structure the
 * encoder does not know, a compile runs on the calling thread with the interrupt as before, but only while it is busy on that
 * thread at its limit (a spin of its own, Stray's): one asleep in the driver (waiting on its own compiler threads, the crash's
 * shape) is not jumped out of; it waits for the driver. Except past the cap for a vkd3d-proton compute create the guard
 * handles (where the 514 compute stand-in may be given; not on a late-compile thread): it is not compiled on its calling
 * thread at all, it gets the stand-in at once (the pool's, armed_compute; "not compiled on its calling thread"), since one
 * asleep in the driver there would never be interrupted. Graphics and other engines as before. VKBRIDGE_COMPILE_RUNNERS=0:
 * all of them run on the calling thread, as before. Shader module creation stays on the calling thread (thousands per game, a copy in most drivers).
 * Cost per pipeline create: the copy and two thread wakes (measured, the "compile runners" line at a device's end).
 */
static pthread_mutex_t cj_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cj_settle_cv = PTHREAD_COND_INITIALIZER;
static cj_runner *cj_idle;
static int cj_nidle;
static cjob *cj_jobs;
static int cj_live;     /* jobs on cj_jobs */
static int cj_held;     /* runners held past their callers (running late or stopped) */
static int cj_detached; /* of those, the ones whose objects' destroys may wait (the hooks' fast path) */
static int cj_on = -1, cj_held_max = CJ_HELD_MAX;
static double cj_park_floor = CJ_PARK_FLOOR_S;
static __thread cjob *tls_job;

static void cj_env(void)
{
    if (__atomic_load_n(&cj_on, __ATOMIC_ACQUIRE) >= 0) return;
    const char *v = vkb_srv_env_global("VKBRIDGE_COMPILE_RUNNERS");
    int on = !(v && *v == '0');
    const char *m = vkb_srv_env_global("VKBRIDGE_COMPILE_HELD_MAX");
    if (m && *m) cj_held_max = atoi(m) > 0 ? atoi(m) : 0;
    const char *f = vkb_srv_env_global("VKBRIDGE_COMPILE_PARK_FLOOR_S");
    if (f && *f) cj_park_floor = atof(f) > 0 ? atof(f) : 0;
    const char *gc = vkb_srv_env_global("VKBRIDGE_COMPILE_GROW_CUT_MB");
    if (gc && *gc) grow_cut_kb = atol(gc) > 0 ? atol(gc) * 1024L : 0;
    if (on && grow_cut_kb > 0)
        VKB_INFO("compile runners: a shader pre-caching compile (fossilize_replay) that grows the server by %ld MB is cut (its "
                 "fallback, stuck-pipelines; VKBRIDGE_COMPILE_GROW_CUT_MB=0: off)", grow_cut_kb / 1024);
    else if (on)
        VKB_INFO("compile runners: the pre-caching memory cut is off (VKBRIDGE_COMPILE_GROW_CUT_MB=0)");
    if (on)
        VKB_INFO("compile runners: pipeline compiles run on their own threads; at the limit the caller goes on and the driver keeps the call "
                 "(at most %d held; one still busy in the driver is stopped for good only past %.1f s busy and twice its limit)",
                 cj_held_max, cj_park_floor);
    else
        VKB_INFO("compile runners off (VKBRIDGE_COMPILE_RUNNERS=0): an interrupted compile is left with a jump, as before");
    __atomic_store_n(&cj_on, on, __ATOMIC_RELEASE);
}

static int cj_enabled(void) { return __atomic_load_n(&cj_on, __ATOMIC_ACQUIRE) == 1; }

/* In the timeout signal's handler: a runner told to stop (cj_watch) waits here for good. Plain loads and stores. Inside libc
 * (malloc may hold its locks there) it is not stopped: it counts the deferral and returns, and the watch signals it again 2 ms
 * later (cj_park_resend) until it is outside libc or leaves the driver. Never stopped inside libc. */
static void cj_park_here(void *uc)
{
    cjob *j = tls_job;
    if (!j || !j->park_req || !j->in_driver) return;
    if (in_libc(uc)) {
        j->park_defer++;
        return;
    }
    j->parked = 1;
    sigset_t all;
    sigfillset(&all);
    for (;;) sigsuspend(&all);
}

static double cj_cpu_s(clockid_t c)
{
    struct timespec ts;
    if (c == (clockid_t)-1 || clock_gettime(c, &ts) != 0) return -1;
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* From watch_main, watch_lock held (cj_lock is taken inside it, never the other way round). */
static void cj_watch(watch_slot *w, double now, double el, double lim)
{
    cjob *j = w->job;
    if (lim <= 0 && !w->mcut) return;
    if (!w->detached) {
        if ((lim <= 0 || el < lim) && !w->pcut && !w->mcut && !__atomic_load_n(&j->abandon, __ATOMIC_ACQUIRE)) return;
        int went = 0;
        pthread_mutex_lock(&cj_lock);
        if (j->state == CJS_RUNNING) {
            if (w->mcut) {
                j->mcut_kb = w->mcut_kb;
                j->mcut_el = w->mcut_el;
            }
            j->state = CJS_DETACHED;
            j->detach_at = now;
            cj_held++;
            __atomic_add_fetch(&cj_detached, 1, __ATOMIC_RELEASE);
            pthread_cond_signal(&j->cv);
            went = 1;
            if (j->rn) j->rn->lowered = 1;
        }
        pthread_mutex_unlock(&cj_lock);
        if (!went) return;
        unsigned *seq = &slot_seq[w - slots];
        __atomic_store_n(seq, *seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        w->detached = 1;
        /* as watch_end did: a later crash does not mark it again (its fallback is on the list); a cut keeps its key: its caller
         * writes the line now, and a crash before that still lists it */
        if (!w->mcut) w->pipe = 0;
        __atomic_store_n(seq, *seq + 1, __ATOMIC_RELEASE);
        if (w->rtid) setpriority(PRIO_PROCESS, (id_t)w->rtid, 19);
        w->cpu_last = cj_cpu_s(w->cpu);
        w->at_last = now;
        if (!w->mcut || !timeout_sig) return;
        /* cut for its memory: stopped now (no floor, no busy test: the growth must stop); asleep on the driver's own threads
         * the stop does not reach the growth (the abort's crash record covers that) */
        char sc[400];
        stages_text(w->hash, w->stage, w->nstages, sc, sizeof(sc));
        w->park_req = 1;
        j->park_req = 1;
        VKB_WARN("compile runner: %s on device %u cut for its memory (+%ld MB in %.2f s, stages %s): its caller goes on now; the "
                 "runner is told to stop where it is for good, never inside libc (%d runner(s) held)",
                 w->call, w->device, w->mcut_kb / 1024, w->mcut_el, sc, __atomic_load_n(&cj_held, __ATOMIC_RELAXED));
        pthread_kill(w->thread, timeout_sig);
        return;
    }
    if (w->park_req) return;
    double c = cj_cpu_s(w->cpu);
    double busy = c >= 0 && w->cpu_last >= 0 && now > w->at_last ? (c - w->cpu_last) / (now - w->at_last) : 0;
    w->cpu_last = c;
    w->at_last = now;
    /* a late thread: its cap; else twice the limit, and never before the floor (a slow compile at a lowered limit ends) */
    double park_at = j->late ? lim : 2 * lim > cj_park_floor ? 2 * lim : cj_park_floor;
    if (el < park_at || busy < 0.1 || !timeout_sig) return; /* asleep (on the driver's own threads): left to end */
    char st[400];
    stages_text(w->hash, w->stage, w->nstages, st, sizeof(st));
    w->park_req = 1;
    j->park_req = 1;
    VKB_WARN("compile runner: %s on device %u still busy in the driver after %.1f s (stages %s): stopped where it is for good "
             "(no CPU from now on; its thread and stack are kept; %d runner(s) held)", w->call, w->device, el, st,
             __atomic_load_n(&cj_held, __ATOMIC_RELAXED));
    pthread_kill(w->thread, timeout_sig);
}

/* From watch_main (no lock held): runners told to stop (cj_watch) that deferred it inside libc are signalled again; a stop is said
 * once, with its deferrals. 1: one still waits for its stop. Under watch_lock: a used slot's runner is alive (watch_end takes it). */
static int cj_park_resend(int tick)
{
    int pending = 0;
    pthread_mutex_lock(&watch_lock);
    for (int i = 0; i < WATCH_SLOTS; i++) {
        watch_slot *w = &slots[i];
        if (!w->used || !w->job || !w->park_req || w->park_said) continue;
        cjob *j = w->job;
        int d = j->park_defer;
        if (j->parked) {
            w->park_said = 1;
            VKB_WARN("compile runner: %s on device %u stopped where it is (park deferred %d time(s) inside libc)", w->call, w->device, d);
            continue;
        }
        if (!j->in_driver) { /* it left the driver first: it ends as a late compile (cj_run says the deferrals) */
            w->park_said = 1;
            continue;
        }
        if (d == w->defer_sent) { /* the last signal not handled yet */
            pending |= d < PARK_DEFER_MAX;
            continue;
        }
        if (d >= PARK_DEFER_MAX && !tick) continue; /* past the fast tries: once a tick */
        if (d >= PARK_DEFER_MAX && w->defer_sent < PARK_DEFER_MAX)
            VKB_WARN("compile runner: %s on device %u inside libc at each of %d tries to stop it: tried once a tick from now on", w->call,
                     w->device, d);
        w->defer_sent = d;
        if (timeout_sig) pthread_kill(w->thread, timeout_sig);
        pending |= d < PARK_DEFER_MAX;
    }
    pthread_mutex_unlock(&watch_lock);
    return pending;
}

/* The copies' memory, kept for the next compiles: an arena block is 64 KB, past bionic's largest size class, so each fresh
 * one was an mmap and an munmap per pipeline on the phone (vkb_wire.c ARENA_SPARE_MAX). A few, and no big ones. */
#define CJ_MEM_KEEP 4
#define CJ_ENC_KEEP (256u << 10)
static vkb_enc cj_enc_pool[CJ_MEM_KEEP];
static vkb_arena cj_arena_pool[CJ_MEM_KEEP];
static int cj_npool;

/* cj_lock held */
static void cj_mem_take(cjob *j)
{
    if (!cj_npool) return;
    cj_npool--;
    j->enc = cj_enc_pool[cj_npool];
    j->arena = cj_arena_pool[cj_npool];
}

static void cj_free(cjob *j)
{
    int kept = 0;
    if (j->enc.cap <= CJ_ENC_KEEP && !j->enc.oom) {
        vkb_enc_reset(&j->enc);
        vkb_arena_reset(&j->arena);
        pthread_mutex_lock(&cj_lock);
        if (cj_npool < CJ_MEM_KEEP) {
            cj_enc_pool[cj_npool] = j->enc;
            cj_arena_pool[cj_npool++] = j->arena;
            kept = 1;
        }
        pthread_mutex_unlock(&cj_lock);
    }
    if (!kept) {
        vkb_enc_free(&j->enc);
        vkb_arena_free(&j->arena);
    }
    free(j->out);
    free(j->defer);
    pthread_cond_destroy(&j->cv);
    free(j);
}

/* cj_lock held */
static void cj_unlink(cjob *j)
{
    for (cjob **p = &cj_jobs; *p; p = &(*p)->next)
        if (*p == j) {
            *p = j->next;
            cj_live--;
            return;
        }
}

static void cj_do_defers(const cj_defer *d, int n, vkb_srv_table *t)
{
    vkb_srv_table *was = vkb_srv_current_table();
    if (t) vkb_srv_set_current_table(t);
    for (int i = 0; i < n; i++) {
        switch (d[i].kind) {
        case CJH_MODULE: ((PFN_vkDestroyShaderModule)d[i].fn)(d[i].dev, (VkShaderModule)(uintptr_t)d[i].h, d[i].a); break;
        case CJH_LAYOUT: ((PFN_vkDestroyPipelineLayout)d[i].fn)(d[i].dev, (VkPipelineLayout)(uintptr_t)d[i].h, d[i].a); break;
        case CJH_RENDERPASS: ((PFN_vkDestroyRenderPass)d[i].fn)(d[i].dev, (VkRenderPass)(uintptr_t)d[i].h, d[i].a); break;
        case CJH_CACHE: ((PFN_vkDestroyPipelineCache)d[i].fn)(d[i].dev, (VkPipelineCache)(uintptr_t)d[i].h, d[i].a); break;
        }
    }
    vkb_srv_set_current_table(was);
}

/* A destroy of an object that a compile still in the driver past its caller names: done when that compile ends. 1: it waits. */
static int cj_defer_destroy(int kind, VkDevice dev, uint64_t h, void (*fn)(void), const VkAllocationCallbacks *a)
{
    if (!h || !fn || !__atomic_load_n(&cj_detached, __ATOMIC_ACQUIRE)) return 0;
    int done = 0, dev_id = 0;
    pthread_mutex_lock(&cj_lock);
    for (cjob *j = cj_jobs; j && !done; j = j->next) {
        if (j->state != CJS_DETACHED || j->finishing || j->orphan || j->parked || j->device != dev) continue;
        for (int k = 0; k < j->nhold && !done; k++) {
            if (j->hkind[k] != kind || j->hold[k] != h) continue;
            if (j->ndefer == j->cdefer) {
                int c = j->cdefer ? j->cdefer * 2 : 8;
                cj_defer *nd = realloc(j->defer, (size_t)c * sizeof(*nd));
                if (!nd) break;
                j->defer = nd;
                j->cdefer = c;
            }
            j->defer[j->ndefer++] = (cj_defer){kind, h, fn, dev, a};
            done = 1;
            dev_id = (int)j->dev_id;
        }
    }
    pthread_mutex_unlock(&cj_lock);
    if (done)
        VKB_INFO("compile runner: the destroy of %s %llx on device %d waits for the interrupted compile that names it (still in the driver)",
                 cjh_names[kind], (unsigned long long)h, dev_id);
    return done;
}

/* On the runner: the call, then the hand-back (in time) or the late end. 1: the runner may be reused. */
static int cj_run(cj_runner *rn, cjob *j)
{
    if (j->have_aff && (!rn->have_aff || !CPU_EQUAL(&rn->aff, &j->aff)) && sched_setaffinity(0, sizeof(j->aff), &j->aff) == 0) {
        rn->aff = j->aff;
        rn->have_aff = 1;
    }
    if (j->nice != rn->nice && setpriority(PRIO_PROCESS, 0, j->nice) == 0) rn->nice = j->nice;
    vkb_srv_set_current_table(j->table);
    vkb_srv_set_current_proc(j->proc);
    vkb_srv_current_cmd = j->cmd;
    tls_variant = j->variant;
    tls_limit = j->tls_limit;
    tls_trying = j->trying;
    const VkPipelineShaderStageCreateInfo *st = j->compute ? &((const VkComputePipelineCreateInfo *)j->infos)[0].stage
                                                           : ((const VkGraphicsPipelineCreateInfo *)j->infos)[0].pStages;
    uint32_t nst = j->compute ? 1 : ((const VkGraphicsPipelineCreateInfo *)j->infos)[0].stageCount;
    j->t_begin = mono_s();
    j->rcpu = sched_getcpu();
    watch_slot *volatile w = watch_begin(NULL, j, j->call, j->dev_id, j->limit, j->h, j->stg, j->nh, st, nst, j->has_key ? j->key : NULL,
                                         j->compute ? 2 : 1);
    guard_arm arm;
    memset(&arm, 0, sizeof(arm));
    volatile int crashed = 0;
    volatile VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    tls_job = j;
    if (sigsetjmp(arm.jb, 1)) {
        j->in_driver = 0;
        crashed = 1;
    } else {
        tls_arm = &arm;
        j->in_driver = 1;
        if (j->compute) {
            const VkComputePipelineCreateInfo *ci = j->infos;
            if (!(j->n && test_noopt_spared(ci[0].flags))) test_fault(&ci[0].stage, j->n, sizeof(*ci));
            test_fbstage(ci, j->n, sizeof(*ci), 1);
            r = j->comp(j->device, j->cache, j->n, ci, j->a, j->out);
        } else {
            const VkGraphicsPipelineCreateInfo *ci = j->infos;
            for (uint32_t i = 0; i < j->n; i++) test_fault(ci[i].pStages, ci[i].stageCount, sizeof(*ci[i].pStages));
            test_fbstage(ci, j->n, sizeof(*ci), 0);
            r = j->gfx(j->device, j->cache, j->n, ci, j->a, j->out);
        }
        j->in_driver = 0;
    }
    tls_arm = NULL;
    tls_job = NULL;
    watch_end(w);
    vkb_srv_set_current_table(NULL);
    vkb_srv_set_current_proc(NULL);
    vkb_srv_current_cmd = NULL;
    tls_variant = 0;
    tls_limit = 0;
    tls_trying = 0;
    j->t_end = mono_s();
    pthread_mutex_lock(&cj_lock);
    if (j->state == CJS_RUNNING) {
        j->r = r;
        if (crashed) {
            j->fault = arm;
            j->state = CJS_CRASHED;
        } else {
            j->state = CJS_DONE;
        }
        cj_unlink(j);
        pthread_cond_signal(&j->cv); /* the caller frees it: not touched after this */
        pthread_mutex_unlock(&cj_lock);
        return 1;
    }
    /* its caller went on with the fallback */
    j->finishing = 1;
    cj_defer *df = j->defer;
    int ndf = j->ndefer, orphan = j->orphan;
    j->defer = NULL;
    j->ndefer = j->cdefer = 0;
    pthread_mutex_unlock(&cj_lock);
    char sts[400];
    stages_text(j->h, j->stg, j->nh, sts, sizeof(sts));
    uint32_t late = 0;
    for (uint32_t i = 0; !crashed && !orphan && j->out && i < j->n; i++)
        if (j->out[i] != VK_NULL_HANDLE) {
            j->destroy_pipe(j->device, j->out[i], NULL);
            late++;
        }
    if (!crashed && !orphan && (VkResult)r == VK_SUCCESS) vkb_pcache_late_end(j->table, j->cache); /* its entry in the cache is saved next */
    if (crashed) {
        int total = charge(j->dev_id);
        VKB_ERR("CONTAINED driver crash: signal %d (address %p) in %s on device %u, %.1f s after its caller went on with the fallback "
                "(stages %s; %d in the process)", arm.sig, arm.addr, j->call, j->dev_id, j->t_end - j->t_begin, sts, total);
    } else {
        char nps[160] = "";
        if (j->park_req && j->park_defer) /* told to stop (a cut), inside libc at every try: never stopped there */
            snprintf(nps, sizeof(nps), "; NOT stopped: park deferred %d time(s) inside libc (never stopped there: an allocator lock)", j->park_defer);
        VKB_WARN("compile runner: %s on device %u ended in the driver after %.1f s, %.1f s after its caller went on (stages %s): result %d, "
                 "%u late pipeline(s) destroyed, %d destroy(s) that waited for it done%s; %d runner(s) held now%s",
                 j->call, j->dev_id, j->t_end - j->t_begin, j->t_end - j->detach_at, sts, (int)r, late, orphan ? 0 : ndf,
                 orphan ? " (its device went first: nothing of it destroyed here)" : "", __atomic_load_n(&cj_held, __ATOMIC_RELAXED) - 1, nps);
    }
    if (!orphan) cj_do_defers(df, ndf, j->table);
    free(df);
    pthread_mutex_lock(&cj_lock);
    cj_unlink(j);
    cj_held--;
    __atomic_sub_fetch(&cj_detached, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&cj_settle_cv);
    pthread_mutex_unlock(&cj_lock);
    cj_free(j);
    return 0;
}

static void *cj_main(void *arg)
{
    cj_runner *rn = arg;
    pthread_setname_np(pthread_self(), "vkb-compile");
    if (timeout_sig) {
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, timeout_sig);
        pthread_sigmask(SIG_UNBLOCK, &s, NULL);
    }
    pthread_mutex_lock(&cj_lock);
    for (;;) {
        while (!rn->job) pthread_cond_wait(&rn->cv, &cj_lock);
        cjob *j = rn->job;
        pthread_mutex_unlock(&cj_lock);
        int keep = cj_run(rn, j);
        pthread_mutex_lock(&cj_lock);
        rn->job = NULL;
        if (!keep || rn->lowered || cj_nidle >= CJ_IDLE_MAX) break;
        rn->next = cj_idle;
        cj_idle = rn;
        cj_nidle++;
    }
    pthread_mutex_unlock(&cj_lock);
    pthread_cond_destroy(&rn->cv);
    free(rn);
    return NULL;
}

/* Every structure of the chains the encoder copies is one it knows (else the copy would drop it). */
static int cj_chain_known(const void *p)
{
    for (const VkBaseInStructure *b = p; b; b = b->pNext)
        if (!vkb_struct_size(b->sType)) return 0;
    return 1;
}

static int cj_known(int compute, uint32_t n, const void *infos)
{
    for (uint32_t i = 0; i < n; i++) {
        if (compute) {
            const VkComputePipelineCreateInfo *c = &((const VkComputePipelineCreateInfo *)infos)[i];
            if (!cj_chain_known(c->pNext) || !cj_chain_known(c->stage.pNext)) return 0;
            continue;
        }
        const VkGraphicsPipelineCreateInfo *c = &((const VkGraphicsPipelineCreateInfo *)infos)[i];
        if (!cj_chain_known(c->pNext)) return 0;
        for (uint32_t s = 0; c->pStages && s < c->stageCount; s++)
            if (!cj_chain_known(c->pStages[s].pNext)) return 0;
        const void *sub[] = {c->pVertexInputState, c->pInputAssemblyState, c->pTessellationState && vkb_gp_has_tess(c) ? c->pTessellationState : NULL,
                             c->pViewportState, c->pRasterizationState, c->pMultisampleState, c->pDepthStencilState, c->pColorBlendState,
                             c->pDynamicState};
        for (size_t k = 0; k < sizeof(sub) / sizeof(sub[0]); k++)
            if (sub[k] && !cj_chain_known(((const VkBaseInStructure *)sub[k])->pNext)) return 0;
    }
    return 1;
}

static int cj_copy(cjob *j, int compute, uint32_t n, const void *infos)
{
    pthread_mutex_lock(&cj_lock);
    cj_mem_take(j);
    pthread_mutex_unlock(&cj_lock);
    for (uint32_t i = 0; i < n; i++) {
        if (compute) vkb_enc_VkComputePipelineCreateInfo(&j->enc, &((const VkComputePipelineCreateInfo *)infos)[i]);
        else vkb_enc_VkGraphicsPipelineCreateInfo(&j->enc, &((const VkGraphicsPipelineCreateInfo *)infos)[i]);
    }
    if (j->enc.oom) return 0;
    vkb_dec d;
    vkb_dec_init(&d, j->enc.buf, j->enc.len, &j->arena, NULL, 0);
    size_t isize = compute ? sizeof(VkComputePipelineCreateInfo) : sizeof(VkGraphicsPipelineCreateInfo);
    void *a = vkb_dec_alloc(&d, (size_t)n * isize);
    for (uint32_t i = 0; a && i < n; i++) {
        if (compute) vkb_dec_VkComputePipelineCreateInfo(&d, &((VkComputePipelineCreateInfo *)a)[i]);
        else vkb_dec_VkGraphicsPipelineCreateInfo(&d, &((VkGraphicsPipelineCreateInfo *)a)[i]);
    }
    if (!a || d.err) return 0;
    j->infos = a;
    return 1;
}

static void cj_hold(cjob *j, int kind, uint64_t h)
{
    if (!h || j->nhold >= CJ_HOLDS) return;
    for (int k = 0; k < j->nhold; k++)
        if (j->hkind[k] == kind && j->hold[k] == h) return;
    j->hkind[j->nhold] = kind;
    j->hold[j->nhold++] = h;
}

/* The driver's creation feedback, from the copy back to where the caller's chain asked for it. */
static void cj_feedback_back(int compute, uint32_t n, const void *orig, const void *copy)
{
    for (uint32_t i = 0; i < n; i++) {
        const void *po = compute ? ((const VkComputePipelineCreateInfo *)orig)[i].pNext : ((const VkGraphicsPipelineCreateInfo *)orig)[i].pNext;
        const void *pc = compute ? ((const VkComputePipelineCreateInfo *)copy)[i].pNext : ((const VkGraphicsPipelineCreateInfo *)copy)[i].pNext;
        const VkPipelineCreationFeedbackCreateInfo *o = chained_feedback(po), *c = chained_feedback(pc);
        if (!o || !c) continue;
        if (o->pPipelineCreationFeedback && c->pPipelineCreationFeedback) *o->pPipelineCreationFeedback = *c->pPipelineCreationFeedback;
        uint32_t k = o->pipelineStageCreationFeedbackCount < c->pipelineStageCreationFeedbackCount ? o->pipelineStageCreationFeedbackCount
                                                                                                    : c->pipelineStageCreationFeedbackCount;
        for (uint32_t s = 0; o->pPipelineStageCreationFeedbacks && c->pPipelineStageCreationFeedbacks && s < k; s++)
            o->pPipelineStageCreationFeedbacks[s] = c->pPipelineStageCreationFeedbacks[s];
    }
}

/* the last cj_call's caller went on because its compile was cut for its memory (cj_watch): +KB and seconds; 0 otherwise */
static __thread long tls_mcut_kb;
static __thread double tls_mcut_el;

/*
 * The guarded driver call on a compile runner. 1: it ran there (*r; *timed: its caller goes on now, the runner keeps the call;
 * fault->sig: a contained fault); 0: not taken (runners off, the cap reached, a structure the copy does not know): the
 * caller runs it itself with the interrupt, as before.
 */
static int cj_call(vkb_guard *g, int compute, VkDevice device, VkPipelineCache cache, uint32_t n, const void *infos,
                   const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, const uint64_t *key,
                   VkResult *r, int *timed, guard_arm *fault, double *el)
{
    tls_mcut_kb = 0;
    /* allocation callbacks are the caller's memory too (the server passes none) */
    if (__atomic_load_n(&cj_on, __ATOMIC_ACQUIRE) != 1 || !n || !infos || !out || a || !timeout_sig || (compute ? !g->compute : !g->gfx) ||
        !g->destroy_pipe)
        return 0;
    if (__atomic_load_n(&cj_held, __ATOMIC_RELAXED) >= cj_held_max) {
        VKB_ONCE(VKB_LOG_WARN, "compile runners: %d interrupted compile(s) are held: further compiles run on the calling thread, "
                               "interrupted at the limit only while busy on it, waited for while asleep in the driver (logged once)",
                 cj_held_max);
        return 0;
    }
    if (!cj_known(compute, n, infos)) {
        VKB_ONCE(VKB_LOG_INFO, "compile runners: a pipeline's chain has a structure the copy does not know: that compile runs on the "
                               "calling thread, as before (logged once)");
        return 0;
    }
    double t0 = mono_s();
    cjob *j = calloc(1, sizeof(*j));
    if (!j) return 0;
    pthread_cond_init(&j->cv, NULL);
    j->out = calloc(n, sizeof(VkPipeline));
    if (!j->out || !cj_copy(j, compute, n, infos)) {
        cj_free(j);
        return 0;
    }
    j->compute = compute;
    j->device = device;
    j->dev_id = g->t->id;
    j->cache = cache;
    j->n = n;
    j->a = a;
    j->gfx = g->gfx;
    j->comp = g->compute;
    j->destroy_pipe = g->destroy_pipe;
    j->table = vkb_srv_current_table();
    j->proc = vkb_srv_current_proc();
    j->cmd = vkb_srv_current_cmd;
    j->call = compute ? (tls_variant ? "vkCreateComputePipelines (fallback)" : "vkCreateComputePipelines")
                      : (tls_variant ? "vkCreateGraphicsPipelines (fallback)" : "vkCreateGraphicsPipelines");
    j->variant = tls_variant;
    j->tls_limit = tls_limit;
    j->trying = tls_trying;
    j->limit = late_lim(tls_limit > 0 ? tls_limit : g->limit);
    j->norm_limit = tls_limit > 0 ? tls_limit : g->limit;
    j->late = tls_late_cap > 0;
    if (!tls_tid) tls_tid = (int)syscall(SYS_gettid);
    j->ctid = tls_tid;
    j->nh = nh < STAGES_MAX ? nh : STAGES_MAX;
    memcpy(j->h, h, j->nh * sizeof(*h));
    memcpy(j->stg, stg, j->nh * sizeof(*stg));
    if (key) memcpy(j->key, key, j->nh * sizeof(*key));
    j->has_key = key != NULL;
    for (uint32_t i = 0; i < n; i++) {
        if (compute) {
            const VkComputePipelineCreateInfo *c = &((const VkComputePipelineCreateInfo *)j->infos)[i];
            cj_hold(j, CJH_MODULE, CJ_H(c->stage.module));
            cj_hold(j, CJH_LAYOUT, CJ_H(c->layout));
        } else {
            const VkGraphicsPipelineCreateInfo *c = &((const VkGraphicsPipelineCreateInfo *)j->infos)[i];
            for (uint32_t s = 0; c->pStages && s < c->stageCount; s++) cj_hold(j, CJH_MODULE, CJ_H(c->pStages[s].module));
            cj_hold(j, CJH_LAYOUT, CJ_H(c->layout));
            cj_hold(j, CJH_RENDERPASS, CJ_H(c->renderPass));
        }
    }
    cj_hold(j, CJH_CACHE, CJ_H(cache));
    CPU_ZERO(&j->aff);
    j->have_aff = sched_getaffinity(0, sizeof(j->aff), &j->aff) == 0;
    errno = 0;
    j->nice = getpriority(PRIO_PROCESS, 0);
    if (errno) j->nice = 0;
    pthread_mutex_lock(&cj_lock);
    if (cj_held >= cj_held_max) {
        pthread_mutex_unlock(&cj_lock);
        cj_free(j);
        return 0;
    }
    cj_runner *rn = cj_idle;
    if (rn) {
        cj_idle = rn->next;
        cj_nidle--;
    }
    j->next = cj_jobs;
    cj_jobs = j;
    cj_live++;
    j->state = CJS_RUNNING;
    j->ccpu = sched_getcpu();
    j->t_sig = mono_s();
    if (rn) {
        rn->job = j;
        j->rn = rn;
        pthread_cond_signal(&rn->cv);
    }
    pthread_mutex_unlock(&cj_lock);
    if (!rn) {
        rn = calloc(1, sizeof(*rn));
        int ok = rn != NULL;
        if (ok) {
            pthread_cond_init(&rn->cv, NULL);
            rn->aff = j->aff; /* a new thread starts with its creator's placement */
            rn->have_aff = j->have_aff;
            rn->nice = j->nice;
            rn->job = j;
            j->rn = rn;
            j->newthr = 1;
            pthread_attr_t at;
            pthread_attr_init(&at);
            pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            pthread_attr_setstacksize(&at, CJ_STACK);
            ok = pthread_create(&rn->th, &at, cj_main, rn) == 0;
            pthread_attr_destroy(&at);
            if (!ok) {
                pthread_cond_destroy(&rn->cv);
                free(rn);
            }
        }
        if (!ok) {
            pthread_mutex_lock(&cj_lock);
            cj_unlink(j);
            pthread_mutex_unlock(&cj_lock);
            cj_free(j);
            VKB_ONCE(VKB_LOG_WARN, "compile runners: no thread for a compile: it runs on the calling thread (logged once)");
            return 0;
        }
    }
    pthread_mutex_lock(&cj_lock);
    while (j->state == CJS_RUNNING) pthread_cond_wait(&j->cv, &cj_lock);
    int st = j->state;
    double now = mono_s();
    if (st == CJS_DETACHED) {
        *el = now - j->t_begin; /* read under the lock: from here on the runner owns it */
        tls_mcut_kb = j->mcut_kb;
        tls_mcut_el = j->mcut_el;
        pthread_mutex_unlock(&cj_lock);
        *timed = 1;
        *r = VK_ERROR_INITIALIZATION_FAILED;
        for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
        return 1;
    }
    pthread_mutex_unlock(&cj_lock);
    double ns = ((now - t0) - (j->t_end - j->t_begin)) * 1e9;
    uint64_t over = ns > 0 ? (uint64_t)ns : 0;
    __atomic_add_fetch(&g->cj_calls, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->cj_ns_sum, over, __ATOMIC_RELAXED);
    uint64_t mx = __atomic_load_n(&g->cj_ns_max, __ATOMIC_RELAXED);
    while (over > mx && !__atomic_compare_exchange_n(&g->cj_ns_max, &mx, over, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    double prep = j->t_sig - t0, wake = j->t_begin - j->t_sig, back = now - j->t_end;
    __atomic_add_fetch(&g->cj_prep_ns, prep > 0 ? (uint64_t)(prep * 1e9) : 0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->cj_wake_ns, wake > 0 ? (uint64_t)(wake * 1e9) : 0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->cj_back_ns, back > 0 ? (uint64_t)(back * 1e9) : 0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->cj_drv_ns, (uint64_t)((j->t_end - j->t_begin) * 1e9), __ATOMIC_RELAXED);
    if (j->newthr) __atomic_add_fetch(&g->cj_new, 1, __ATOMIC_RELAXED);
    unsigned cc = vkb_cores_cap(j->ccpu), rc = vkb_cores_cap(j->rcpu);
    if (cc && rc && rc < cc) __atomic_add_fetch(&g->cj_slower, 1, __ATOMIC_RELAXED);
    if (cc && rc && rc > cc) __atomic_add_fetch(&g->cj_faster, 1, __ATOMIC_RELAXED);
    if (st == CJS_CRASHED) {
        *fault = j->fault;
        *r = VK_ERROR_INITIALIZATION_FAILED;
        for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
    } else {
        *r = j->r;
        memcpy(out, j->out, (size_t)n * sizeof(*out));
        cj_feedback_back(compute, n, infos, j->infos);
    }
    *el = j->t_end - j->t_begin; /* the driver's time (late_built) */
    cj_free(j);
    return 1;
}

/*
 * First in a device's teardown (both vkDestroyDevice and the clean-up of a client that went), before any layer lets go of
 * anything: its interrupted compiles still in the driver end first. wait_all 0 (a program waits for this teardown's reply:
 * vkDestroyDevice, its vkDestroyInstance's clean-up): bounded by twice their limit (+2 s); wait_all 1 (its process is gone and
 * nobody waits on this thread): until they end. A compile still in the driver then (past the bound, or stopped for good at
 * twice its limit, which never returns) leaves the device alive: 1, and the caller destroys nothing of it, the objects the
 * compile names neither (player logs: the driver's own "mali-compiler" thread faulted once its compile's device and stack
 * were gone). 0: the device goes as before.
 */
int vkb_guard_device_settle(vkb_srv_table *t, int wait_all)
{
    if (!t) return 0;
    vkb_guard *gd = find(t->device);
    if (gd) gd->dying = 1; /* compiles of it from now on fail at once (a late worker's fallbacks included) */
    if (gd && sp_settle(gd, 2.0 + (gd->limit > 0 ? 2 * gd->limit : 0))) {
        VKB_WARN("device %u is left alive: its compute stand-in pool's thread is still in the driver (an empty compute pipeline); nothing "
                 "of it is destroyed now", t->id);
        vkb_async_device_left_alive(t);
        return 1;
    }
    if (!__atomic_load_n(&cj_live, __ATOMIC_ACQUIRE)) return 0;
    double t0 = mono_s(), until = t0;
    int waited = 0, busy = 0, stopped = 0, long_said = 0, let_go = 0;
    pthread_mutex_lock(&cj_lock);
    /* late compiles (their callers are background workers that already handed back a stand-in): their callers go on now,
     * as at the limit, so the destroy never waits for the late cap; the driver keeps the call as for any interrupted one */
    for (cjob *j = cj_jobs; j; j = j->next)
        if (j->device == t->device && j->dev_id == t->id && j->late && j->state == CJS_RUNNING && !j->abandon) {
            __atomic_store_n(&j->abandon, 1, __ATOMIC_RELEASE);
            let_go++;
        }
    if (let_go)
        VKB_WARN("late compile: device %u is being destroyed with %d late compile(s) still in the driver: let go (the destroy waits no "
                 "longer than for an interrupted compile)", t->id, let_go);
    for (;;) {
        busy = stopped = 0;
        for (cjob *j = cj_jobs; j; j = j->next) {
            if (j->device != t->device || j->dev_id != t->id) continue;
            if (j->parked) {
                stopped++;
                continue;
            }
            busy++;
            double jl = j->late ? j->norm_limit : j->limit; /* a late one: the bound it would have had without the cap */
            double lim = jl > 0 ? jl : jl < 0 ? 0 : timeout_s;
            double u = (j->t_begin > 0 ? j->t_begin : t0) + (lim > 0 ? 2 * lim : 0) + 2.0;
            if (u > until) until = u;
        }
        if (!busy) break;
        if (mono_s() >= until) {
            if (!wait_all) break;
            if (!long_said) {
                long_said = 1;
                VKB_WARN("device %u: its process is gone and %d interrupted compile(s) of it are still in the driver after %.1f s: the "
                         "clean-up waits for them to end (the device goes after them, never under them)",
                         t->id, busy, mono_s() - t0);
            }
        }
        waited = 1;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&cj_settle_cv, &cj_lock, &ts);
    }
    pthread_mutex_unlock(&cj_lock);
    if (busy || stopped) {
        /* the driver's own threads may still work on this device for that compile: nothing of it goes (its destroys that wait
         * stay with the runner, which does them when the call ends) */
        VKB_WARN("device %u is left alive: an interrupted compile of it is still in the driver after %.1f s of waiting (%d running, %d "
                 "stopped for good); nothing of it is destroyed now%s",
                 t->id, mono_s() - t0, busy, stopped,
                 busy ? " - its process's clean-up destroys it once the compile ended" : " - kept while the server runs (a compile stopped for good never returns)");
        vkb_async_device_left_alive(t);
        return 1;
    }
    if (waited)
        VKB_WARN("device %u: waited %.1f s for its interrupted compile(s) before it goes: 0 still in the driver (0 stopped for good), "
                 "0 destroy(s) that waited done now; the device goes as before",
                 t->id, mono_s() - t0);
    return 0;
}

/*
 * A pipeline-cache hit answered on the calling thread (RUNNERCOST option 2). The hand-off to a compile runner costs two
 * cross-thread wakes and a copy (244 us a create on the S10+ RE5 device; the driver's own time 0.39 ms there: mostly hits), and a
 * hit does not compile: what the runners guard against (a compile that crashes or never ends taking the caller's stack with it)
 * cannot happen in it. So the driver is asked first on the calling thread with VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT
 * (pipelineCreationCacheControl, turned on at vkCreateDevice), on a copy of the create info (the layers beneath edit theirs in place
 * and destroy the modules they made); only VK_PIPELINE_COMPILE_REQUIRED (a miss) goes on to the runner, with the caller's own info,
 * as before. The call keeps the calling thread's fault containment and the watchdog. Layers beneath that would build a pipeline of
 * their own on a hit answer "compile required" (vkb_pcc_try; server_emu_layer.c). Off for the device, one line: a driver that works on
 * flagged calls (two past PCC_SLOW_S: it compiles despite the flag) or never answers one from its cache (VKBRIDGE_PCC_NOHIT_TRIES, 256).
 * 1: answered (*r, out; *timed / a contained fault as the guarded call); 0: go on to the runner.
 * VKBRIDGE_TEST_PCC_HIT=1 (host tests; lavapipe answers every flagged create "compile required"): the try's call goes to the driver
 * without the flag (a hit imitated); =slow: the same, 25 ms long (a driver compiling despite the flag).
 */
__thread int vkb_pcc_try;
#define PCC_SLOW_S 0.020
#define PCC_SLOW_MAX 2
static int pcc_test = -1, pcc_nohit = 256;

static void pcc_env(void)
{
    if (__atomic_load_n(&pcc_test, __ATOMIC_ACQUIRE) >= 0) return;
    const char *v = vkb_srv_env_global("VKBRIDGE_TEST_PCC_HIT");
    const char *m = vkb_srv_env_global("VKBRIDGE_PCC_NOHIT_TRIES");
    if (m && atoi(m) > 0) pcc_nohit = atoi(m);
    int t = v && *v && *v != '0' ? (!strcmp(v, "slow") ? 2 : 1) : 0;
    if (t) VKB_WARN("VKBRIDGE_TEST_PCC_HIT=%s: the cache-hit try's call goes to the driver without the flag%s", v, t == 2 ? ", 25 ms long" : "");
    __atomic_store_n(&pcc_test, t, __ATOMIC_RELEASE);
}

static void pcc_turn_off(vkb_guard *g, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void pcc_turn_off(vkb_guard *g, const char *fmt, ...)
{
    int was = 1;
    if (!__atomic_compare_exchange_n(&g->pcc, &was, 0, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g->pcc_why, sizeof(g->pcc_why), fmt, ap);
    va_end(ap);
    VKB_WARN("cache hits on the calling thread off on device %u: %s (every pipeline create goes to a compile runner again)", g->t->id,
             g->pcc_why);
}

static int pcc_try(vkb_guard *g, int compute, VkDevice device, VkPipelineCache cache, uint32_t n, const void *infos,
                   const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, const uint64_t *key,
                   VkResult *res, int *timed)
{
    if (!__atomic_load_n(&g->pcc, __ATOMIC_RELAXED) || n != 1 || !infos || !out || a || tls_variant || tls_trying || tls_retrying ||
        !timeout_sig || !g->destroy_pipe || __atomic_load_n(&cj_on, __ATOMIC_ACQUIRE) != 1 || __atomic_load_n(&cj_held, __ATOMIC_RELAXED) >= cj_held_max)
        return 0;
    const VkGraphicsPipelineCreateInfo *gi = compute ? NULL : infos;
    const VkComputePipelineCreateInfo *ci = compute ? infos : NULL;
    VkPipelineCreateFlags fl = compute ? ci->flags : gi->flags;
    /* the app's own flag keeps its meaning (it asked for "compile required"); flags in a VkPipelineCreateFlags2 structure win over
     * these (maintenance5): left as they are */
    if (fl & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT) return 0;
    for (const VkBaseInStructure *b = compute ? ci->pNext : gi->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) return 0;
    const VkPipelineShaderStageCreateInfo *st = compute ? &ci->stage : gi->pStages;
    uint32_t nst = compute ? 1 : gi->stageCount;
    /* a marked pipeline compiles as its imitation says, which no cache knows (host tests) */
    for (uint32_t s = 0; test_crash && st && s < nst; s++)
        if (marked(&st[s]) || test_vs_listed(&st[s])) return 0;
    if (!cj_known(compute, n, infos)) return 0;
    pcc_env();
    cjob *j = calloc(1, sizeof(*j));
    if (!j) return 0;
    pthread_cond_init(&j->cv, NULL);
    if (!cj_copy(j, compute, n, infos)) {
        cj_free(j);
        return 0;
    }
    int test = __atomic_load_n(&pcc_test, __ATOMIC_ACQUIRE);
    if (!test) {
        if (compute) ((VkComputePipelineCreateInfo *)j->infos)->flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        else ((VkGraphicsPipelineCreateInfo *)j->infos)->flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    }
    const char *call = compute ? "vkCreateComputePipelines" : "vkCreateGraphicsPipelines";
    guard_arm arm;
    arm.prev = tls_arm;
    arm.base = 0;
    arm.timed_out = 0;
    watch_slot *volatile w = NULL;
    double t0 = mono_s();
    if (sigsetjmp(arm.jb, 1)) {
        double el = w ? mono_s() - w->start : 0;
        vkb_pcc_try = 0;
        watch_end(w);
        if (arm.timed_out) {
            *timed = 1;
            timed_out(g, call, h, NULL, stg, nh, el, 0);
        } else {
            contained(g, call, &arm, 0);
            for (uint32_t s = 0; st && s < nst; s++) log_stage(&st[s], 0, 1);
        }
        out[0] = VK_NULL_HANDLE;
        cj_free(j);
        *res = VK_ERROR_INITIALIZATION_FAILED;
        return 1;
    }
    tls_arm = &arm;
    w = watch_begin(&arm, NULL, call, g->t->id, tls_limit > 0 ? tls_limit : g->limit, h, stg, nh, st, nst, key, compute ? 2 : 1);
    vkb_pcc_try = 1;
    VkPipeline p = VK_NULL_HANDLE;
    test_fbstage(j->infos, 1, compute ? sizeof(VkComputePipelineCreateInfo) : sizeof(VkGraphicsPipelineCreateInfo), compute);
    VkResult r = compute ? g->compute(device, cache, 1, j->infos, a, &p) : g->gfx(device, cache, 1, j->infos, a, &p);
    if (test == 2) {
        struct timespec ts = {0, 25 * 1000000L};
        while (nanosleep(&ts, &ts) && errno == EINTR) {}
    }
    vkb_pcc_try = 0;
    tls_arm = arm.prev;
    watch_end(w);
    double el = mono_s() - t0;
    uint64_t tries = __atomic_add_fetch(&g->pcc_tries, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->pcc_ns, (uint64_t)(el > 0 ? el * 1e9 : 0), __ATOMIC_RELAXED);
    if (el > PCC_SLOW_S && __atomic_add_fetch(&g->pcc_slow, 1, __ATOMIC_RELAXED) >= PCC_SLOW_MAX)
        pcc_turn_off(g, "%d flagged calls took over %.0f ms (the last %.1f ms): the driver works on them", PCC_SLOW_MAX, PCC_SLOW_S * 1e3,
                     el * 1e3);
    if (r == VK_SUCCESS && p) {
        __atomic_add_fetch(&g->pcc_hits, 1, __ATOMIC_RELAXED);
        out[0] = p;
        cj_feedback_back(compute, 1, infos, j->infos);
        cj_free(j);
        vkb_ll_pipeline(p, h, stg, nh, compute, stages_write(h, nh));
        *res = VK_SUCCESS;
        return 1;
    }
    if (p) g->destroy_pipe(device, p, NULL); /* not a success: nothing of it kept */
    cj_free(j);
    if (tries >= (uint64_t)pcc_nohit && !__atomic_load_n(&g->pcc_hits, __ATOMIC_RELAXED))
        pcc_turn_off(g, "%llu flagged tries, none answered from the cache", (unsigned long long)tries);
    return 0;
}

/* One guarded driver call; *timed: interrupted by the compile watchdog (the call failed). */
/* On a late compile thread: a compile that ended past the normal limit (the caller had its stand-in) is written down as
 * m=5 t=1 (built, not stuck) with its time, so the stuck list says it was slow, not lost. */
static void late_built(vkb_guard *g, const char *call, const uint64_t *h, const uint32_t *stg, uint32_t nh, const uint64_t *key, double el)
{
    double base = g->limit > 0 ? g->limit : g->limit < 0 ? 0 : timeout_s;
    if (tls_late_cap <= 0 || base <= 0 || el < base || !key || !nh) return;
    char st[400], note[480];
    stages_text(h, stg, nh, st, sizeof(st));
    VKB_WARN("late compile: %s (stages %s) on device %u built in %.1f s on a background thread, past the %.0f s limit: not cut, "
             "recorded as built (m=5 t=1)", call, st, g->t->id, el, base);
    snprintf(note, sizeof(note), "%s, stages %s, built late in %.1f s (limit %.0f s)", call, st, el, base);
    add_stuck(key, nh, FB_SLOW, 1, note);
}

/* ------------------------------------------------------------------ a contained compile crash's retry, alone (t114)
 *
 * Forza Horizon 4 on a Mali-G925 MC12 r49p1 (a player log): three SIGSEGV 0x40 at libGLES_mali.so+0x1f16be8
 * in vkCreateGraphicsPipelines on the compile runners within 50 s, each with TWO compiles in flight on the device; the third
 * poisoned it, ten vkCreateShaderModule got VK_ERROR_DEVICE_LOST and the game died 10 s later on its own null write. A crash of
 * a program's own pipeline compile (crash_retry_may) now asks the driver for the same pipeline once more, alone on the device:
 * further pipeline compiles of the device wait before the driver (solo_gate), the retry waits up to SOLO_WAIT_S for the ones in
 * flight to end (none then for 5 ms; still some at the limit: no retry, the crash counts). Built: the crash is not counted
 * toward POISON_AT and its fragment shader is not condemned (bad-stages); crashed again: that crash counts (one per pipeline, as
 * before) and condemns it; failed or timed out: the first crash counts. One line for the retry and one for its outcome.
 * Nothing of it runs while no compile crashes: the only check outside the crash branches is solo_gate's load of g->solo (0). */
#define CRASH_RETRY_MAX 6
#define SOLO_WAIT_S 2.0
static int crash_retry_max = -1;
static pthread_mutex_t solo_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t solo_cv = PTHREAD_COND_INITIALIZER;
static __thread int tls_solo; /* this thread runs a retry: its own compile does not wait for itself */

static int crash_retry_limit(void)
{
    int m = __atomic_load_n(&crash_retry_max, __ATOMIC_ACQUIRE);
    if (m < 0) {
        const char *v = vkb_srv_env_global("VKBRIDGE_CRASH_RETRY"), *x = vkb_srv_env_global("VKBRIDGE_CRASH_RETRY_MAX");
        m = v && *v == '0' ? 0 : x && *x ? (atoi(x) > 0 ? atoi(x) : 0) : CRASH_RETRY_MAX;
        __atomic_store_n(&crash_retry_max, m, __ATOMIC_RELEASE);
        if (!m) VKB_INFO("contained compile crashes: no retry (VKBRIDGE_CRASH_RETRY=0 / VKBRIDGE_CRASH_RETRY_MAX=0)");
    }
    return m;
}

/* In a crash branch, before contained(): 1 when this crash's pipeline is asked again alone */
static int crash_retry_may(vkb_guard *g, uint32_t n, const uint64_t *key)
{
    if (n != 1 || !key || tls_variant || tls_trying || tls_retrying || tls_own || tls_solo || g->dying || g->poisoned || !armable() || vkb_bg_compile) return 0;
    int m = crash_retry_limit();
    return m > 0 && __atomic_load_n(&g->crashes, __ATOMIC_RELAXED) < m; /* this crash not counted yet: the first m are retried */
}

static void solo_gate(vkb_guard *g)
{
    pthread_mutex_lock(&solo_lock);
    while (__atomic_load_n(&g->solo, __ATOMIC_ACQUIRE)) pthread_cond_wait(&solo_cv, &solo_lock);
    pthread_mutex_unlock(&solo_lock);
}

static void solo_release(vkb_guard *g)
{
    pthread_mutex_lock(&solo_lock);
    __atomic_store_n(&g->solo, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&solo_cv);
    pthread_mutex_unlock(&solo_lock);
}

/* pipeline compiles of the device inside the driver now (watch slots; a runner stopped for good is not running) */
static int compiles_in_flight(uint32_t dev)
{
    int k = 0;
    pthread_mutex_lock(&watch_lock);
    for (int i = 0; i < WATCH_SLOTS; i++) {
        const watch_slot *w = &slots[i];
        if (w->used && w->device == dev && !w->park_req && w->call &&
            (!strncmp(w->call, "vkCreateGraphicsPipelines", 25) || !strncmp(w->call, "vkCreateComputePipelines", 24)))
            k++;
    }
    pthread_mutex_unlock(&watch_lock);
    return k;
}

/* the deferred crash counts after all */
static int crash_retry_strike(vkb_guard *g)
{
    int dup, sernow;
    int s = strike_add(g, &dup, &sernow, 1);
    if (sernow)
        VKB_WARN("device %u: a contained compile crash: one pipeline compile at a time on this device from now on (the others wait before "
                 "the driver; a crash of one in flight with it counts once)", g->t->id);
    return s;
}

typedef struct crash_retry {
    double t0, waited;
    int others, c0;
    char st[400];
} crash_retry;

/* 1: the device is ours alone (crash_retry_end releases it); 0: no retry, the crash counted (said) */
static int crash_retry_begin(vkb_guard *g, crash_retry *c, const char *call, const uint64_t *h, const uint32_t *stg, uint32_t nh)
{
    stages_text(h, stg, nh, c->st, sizeof(c->st));
    int k = __atomic_add_fetch(&g->retried, 1, __ATOMIC_RELAXED);
    VKB_WARN("contained compile crash on device %u: the same pipeline is asked again once, alone on the device (%s, stages %s; retry %d "
             "on this device, its contained crashes %d, retried up to %d)",
             g->t->id, call, c->st, k, __atomic_load_n(&g->crashes, __ATOMIC_RELAXED), crash_retry_limit());
    double t0 = mono_s();
    pthread_mutex_lock(&solo_lock);
    while (__atomic_load_n(&g->solo, __ATOMIC_ACQUIRE)) pthread_cond_wait(&solo_cv, &solo_lock); /* another retry of the device first */
    __atomic_store_n(&g->solo, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&solo_lock);
    int others = 0, zero = 0;
    for (;;) {
        others = compiles_in_flight(g->t->id);
        zero = others ? 0 : zero + 1;
        if (zero >= 2 || mono_s() - t0 >= SOLO_WAIT_S) break;
        struct timespec ts = {0, (others ? 2 : 5) * 1000000L}; /* none twice, 5 ms apart: one past solo_gate's check has begun */
        while (nanosleep(&ts, &ts) && errno == EINTR) {
        }
    }
    c->waited = mono_s() - t0;
    c->others = others;
    if (others) {
        solo_release(g);
        int s = crash_retry_strike(g);
        VKB_ERR("  retry after the crash: not asked, %d other compile(s) still in flight on device %u after %.1f s: the call fails (%d counted "
                "on the device%s)", others, g->t->id, c->waited, s, g->poisoned ? "; device poisoned: no more pipelines on it" : "");
        return 0;
    }
    c->c0 = __atomic_load_n(&g->crashes, __ATOMIC_RELAXED);
    c->t0 = mono_s();
    tls_solo = 1;
    return 1;
}

/* 1: the pipeline was not built (the crash counted: its fragment shader may be condemned by the caller) */
static int crash_retry_end(vkb_guard *g, crash_retry *c, VkResult r, int timed)
{
    tls_solo = 0;
    double ms = (mono_s() - c->t0) * 1e3, wms = c->waited * 1e3;
    int again = __atomic_load_n(&g->crashes, __ATOMIC_RELAXED) > c->c0;
    solo_release(g);
    if (r == VK_SUCCESS) {
        VKB_WARN("  retry after the crash: built in %.0f ms, alone on device %u (waited %.0f ms for the compiles in flight): the crash is not "
                 "counted (%d counted on the device)", ms, g->t->id, wms, __atomic_load_n(&g->strikes, __ATOMIC_RELAXED));
        return 0;
    }
    if (again) { /* its own contained() counted it */
        VKB_ERR("  retry after the crash: crashed again, alone on device %u: the call fails (%d counted on the device)", g->t->id,
                __atomic_load_n(&g->strikes, __ATOMIC_RELAXED));
        return 0;
    }
    int s = crash_retry_strike(g);
    VKB_ERR("  retry after the crash: %s in %.0f ms on device %u: %s (%d counted on the device%s)", timed ? "timed out" : "failed",
            ms, g->t->id, timed ? "its fallbacks, as any compile that never ends" : "the call fails", s,
            g->poisoned ? "; device poisoned: no more pipelines on it" : "");
    return 1;
}

static VkResult gfx_crash_retry(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *infos,
                                const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                                const uint64_t *key);
static VkResult compute_crash_retry(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkComputePipelineCreateInfo *infos,
                                    const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                                    const uint64_t *key);
static VkResult crash_standin(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *infos,
                              const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                              const uint64_t *key);
static VkResult try_fallback(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *info,
                             const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int mode,
                             int *timed);
static VkResult tess_standin(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *info,
                             const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                             const char *reason);
static int tess_first(vkb_guard *g, uint32_t n, const uint32_t *stg, uint32_t nh);
static VkResult tess_crash(vkb_guard *g, const guard_arm *arm, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *infos,
                           const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed);
static const char *tss_skip(vkb_guard *g, const uint64_t *h, const uint32_t *stg, uint32_t nh);

__attribute__((noinline)) static VkResult armed_gfx(vkb_guard *g, VkDevice device, VkPipelineCache cache, uint32_t n,
                                                    const VkGraphicsPipelineCreateInfo *infos, const VkAllocationCallbacks *a, VkPipeline *out,
                                                    const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed, const uint64_t *key)
{
    *timed = 0;
    if (__atomic_load_n(&g->solo, __ATOMIC_ACQUIRE) && !tls_solo) solo_gate(g); /* 0 unless a contained crash's retry runs */
    if (g->dying) { /* its device is being destroyed (a late worker's fallback after its compile was let go) */
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    /* after a contained tessellation compile crash in this process (or a stage set that crashed one in an earlier run): no
     * TCS/TES reaches the driver again, the tessellation-free stand-in at once (tess_standin) */
    if (n == 1 && !tls_variant && !vkb_bg_compile && g->tss) {
        const char *why = tss_skip(g, h, stg, nh);
        if (why) return tess_standin(g, device, cache, infos, a, out, h, stg, nh, timed, why);
    }
    {
        VkResult pr = VK_ERROR_INITIALIZATION_FAILED;
        if (pcc_try(g, 0, device, cache, n, infos, a, out, h, stg, nh, key, &pr, timed)) return pr;
    }
    {
        VkResult rr = VK_ERROR_INITIALIZATION_FAILED;
        guard_arm fa;
        double el = 0;
        fa.sig = 0;
        if (cj_call(g, 0, device, cache, n, infos, a, out, h, stg, nh, key, &rr, timed, &fa, &el)) {
            if (*timed && g->dying) { /* let go by its device's destroy: a plain failure, nothing on the stuck list */
                *timed = 0;
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (*timed) {
                const char *cn = tls_variant ? "vkCreateGraphicsPipelines (fallback)" : "vkCreateGraphicsPipelines";
                if (tls_mcut_kb > 0) mcut_line(g, cn, h, stg, nh, tls_mcut_kb, tls_mcut_el);
                else timed_out(g, cn, h, NULL, stg, nh, el, 1);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (fa.sig && tess_first(g, n, stg, nh)) return tess_crash(g, &fa, device, cache, infos, a, out, h, stg, nh, timed);
            if (fa.sig) {
                int defer = fa.sig != SIGABRT && crash_retry_may(g, n, key); /* a driver abort: not again */
                contained(g, "vkCreateGraphicsPipelines", &fa, defer);
                for (uint32_t i = 0; i < n; i++)
                    for (uint32_t s = 0; s < infos[i].stageCount; s++) log_stage(&infos[i].pStages[s], i, n);
                if (defer) return gfx_crash_retry(g, device, cache, infos, a, out, h, stg, nh, timed, key);
                if (n == 1 && (!tls_solo || !g->vss)) bst_contained(g, h, stg, nh); /* with the vertex stand-in on: a solo retry's is gfx_crash_retry's call */
                if (n == 1) crash_list(g, key, nh, h, stg);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (uint32_t i = 0; rr == VK_SUCCESS && out && i < n; i++) vkb_ll_pipeline(out[i], h, stg, n == 1 ? nh : 0, 0, n == 1 ? stages_write(h, nh) : -1);
            if (rr == VK_SUCCESS && n == 1) late_built(g, "vkCreateGraphicsPipelines", h, stg, nh, key, el);
            return rr;
        }
    }
    guard_arm arm;
    arm.prev = tls_arm;
    arm.base = 0;
    arm.timed_out = 0;
    watch_slot *volatile w = NULL;
    if (sigsetjmp(arm.jb, 1)) {
        double el = w ? mono_s() - w->start : 0;
        watch_end(w);
        if (arm.timed_out) {
            *timed = 1;
            timed_out(g, tls_variant ? "vkCreateGraphicsPipelines (fallback)" : "vkCreateGraphicsPipelines", h, NULL, stg, nh, el, 0);
        } else if (tess_first(g, n, stg, nh)) {
            return tess_crash(g, &arm, device, cache, infos, a, out, h, stg, nh, timed);
        } else {
            int defer = arm.sig != SIGABRT && crash_retry_may(g, n, key); /* a driver abort: not again */
            contained(g, "vkCreateGraphicsPipelines", &arm, defer);
            for (uint32_t i = 0; i < n; i++)
                for (uint32_t s = 0; s < infos[i].stageCount; s++) log_stage(&infos[i].pStages[s], i, n);
            if (defer) {
                for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
                return gfx_crash_retry(g, device, cache, infos, a, out, h, stg, nh, timed, key);
            }
            if (n == 1 && (!tls_solo || !g->vss)) bst_contained(g, h, stg, nh);
            if (n == 1) crash_list(g, key, nh, h, stg);
        }
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    tls_arm = &arm;
    w = watch_begin(&arm, NULL, "vkCreateGraphicsPipelines", g->t->id, late_lim(tls_limit > 0 ? tls_limit : g->limit), h, stg, nh, n ? infos[0].pStages : NULL, n ? infos[0].stageCount : 0, key, 1);
    for (uint32_t i = 0; i < n; i++) test_fault(infos[i].pStages, infos[i].stageCount, sizeof(*infos[i].pStages));
    test_fbstage(infos, n, sizeof(*infos), 0);
    VkResult r = g->gfx(device, cache, n, infos, a, out);
    tls_arm = arm.prev;
    watch_end(w);
    /* the loss record's pipeline table (server_lostlog.c): the stages' hashes, already made */
    for (uint32_t i = 0; r == VK_SUCCESS && out && i < n; i++) vkb_ll_pipeline(out[i], h, stg, n == 1 ? nh : 0, 0, n == 1 ? stages_write(h, nh) : -1);
    return r;
}

static VkResult gfx_crash_retry(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *infos,
                                const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                                const uint64_t *key)
{
    crash_retry c;
    if (!crash_retry_begin(g, &c, "vkCreateGraphicsPipelines", h, stg, nh)) {
        bst_contained(g, h, stg, nh);
        if (out) out[0] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    unsigned c0 = tls_contained;
    VkResult r = armed_gfx(g, device, cache, 1, infos, a, out, h, stg, nh, timed, key);
    int again = tls_contained > c0;
    if (crash_retry_end(g, &c, r, *timed)) bst_contained(g, h, stg, nh);
    if (g->vss && r != VK_SUCCESS && again && !*timed && key && !g->poisoned && !g->dying)
        return crash_standin(g, device, cache, infos, a, out, h, stg, nh, timed, key);
    if (g->vss && r != VK_SUCCESS && again) bst_contained(g, h, stg, nh); /* as with the switch off: its fragment shader */
    if (r != VK_SUCCESS && out) out[0] = VK_NULL_HANDLE;
    return r;
}

/* a pipeline that crashed the driver again when asked alone is the crash's own: it gets the constant-colour stand-in now
 * (before, the call failed: vkd3d-proton gives the game E_FAIL, FH4 died on its own null write ~90 s later), and it is on the stuck
 * list as a crash suspect given its stand-in (m=2 x=2, written first: a stand-in that kills the process is not asked again; a later
 * run asks the driver again up to RETRY_MAX tries, as every crash suspect). The stand-in crashing too
 * makes it the vertex shader's (try_fallback: FB_VSSTANDIN, the vertex shader condemned, not the fragment shader); the stand-in
 * built or failed without a crash: its fragment shader is condemned, as before (bad-stages). */
static VkResult crash_standin(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *infos,
                              const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                              const uint64_t *key)
{
    char stx[400], note[480];
    stages_text(h, stg, nh, stx, sizeof(stx));
    VKB_ERR("  the pipeline crashed the driver alone too (device %u): its constant-colour stand-in, in this run (stuck-pipelines: a later "
            "run asks the driver again, up to its tries)", g->t->id);
    snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, crashed the driver again when asked alone", stx);
    add_stuck_x(key, nh, FB_STANDIN, 1, 2, note); /* x=2: given in a run; a later run asks again (crash suspects' rule) */
    unsigned c1 = tls_contained;
    VkResult r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_STANDIN, timed);
    /* the stand-in did not crash: the fragment shader's doing; it crashed on other stages than VS + FS (no vertex stand-in): as before */
    if (tls_contained == c1 || !vs_fs_only(stg, nh, NULL)) bst_contained(g, h, stg, nh);
    if (r != VK_SUCCESS && out) out[0] = VK_NULL_HANDLE;
    return r;
}

/* The pipeline built with a fallback (one pipeline per call only). */
__thread unsigned vkb_guard_fallbacks; /* server_lazypipe.c: a create answered by a fallback is not 'made by the driver' */

static VkResult try_fallback(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *info,
                             const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int mode,
                             int *timed)
{
    vkb_guard_fallbacks++;
    fb_build b;
    uint32_t ns = 0;
    *timed = 0;
    if (!fb_stages(g, device, info->pStages, info->stageCount, h, mode, &b, &ns)) return VK_ERROR_INITIALIZATION_FAILED;
    VkGraphicsPipelineCreateInfo ci = *info;
    ci.stageCount = ns;
    ci.pStages = b.st;
    unsigned c0 = tls_contained;
    tls_variant = 1;
    if (mode == FB_INLINE) tls_fb_code = b.icb_code, tls_fb_size = b.icb_size; /* =spincall host test: the code the driver gets */
    VkResult r = armed_gfx(g, device, cache, 1, &ci, a, out, h, stg, nh, timed, NULL);
    if (mode == FB_INLINE) tls_fb_code = NULL, tls_fb_size = 0;
    tls_variant = 0;
    fb_free(g, device, &b);
    VKB_WARN("compile fallback (%s) for stages h-%016llx...: %s", fb_names[mode], (unsigned long long)(nh ? h[0] : 0),
             r == VK_SUCCESS ? "built" : *timed ? "timed out too" : g->vss && tls_contained > c0 ? "crashed the driver too" : "failed");
    /* the constant-colour stand-in crashed too (Forza Horizon 4's vertex shaders on a Mali-G925 r49p1, a player log): of a
     * vertex + fragment pipeline only the vertex shader is left of the program's, so it is the crasher: condemned (this run and
     * bad-stages, o=v: every pipeline with it gets FB_VSSTANDIN at once) and the stand-in asked with a stand-in vertex shader too.
     * Its crash and the stand-in's are this pipeline's: no further strike (strike_add). */
    uint32_t vi = 0;
    if (g->vss && mode == FB_STANDIN && r != VK_SUCCESS && !*timed && tls_contained > c0 && !g->poisoned && !g->dying && vs_fs_only(stg, nh, &vi)) {
        VKB_ERR("  the constant-colour stand-in crashed the driver too (device %u): the vertex shader h-%016llx is the crasher: the stand-in "
                "with a stand-in vertex shader (the pipeline draws nothing)", g->t->id, (unsigned long long)h[vi]);
        if (tls_gkey && tls_gnkey == nh) vsb_condemn(g, tls_gkey[vi]); /* its stage key: code + entry + specialization */
        r = try_fallback(g, device, cache, info, a, out, h, stg, nh, FB_VSSTANDIN, timed);
        if (r == VK_SUCCESS && tls_gkey && tls_gnkey == nh) {
            char stx[400], note[560];
            stages_text(h, stg, nh, stx, sizeof(stx));
            snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, its constant-colour stand-in crashed the driver too", stx);
            add_stuck_x(tls_gkey, nh, FB_VSSTANDIN, RETRY_MAX, 3, note);
        }
    }
    return r;
}

/* ------------------------------------------------------------------ the tessellation stand-in (VKBRIDGE_TESS_STANDIN)
 *
 * A D3D game's tessellated draws (vkd3d-proton and DXVK hull/domain shaders) crash some drivers' compilers (Mali-G720 r44p1, a
 * G720 tablet: signal 11 at 0x0, libGLES_mali.so+0x20ff820, the TCS and TES together; no SPIR-V rewrite that keeps the TCS body
 * was safe on the device), and after one such contained crash every later pipeline WITH tessellation stages hangs 10 s in that
 * driver (pipelines without them still build): a DX12 game exits on the failed PSO, a DX11 one stalls until its render-thread
 * watchdog. So the first contained crash of a pipeline with TCS/TES is not retried (tess_crash), and from then on no TCS/TES of
 * this process reaches the driver (tss_skip): such a pipeline gets, at once, a tessellation-free stand-in: a stand-in VS that puts
 * every vertex outside the clip volume (standin_vs) and, when it had one, the stand-in FS, with triangle-list topology and no
 * tessellation state (a pipeline without tessellation stages may not have a patch list); every draw with it draws nothing.
 * Primitive topology, patch control points and primitive restart leave its dynamic state: a client that sets the topology
 * dynamically (vkd3d-proton) sets it on a pipeline whose topology is static - the pipeline's own state stands. The crashed stage
 * sets go to <cache>/tess-crashes (with the driver build): a later run gives them the stand-in before any crash. A crash whose
 * stand-in builds is not counted toward POISON_AT. Pipelines that never crashed, before the first crash, are untouched. */
#define TSS_KNOWN_MAX 256
static pthread_mutex_t tss_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint32_t nh;
    uint64_t dkey;
    uint64_t h[STAGES_MAX];
    uint32_t stg[STAGES_MAX];
} tss_set[TSS_KNOWN_MAX];
static int tss_n, tss_loaded;
static int tss_crashed; /* a contained tessellation compile crash in this process */
static char tss_path[700];

static int has_tess(const uint32_t *stg, uint32_t nh)
{
    for (uint32_t i = 0; stg && i < nh; i++)
        if (stg[i] == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT || stg[i] == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT) return 1;
    return 0;
}

/* under tss_lock: <cache>/tess-crashes, once ("0x1=h-<hash> 0x2=h-<hash> ... d-<driver>" per line) */
static void tss_load(void)
{
    if (tss_loaded) return;
    tss_loaded = 1;
    const char *dir = vkb_pcache_dir();
    if (!dir) return;
    snprintf(tss_path, sizeof(tss_path), "%s/tess-crashes", dir);
    FILE *f = fopen(tss_path, "r");
    if (!f) return;
    char line[600];
    int got = 0;
    while (fgets(line, sizeof(line), f) && tss_n < TSS_KNOWN_MAX) {
        uint32_t nh = 0;
        uint64_t dk = 0;
        const char *p = line;
        for (;;) {
            unsigned st = 0;
            unsigned long long hv = 0;
            int used = 0;
            while (*p == ' ') p++;
            if (sscanf(p, "0x%x=h-%llx%n", &st, &hv, &used) == 2 && nh < STAGES_MAX) {
                tss_set[tss_n].stg[nh] = st, tss_set[tss_n].h[nh] = hv, nh++;
                p += used;
                continue;
            }
            if (sscanf(p, "d-%llx", &hv) == 1) dk = hv;
            break;
        }
        if (!nh) continue;
        tss_set[tss_n].nh = nh, tss_set[tss_n].dkey = dk;
        tss_n++, got++;
    }
    fclose(f);
    if (got)
        VKB_INFO("tessellation stand-ins: %d stage set(s) that crashed this driver's compiler in earlier runs get it at once (%s; delete it "
                 "to ask the driver again)", got, tss_path);
}

/* the reason a pipeline with TCS/TES gets the stand-in without reaching the driver, or NULL */
static const char *tss_skip(vkb_guard *g, const uint64_t *h, const uint32_t *stg, uint32_t nh)
{
    if (!has_tess(stg, nh)) return NULL;
    if (__atomic_load_n(&tss_crashed, __ATOMIC_ACQUIRE))
        return "a tessellation pipeline crashed this driver's compiler in this process: no TCS/TES reaches it again";
    int hit = 0;
    pthread_mutex_lock(&tss_lock);
    tss_load();
    for (int i = 0; i < tss_n && !hit && h && nh <= STAGES_MAX; i++)
        hit = tss_set[i].nh == nh && (!tss_set[i].dkey || tss_set[i].dkey == g->dkey) && !memcmp(tss_set[i].h, h, nh * sizeof(*h)) &&
              !memcmp(tss_set[i].stg, stg, nh * sizeof(*stg));
    pthread_mutex_unlock(&tss_lock);
    return hit ? "its stage set is known to crash this driver's compiler (tess-crashes)" : NULL;
}

static void tss_remember(vkb_guard *g, const uint64_t *h, const uint32_t *stg, uint32_t nh)
{
    if (!h || !nh || nh > STAGES_MAX) return;
    pthread_mutex_lock(&tss_lock);
    tss_load();
    int known = 0;
    for (int i = 0; i < tss_n && !known; i++)
        known = tss_set[i].nh == nh && !memcmp(tss_set[i].h, h, nh * sizeof(*h)) && !memcmp(tss_set[i].stg, stg, nh * sizeof(*stg));
    if (!known && tss_n < TSS_KNOWN_MAX) {
        tss_set[tss_n].nh = nh, tss_set[tss_n].dkey = g->dkey;
        memcpy(tss_set[tss_n].h, h, nh * sizeof(*h));
        memcpy(tss_set[tss_n].stg, stg, nh * sizeof(*stg));
        tss_n++;
        FILE *f = tss_path[0] ? fopen(tss_path, "a") : NULL;
        if (f) {
            for (uint32_t i = 0; i < nh; i++) fprintf(f, "%s0x%x=h-%016llx", i ? " " : "", stg[i], (unsigned long long)h[i]);
            fprintf(f, " d-%016llx\n", (unsigned long long)g->dkey);
            fclose(f);
        }
    }
    pthread_mutex_unlock(&tss_lock);
}

/* a crash branch of armed_gfx: this crash is the first of a pipeline with TCS/TES (the stand-in's path) */
static int tess_first(vkb_guard *g, uint32_t n, const uint32_t *stg, uint32_t nh)
{
    if (!g->tss || !has_tess(stg, nh)) return 0;
    __atomic_store_n(&tss_crashed, 1, __ATOMIC_RELEASE); /* also for a replay's compile: the driver is in the same state */
    return n == 1 && !tls_variant && !vkb_bg_compile;
}

static VkResult tess_crash(vkb_guard *g, const guard_arm *arm, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *infos,
                           const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed)
{
    tls_tess_hold = 1;
    tls_tess_held = 0;
    contained(g, "vkCreateGraphicsPipelines", arm, 0);
    tls_tess_hold = 0;
    for (uint32_t s = 0; s < infos[0].stageCount; s++) log_stage(&infos[0].pStages[s], 0, 1);
    tss_remember(g, h, stg, nh);
    VkResult r = !g->poisoned && !g->dying ? tess_standin(g, device, cache, infos, a, out, h, stg, nh, timed,
                                                          "its compile crashed the driver: not asked again, nor any TCS/TES after it")
                                           : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS && tls_tess_held) {
        int s = crash_retry_strike(g); /* the held crash counts after all */
        VKB_ERR("  the tessellation stand-in was not built: the crash counts (%d counted on the device%s)", s,
                g->poisoned ? "; device poisoned: no more pipelines on it" : "");
    }
    tls_tess_held = 0;
    if (r != VK_SUCCESS && out) out[0] = VK_NULL_HANDLE;
    return r;
}

static VkResult tess_standin(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *info,
                             const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                             const char *reason)
{
    *timed = 0;
    if (out) out[0] = VK_NULL_HANDLE;
    const vkb_srv_proc *p = g->t->proc;
    char stx[400];
    stages_text(h, stg, nh, stx, sizeof(stx));
    const char *why = info->stageCount > STAGES_MAX ? "too many stages" : NULL;
    for (const VkBaseInStructure *x = info->pNext; x && !why; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR || x->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT)
            why = "a pipeline library";
    if (!why && (info->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR)) why = "a pipeline library";
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    unsigned c0 = tls_contained;
    int vs = 0, fs = 0;
    if (!why) {
        fb_build b;
        memset(&b, 0, sizeof(b));
        uint32_t ns = 0;
        for (uint32_t i = 0; i < info->stageCount && !why; i++) {
            VkShaderStageFlagBits sb = info->pStages[i].stage;
            if (sb != VK_SHADER_STAGE_VERTEX_BIT && sb != VK_SHADER_STAGE_FRAGMENT_BIT) continue; /* TCS, TES (and a GS) left out */
            VkShaderModule m = sb == VK_SHADER_STAGE_VERTEX_BIT ? fb_module(g, device, &b, standin_vs, sizeof(standin_vs))
                                                                : fb_module(g, device, &b, standin_fs, sizeof(standin_fs));
            if (!m) {
                why = "its modules were not made";
                break;
            }
            vs |= sb == VK_SHADER_STAGE_VERTEX_BIT, fs |= sb == VK_SHADER_STAGE_FRAGMENT_BIT;
            b.st[ns] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, sb, m, "main", NULL};
            ns++;
        }
        if (!why && !vs) why = "no vertex stage";
        if (!why) {
            VkGraphicsPipelineCreateInfo ci = *info;
            ci.stageCount = ns;
            ci.pStages = b.st;
            ci.pTessellationState = NULL;
            ci.flags &= ~(VkPipelineCreateFlags)(VK_PIPELINE_CREATE_DERIVATIVE_BIT);
            VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                         VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
            ci.pInputAssemblyState = &ia;
            VkDynamicState ds[64];
            VkPipelineDynamicStateCreateInfo dyn;
            if (info->pDynamicState) {
                dyn = *info->pDynamicState;
                uint32_t k = 0;
                for (uint32_t i = 0; i < info->pDynamicState->dynamicStateCount && k < 64; i++) {
                    VkDynamicState d = info->pDynamicState->pDynamicStates[i];
                    if (d == VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY || d == VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT ||
                        d == VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE)
                        continue;
                    ds[k++] = d;
                }
                dyn.dynamicStateCount = k;
                dyn.pDynamicStates = ds;
                ci.pDynamicState = &dyn;
            }
            vkb_guard_fallbacks++;
            tls_variant = 1;
            r = armed_gfx(g, device, cache, 1, &ci, a, out, h, stg, nh, timed, NULL);
            tls_variant = 0;
        }
        fb_free(g, device, &b);
    }
    if (why)
        VKB_ERR("%s (pid %d), device %u: graphics pipeline, stages %s: tessellation stand-in: not made (%s): the call fails",
                p && p->comm[0] ? p->comm : "?", p ? p->pid : 0, g->t->id, stx, why);
    else
        VKB_WARN("%s (pid %d), device %u: graphics pipeline, stages %s: tessellation stand-in: tessellation-free, draws nothing (stand-in VS%s, "
                 "triangle list; %s): %s", p && p->comm[0] ? p->comm : "?", p ? p->pid : 0, g->t->id, stx, fs ? " + FS" : "", reason,
                 r == VK_SUCCESS ? "built" : *timed ? "timed out" : tls_contained > c0 ? "crashed the driver too" : "failed");
    if (r != VK_SUCCESS && out) out[0] = VK_NULL_HANDLE;
    *timed = 0;
    return r;
}

static int layer_fold_always(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_LAYER_GS_FOLD");
        /* also when the startup probe saw this driver draw a layer-only geometry stage wrong (and
         * a vertex shader's Layer right): server_probe.c; =0 keeps the stage */
        v = e && *e ? *e == '1' : vkb_probe_flag(VKB_PROBE_FLAG_GS_FOLD);
    }
    return v;
}

/* One pipeline whose fragment stage is UE4's colour-grading LUT (vkb_fs_is_ue4_lut). */
static int is_lut_pipeline(const VkGraphicsPipelineCreateInfo *info, const uint64_t *h, uint32_t nh)
{
    for (uint32_t s = 0; s < info->stageCount && s < nh; s++) {
        if (info->pStages[s].stage != VK_SHADER_STAGE_FRAGMENT_BIT) continue;
        size_t size = 0;
        int own = 0;
        uint32_t *code = stage_code(&info->pStages[s], h[s], &size, &own);
        int lut = code && vkb_fs_is_ue4_lut(code, size);
        if (own) free(code);
        return lut;
    }
    return 0;
}

/* ------------------------------------------------------------------ the capability check */

/*
 * A pipeline whose SPIR-V asks for what the driver lacks never reaches the driver's compiler, which
 * has died on such input: ULTRAKILL's Unity vertex shader (gl_ClipDistance in gl_PerVertex, Mali r44p1
 * without shaderClipDistance: SIGSEGV at 0x40) and No Man's Sky's glslang vertex shaders (a player log G925
 * r49p1: 0x18 x3, a player log G615 r44p1: 0x40 x3, the device poisoned, then the server died in a draw).
 * Both times the bridge's clip rewrite (spirv_clip.c) had not taken the built-in out, and nothing
 * stopped the rest. The check sits here, the last layer before the driver: what reaches it is what the
 * emulations made of the program's pipeline, so anything an emulation takes care of never gets here.
 *
 * Decided at the device's creation (vkb_guard_device_init): what the driver lacks of what SPIR-V can
 * ask (its VkPhysicalDeviceFeatures; VKBRIDGE_FAKE_MISSING=clip/cull imitates it on a host), and the
 * dynamic states the driver gave no entry point to set (its vkCmdSetCullMode etc. NULL). Per pipeline:
 * each stage's needs, found when its module was made (spirv_caps.c, the module's preamble). Nothing in
 * any draw or submit.
 *   - A clip or cull distance built-in or capability on a driver without the feature: the pipeline is
 *     refused (VK_ERROR_INITIALIZATION_FAILED, what a contained compile crash answers: DXVK and
 *     vkd3d-proton log a failed pipeline and skip its draws) and said loudly. No working session in the
 *     players' logs shows one (the rewrite's "could not be demoted" is only in NMS's two, both crashed).
 *   - Anything else the driver lacks (64-bit or 16-bit integers, 64-bit floats, cube arrays, sample
 *     shading, storage image formats ..., a dynamic state with no setter): said once per kind and passed
 *     on as before - no crash of a driver is known for those, and a driver that takes them anyway draws.
 * VKBRIDGE_CAP_GATE=strict refuses those too; =log refuses nothing (says what would be); =0 turns the
 * check off. VKBRIDGE_NO_CRASH_GUARD=1 turns it off with the rest of this file.
 */
static int cap_gate = -1; /* 0 off, 1 refuse clip/cull, 2 strict, 3 log only */

static void cap_env(void)
{
    if (cap_gate >= 0) return;
    const char *e = vkb_srv_env_global("VKBRIDGE_CAP_GATE");
    int v = 1;
    if (e && *e == '0') v = 0;
    else if (e && !strcmp(e, "strict")) v = 2;
    else if (e && !strcmp(e, "log")) v = 3;
    if (v != 1) VKB_INFO("capability check: %s (VKBRIDGE_CAP_GATE=%s)", v == 0 ? "off" : v == 2 ? "strict: every lack refused" : "log only", e);
    cap_gate = v;
}

static int cap_active(const vkb_guard *g) { return cap_gate > 0 && (g->lacks || g->ndyn); }

static const struct {
    VkDynamicState state;
    size_t setter; /* offsetof(vkb_dispatch, ...) */
    const char *name;
} cap_dyn[] = {
#define D(s, f) {VK_DYNAMIC_STATE_##s, offsetof(vkb_dispatch, f), #f}
    D(CULL_MODE, vkCmdSetCullMode), D(FRONT_FACE, vkCmdSetFrontFace), D(PRIMITIVE_TOPOLOGY, vkCmdSetPrimitiveTopology),
    D(VIEWPORT_WITH_COUNT, vkCmdSetViewportWithCount), D(SCISSOR_WITH_COUNT, vkCmdSetScissorWithCount),
    D(VERTEX_INPUT_BINDING_STRIDE, vkCmdBindVertexBuffers2), D(DEPTH_TEST_ENABLE, vkCmdSetDepthTestEnable),
    D(DEPTH_WRITE_ENABLE, vkCmdSetDepthWriteEnable), D(DEPTH_COMPARE_OP, vkCmdSetDepthCompareOp),
    D(DEPTH_BOUNDS_TEST_ENABLE, vkCmdSetDepthBoundsTestEnable), D(STENCIL_TEST_ENABLE, vkCmdSetStencilTestEnable),
    D(STENCIL_OP, vkCmdSetStencilOp), D(RASTERIZER_DISCARD_ENABLE, vkCmdSetRasterizerDiscardEnable),
    D(DEPTH_BIAS_ENABLE, vkCmdSetDepthBiasEnable), D(PRIMITIVE_RESTART_ENABLE, vkCmdSetPrimitiveRestartEnable),
    D(PATCH_CONTROL_POINTS_EXT, vkCmdSetPatchControlPointsEXT), D(LOGIC_OP_EXT, vkCmdSetLogicOpEXT),
    D(VERTEX_INPUT_EXT, vkCmdSetVertexInputEXT),
#undef D
};

static void cap_device(vkb_guard *g, vkb_srv_table *t)
{
    cap_env();
    if (!cap_gate) return;
    const vkb_srv_table *inst = t->parent;
    if (inst && inst->real.vkGetPhysicalDeviceFeatures && t->physical) {
        VkPhysicalDeviceFeatures f;
        memset(&f, 0, sizeof(f));
        inst->real.vkGetPhysicalDeviceFeatures(t->physical, &f);
        if (!f.shaderClipDistance || vkb_emu_faked("clip")) g->lacks |= VKB_SPVCAP_CLIP;
        if (!f.shaderCullDistance || vkb_emu_faked("cull")) g->lacks |= VKB_SPVCAP_CULL;
        if (!f.shaderFloat64) g->lacks |= VKB_SPVCAP_F64;
        if (!f.shaderInt64 || vkb_emu_faked("int64")) g->lacks |= VKB_SPVCAP_I64;
        if (!f.shaderInt16) g->lacks |= VKB_SPVCAP_I16;
        if (!f.geometryShader) g->lacks |= VKB_SPVCAP_GEOM;
        if (!f.tessellationShader) g->lacks |= VKB_SPVCAP_TESS;
        if (!f.imageCubeArray) g->lacks |= VKB_SPVCAP_CUBE_ARRAY;
        if (!f.sampleRateShading) g->lacks |= VKB_SPVCAP_SAMPLE_RATE;
        if (!f.shaderImageGatherExtended) g->lacks |= VKB_SPVCAP_GATHER_EXT;
        if (!f.shaderStorageImageMultisample) g->lacks |= VKB_SPVCAP_MS_STORAGE;
        if (!f.shaderStorageImageExtendedFormats) g->lacks |= VKB_SPVCAP_EXT_FORMATS;
        if (!f.shaderStorageImageReadWithoutFormat) g->lacks |= VKB_SPVCAP_READ_NOFMT;
        if (!f.shaderStorageImageWriteWithoutFormat) g->lacks |= VKB_SPVCAP_WRITE_NOFMT;
    }
    g->refuse = cap_gate == 3 ? 0 : cap_gate == 2 ? g->lacks : g->lacks & (VKB_SPVCAP_CLIP | VKB_SPVCAP_CULL);
    /* shaderInt64 reported to DXVK without the driver having it (VKB_EMU_INT64, server_emu.c): a module that
     * declares Int64 anyway is refused here, never handed to a driver that cannot take it */
    const char *i64 = vkb_srv_env("VKBRIDGE_EMU_INT64");
    int int64_emu = (g->lacks & VKB_SPVCAP_I64) && vkb_emu_int64_for(t) && !(i64 && !strcmp(i64, "0"));
    if (int64_emu && cap_gate != 3) g->refuse |= VKB_SPVCAP_I64;
    for (size_t i = 0; i < sizeof(cap_dyn) / sizeof(cap_dyn[0]) && g->ndyn < sizeof(g->dyn) / sizeof(g->dyn[0]); i++)
        if (!*(void *const *)((const char *)&t->real + cap_dyn[i].setter)) g->dyn[g->ndyn++] = cap_dyn[i].state;
    if (g->lacks) {
        char txt[600];
        vkb_spv_caps_text(g->lacks, txt, sizeof(txt));
        VKB_INFO("capability check: device %u's driver lacks %s; %s", t->id, txt,
                 !g->refuse ? "said, not refused"
                 : (g->refuse & VKB_SPVCAP_I64) && cap_gate != 2 ? "a pipeline that still asks for clip/cull distances or Int64 (reported to DXVK) at the driver is refused"
                 : "a pipeline that still asks for clip/cull distances at the driver is refused");
    }
}

static const char *cap_dyn_name(VkDynamicState d)
{
    for (size_t i = 0; i < sizeof(cap_dyn) / sizeof(cap_dyn[0]); i++)
        if (cap_dyn[i].state == d) return cap_dyn[i].name;
    return "?";
}

/* 1 when the pipeline of these stages (and dynamic states) is refused; says what it lacks (call NULL: quiet) */
static int cap_refuses(vkb_guard *g, const char *call, const VkPipelineShaderStageCreateInfo *stages, uint32_t n, size_t stride,
                       const VkPipelineDynamicStateCreateInfo *ds)
{
    static uint32_t said_bits, said_dyn; /* the kinds passed on that were said already (once per process) */
    static uint64_t refused;
    int refuse = 0;
    for (uint32_t i = 0; i < n; i++) {
        const VkPipelineShaderStageCreateInfo *st = (const VkPipelineShaderStageCreateInfo *)((const char *)stages + i * stride);
        uint32_t miss = stage_needs(st) & g->lacks;
        if (!miss) continue;
        uint32_t bad = miss & g->refuse;
        if (bad) refuse = 1;
        if (!call) continue;
        uint32_t fresh = miss & ~bad & ~__atomic_fetch_or(&said_bits, miss & ~bad, __ATOMIC_RELAXED);
        uint64_t k = bad ? __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED) : 0;
        if (!fresh && !(bad && (k <= 8 || !(k & (k - 1))))) continue;
        char txt[600];
        vkb_spv_caps_text(bad ? bad : fresh, txt, sizeof(txt));
        const vkb_srv_proc *p = g->t->proc;
        if (bad)
            VKB_ERR("capability check: %s on device %u (%s, pid %d): stage 0x%x (SPIR-V h-%016llx) asks for %s, which the driver lacks "
                    "and no emulation took out - refused before the driver (VK_ERROR_INITIALIZATION_FAILED): Mali's compiler died on "
                    "this (ULTRAKILL, No Man's Sky); %llu refused so far",
                    call, g->t->id, p && p->comm[0] ? p->comm : "?", p ? p->pid : 0, (unsigned)st->stage, (unsigned long long)code_hash(st),
                    txt, (unsigned long long)k);
        else
            VKB_WARN("capability check: %s on device %u (%s, pid %d): stage 0x%x (SPIR-V h-%016llx) asks for %s, which the driver lacks - "
                     "passed on as before (no driver crash known for it; VKBRIDGE_CAP_GATE=strict refuses it; said once)",
                     call, g->t->id, p && p->comm[0] ? p->comm : "?", p ? p->pid : 0, (unsigned)st->stage, (unsigned long long)code_hash(st), txt);
    }
    for (uint32_t i = 0; ds && g->ndyn && i < ds->dynamicStateCount; i++)
        for (uint32_t k = 0; k < g->ndyn; k++) {
            if (ds->pDynamicStates[i] != g->dyn[k]) continue;
            if (cap_gate == 2) refuse = 1;
            uint32_t bit = 1u << (k & 31);
            if (call && (cap_gate == 2 || !(__atomic_fetch_or(&said_dyn, bit, __ATOMIC_RELAXED) & bit)))
                VKB_WARN("capability check: %s on device %u: dynamic state %d asked for, the driver gave no %s to set it - %s",
                         call, g->t->id, (int)g->dyn[k], cap_dyn_name(g->dyn[k]),
                         cap_gate == 2 ? "refused (VKBRIDGE_CAP_GATE=strict)" : "passed on as before (said once)");
        }
    return refuse;
}

static VkResult gfx_guarded(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *infos,
                            const VkAllocationCallbacks *a, VkPipeline *out);
static VkResult compute_guarded(VkDevice device, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *infos,
                                const VkAllocationCallbacks *a, VkPipeline *out);

static VkResult gfx_guarded_in(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *infos,
                               const VkAllocationCallbacks *a, VkPipeline *out);

/* VKBRIDGE_COMPILE_SERIAL=1: a top-level pipeline create of the device waits until no other is inside (gd_Create*Pipelines);
 * a create made from inside one on the same thread (a layer's helper, the guard's retry or stand-in) passes. Returns 1 if this
 * call took the device's turn (serial_leave gives it back). A compile the watchdog interrupted stays in the driver on its
 * runner after its create returned: the next create may meet it there (as without the switch). Also on from a device's first
 * counted contained crash (strike_add). */
static int serial_enter(vkb_guard *g)
{
    if (!g || !__atomic_load_n(&g->serial, __ATOMIC_ACQUIRE) || tls_serial) return 0;
    if (pthread_mutex_trylock(&g->serial_mu)) {
        double t0 = mono_s();
        pthread_mutex_lock(&g->serial_mu);
        double w = mono_s() - t0;
        g->serial_wait_s += w; /* under the lock */
        if (g->serial_waits++ == 0)
            VKB_INFO("device %u: %s: a pipeline create waited %.0f ms for another of the device's (logged once; totals at the device's end)",
                     g->t->id, g->serial_auto ? "serial after a contained crash" : "VKBRIDGE_COMPILE_SERIAL", w * 1000);
    }
    tls_serial = 1;
    return 1;
}
static void serial_leave(vkb_guard *g, int held)
{
    if (!held) return;
    tls_serial = 0;
    pthread_mutex_unlock(&g->serial_mu);
}

/* the pipeline this thread handles (strike_add, try_fallback) is gfx_guarded_in's for its time, then the caller's again */
static VkResult gfx_guarded(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *infos,
                            const VkAllocationCallbacks *a, VkPipeline *out)
{
    static __thread int depth; /* a create asked again from inside one (retry_once) is the same create */
    uint64_t sid = tls_strike_id;
    const uint64_t *gk = tls_gkey;
    uint32_t gn = tls_gnkey;
    int st = tls_struck;
    if (!depth++) tls_struck = 0;
    VkResult r = gfx_guarded_in(device, cache, n, infos, a, out);
    depth--;
    tls_strike_id = sid, tls_gkey = gk, tls_gnkey = gn, tls_struck = st;
    return r;
}

static VkResult gfx_guarded_in(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *infos,
                               const VkAllocationCallbacks *a, VkPipeline *out)
{
    vkb_guard *g = find(device);
    if (!g) return VK_ERROR_INITIALIZATION_FAILED;
    if (g->poisoned) { /* -3, as any one pipeline that failed: DEVICE_LOST made vkd3d-proton / DXVK take the device as gone */
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (cap_active(g)) {
        unsigned char small[16], *ref = n <= 16 ? small : calloc(n, 1);
        uint32_t nref = 0;
        for (uint32_t i = 0; ref && i < n; i++)
            nref += ref[i] = (unsigned char)cap_refuses(g, "vkCreateGraphicsPipelines", infos[i].pStages, infos[i].stageCount,
                                                        sizeof(*infos[i].pStages), infos[i].pDynamicState);
        if (nref) {
            /* the others are built one by one, as asked; the refused get null handles */
            for (uint32_t i = 0; i < n; i++)
                if (ref[i]) out[i] = VK_NULL_HANDLE;
                else if (gfx_guarded(device, cache, 1, &infos[i], a, &out[i]) != VK_SUCCESS) out[i] = VK_NULL_HANDLE;
            if (ref != small) free(ref);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (ref != small) free(ref);
    }
    if (!armable()) {
        for (uint32_t i = 0; i < n; i++) test_fault(infos[i].pStages, infos[i].stageCount, sizeof(*infos[i].pStages));
        test_fbstage(infos, n, sizeof(*infos), 0);
        return g->gfx(device, cache, n, infos, a, out);
    }
    uint64_t h[STAGES_MAX], key[STAGES_MAX];
    uint32_t stg[STAGES_MAX];
    uint32_t nh = gfx_hashes(infos, n, h, stg, key);
    tls_strike_id = n == 1 && nh ? tried_key(key, nh) : 0;
    tls_gkey = n == 1 && nh ? key : NULL;
    tls_gnkey = n == 1 ? nh : 0;
    int timed = 0;
    VkResult r;
    int known = tls_retrying || is_healed(key, nh) ? 0 : is_stuck(key, nh);
    if (known && (known - 1 == FB_STANDIN || (known - 1 == FB_LUT && !__atomic_load_n(&lut_inl_cut, __ATOMIC_ACQUIRE))) && n == 1 &&
        !tls_retrying && inline_on() && !crash_of(key, nh) && !inl_failed(key, nh)) {
        /* a listed stand-in pipeline (m=2, the driver never finished it; or m=4, a UE4 LUT that got the neutral LUT,  12-10) is
         * asked once with every function inlined (FB_INLINE): built, it is kept that way (m=2 / m=4 f=1); not built, f=2 and the list's
         * usual handling */
        int lut = known - 1 == FB_LUT;
        char stx[400];
        stages_text(h, stg, nh, stx, sizeof(stx));
        r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_UNGUARD, &timed); /* compiles nothing without the bridge's read guard */
        if (r == VK_SUCCESS) {
            VKB_WARN("pipeline (stages %s) got a stand-in in an earlier run: built without its read guard (its own shaders), kept that way", stx);
            remember("vkCreateGraphicsPipelines", h, key, stg, nh, FB_UNGUARD);
            return r;
        }
        VKB_WARN("pipeline (stages %s) got the %s stand-in in an earlier run: asked with every function inlined first", stx,
                 lut ? "neutral colour-grading LUT" : "constant-colour");
        if (!timed) r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_INLINE, &timed);
        if (r == VK_SUCCESS) {
            VKB_WARN("  built with every function inlined (its own shaders): kept that way");
            tls_inl_lut = lut;
            remember("vkCreateGraphicsPipelines", h, key, stg, nh, FB_INLINE);
            tls_inl_lut = 0;
            return r;
        }
        if (lut && timed) __atomic_store_n(&lut_inl_cut, 1, __ATOMIC_RELEASE); /* an inlined LUT that hangs too: no more of those this run */
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        inl_mark(key, nh, "vkCreateGraphicsPipelines: with every function inlined it did not build either (f=2)");
    }
    if (known) {
        int mode = known - 1;
        /* UE4's CombineLUTs (a colour-grading LUT) that timed out in an earlier run got its neutral stand-in, and
         * the stand-in stayed for ever (a player log, Sifu: two 10 s timeouts, no colour grading in any game after
         * that). As a compute pipeline that did not finish is (above), it is compiled again once in a later run
         * with twice the limit, written down before it starts (a compile that hangs is not repeated): built, it
         * is kept as "built with a longer limit" (m=5) and built with that limit from then on; not built, the
         * stand-in as before (m=4, t=2: no third try). */
        double base = g->limit > 0 ? g->limit : g->limit < 0 ? 0 : timeout_s;
        int slow = mode == FB_SLOW;
        /* in flight when the driver crashed on its own thread (vkb_guard_crash_suspects): 1 its stand-in, 2 one try */
        int cx = crash_of(key, nh);
        int lut_known = mode == FB_LUT && __atomic_load_n(&lut_spins, __ATOMIC_ACQUIRE);
        int tries = (mode == FB_LUT || mode == FB_STANDIN || slow) && !lut_known && n == 1 && (base > 0 || cx) && !tls_retrying
                        ? stuck_tries_take(key, nh, mode) : 0;
        if (tries) {
            int step = slow ? tries : tries + 1;
            double lim = base * (double)(1 << (step - 1)), t0 = mono_s();
            char stx[400], note[480];
            stages_text(h, stg, nh, stx, sizeof(stx));
            if (cx && !slow) {
                VKB_WARN("pipeline (stages %s) was in flight when the driver crashed in an earlier run: asked of the driver again (try %d of %d)",
                         stx, step, RETRY_MAX);
                snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, try %d after the driver's crash", stx, step);
                add_stuck_x(key, nh, mode, step, cx, note); /* first: a try that crashes again is not repeated for ever */
            } else if (!slow) {
                if (mode == FB_LUT)
                    VKB_WARN("UE4 colour-grading LUT pipeline (stages %s) got its neutral stand-in in an earlier run: compiled again with %.0f s",
                             stx, lim);
                else
                    VKB_WARN("pipeline (stages %s) got the constant-colour stand-in in an earlier run: compiled again with %.0f s (try %d of %d)",
                             stx, lim, step, RETRY_MAX);
                snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, try %d with %.0f s", stx, step, lim);
                add_stuck(key, nh, mode, step, note); /* first: a try that hangs is not repeated */
            }
            tls_limit = lim;
            tls_trying = 1;
            r = VK_ERROR_INITIALIZATION_FAILED;
            if (!cx && !slow) { /* without the bridge's read guard first (compiles nothing when no stage has one) */
                r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_UNGUARD, &timed);
                if (r == VK_SUCCESS) {
                    tls_trying = 0;
                    tls_limit = 0;
                    if (mode == FB_STANDIN) __atomic_store_n(&retry_busy, 0, __ATOMIC_RELEASE);
                    VKB_WARN("  built without its read guard, in %.1f s: built that way from now on (stuck-pipelines m=11)", mono_s() - t0);
                    snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, built without its read guard", stx);
                    add_stuck(key, nh, FB_UNGUARD, 1, note);
                    return r;
                }
            }
            if (!timed) r = armed_gfx(g, device, cache, 1, infos, a, out, h, stg, nh, &timed, key);
            tls_trying = 0;
            tls_limit = 0;
            if (mode == FB_STANDIN) __atomic_store_n(&retry_busy, 0, __ATOMIC_RELEASE);
            if (r == VK_SUCCESS && cx && !slow) {
                VKB_WARN("  built fine, in %.1f s: no longer a crash suspect, off the list (its own fragment shader from now on)", mono_s() - t0);
                snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, built after the crash", stx);
                add_stuck(key, nh, FB_SLOW, 1, note); /* m=5 t=1: not stuck (is_stuck) */
                return r;
            }
            if (r == VK_SUCCESS) {
                if (!slow) {
                    VKB_WARN("  built this time, in %.1f s: built with %.0f s from now on, with its %s", mono_s() - t0, lim,
                             mode == FB_LUT ? "colour grading" : "own fragment shader");
                    snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, %.1f s of %.0f s", stx, mono_s() - t0, lim);
                    add_stuck(key, nh, FB_SLOW, step, note);
                    if (mode == FB_LUT) __atomic_store_n(&lut_spins_blocked, 1, __ATOMIC_RELAXED); /* slow here, not spinning */
                }
                return r;
            }
            VKB_ERR("  %s with %.0f s: the stand-in again", timed ? "timed out" : "failed", lim);
            if (timed) __atomic_store_n(&retry_cut, 1, __ATOMIC_RELAXED);
            if (timed && mode == FB_LUT && !__atomic_load_n(&lut_spins_blocked, __ATOMIC_RELAXED) &&
                !__atomic_exchange_n(&lut_spins, 1, __ATOMIC_ACQ_REL))
                VKB_WARN("  this driver's compiler spins on the UE4 LUT shape: every LUT pipeline gets its stand-in at once from now on");
            if (slow) {
                /* m=5 came from one of the two: the LUT's own stand-in, or the constant colour */
                mode = is_lut_pipeline(infos, h, nh) ? FB_LUT : FB_STANDIN;
                snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, timed out with %.0f s", stx, lim);
                add_stuck(key, nh, mode, mode == FB_LUT ? 2 : step, note);
            }
        }
        r = VK_ERROR_INITIALIZATION_FAILED;
        if (cx == 1) crash_given(key, nh, mode, h, stg, "vkCreateGraphicsPipelines");
        if (mode != FB_FAIL && n == 1) {
            VKB_ONCE(VKB_LOG_WARN, "a pipeline the driver never finished compiling was asked for again: its fallback at once (logged once)");
            r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, mode, &timed);
        }
        if (r == VK_SUCCESS) return r;
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        /* a crash suspect is asked of the driver only by its one written-down try above, never again here */
        if (cx) return r;
        /* No fallback built it: a failed pipeline is worse than a slow one (Zink in Xwayland binds the
         * missing pipeline and the driver faults - the Pixel 6 Pro's G78 at every Steam start, after
         * one hang while Half-Life 2's shaders were pre-compiled beside it). The driver gets it again
         * under the watchdog, once per run: a hang that does not repeat is gone, one that does costs
         * one timeout and the fallbacks below. */
        if (!retry_once(key, nh)) return r;
        VKB_WARN("a pipeline the driver never finished compiling got no fallback: the driver is asked again (once this run)");
        tls_retrying = 1;
        tls_retry_cut = 0;
        r = gfx_guarded(device, cache, n, infos, a, out);
        tls_retrying = 0;
        if (r == VK_SUCCESS && !tls_retry_cut) {
            char stx[400], note[480];
            heal(key, nh);
            VKB_WARN("  the driver built it this time");
            stages_text(h, stg, nh, stx, sizeof(stx));
            snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, built when asked again", stx);
            add_stuck(key, nh, FB_SLOW, 1, note); /* a compile that finished is not stuck: off the list */
        }
        return r;
    }
    /* a vertex shader whose constant-colour stand-in crashed this driver (vsb_*): the stand-in with a stand-in vertex shader
     * at once, not asked of the driver */
    uint64_t bvs = 0;
    if (g->vss && n == 1 && !tls_retrying && vsb_hit(g, h, key, stg, nh, &bvs)) {
        char stx[400];
        stages_text(h, stg, nh, stx, sizeof(stx));
        int said = __atomic_add_fetch(&bst_hits_said, 1, __ATOMIC_RELAXED);
        if (said <= 256)
            VKB_WARN("pipeline (stages %s) uses vertex shader h-%016llx that crashed the driver with the stand-in too: its stand-in with a "
                     "stand-in vertex shader at once, not asked of the driver (bad-stages)%s", stx, (unsigned long long)bvs,
                     said == 256 ? "; further such lines not logged" : "");
        r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_VSSTANDIN, &timed);
        if (r == VK_SUCCESS) return r;
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    /* A fragment shader that crashed this driver (bst_*), paired anew: the stand-in at once, not asked of the driver */
    uint64_t bfs = 0;
    if (n == 1 && !tls_retrying && bst_hit(g, h, stg, nh, &bfs)) {
        char stx[400];
        stages_text(h, stg, nh, stx, sizeof(stx));
        int said = __atomic_add_fetch(&bst_hits_said, 1, __ATOMIC_RELAXED);
        if (said <= 256)
            VKB_WARN("pipeline (stages %s) uses fragment shader h-%016llx that crashed the driver: its stand-in at once, not asked of the "
                     "driver (bad-stages)%s", stx, (unsigned long long)bfs, said == 256 ? "; further such lines not logged" : "");
        r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_STANDIN, &timed);
        if (r == VK_SUCCESS) return r;
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    /* The startup probe saw this driver's compiler spin on the LUT's shape (server_probe.c): its
     * stand-in at once instead of after a timeout (before the
     * geometry fold: the spin is the worse failure). */
    int spins = __atomic_load_n(&lut_spins, __ATOMIC_ACQUIRE), cut = __atomic_load_n(&lut_cut, __ATOMIC_ACQUIRE);
    int lut_now = vkb_probe_flag(VKB_PROBE_FLAG_LUT_NOW) || spins || cut;
    if (n == 1 && (lut_now || (__atomic_load_n(&lut_inl, __ATOMIC_ACQUIRE) && lut_inl_may())) && is_lut_pipeline(infos, h, nh)) {
        int itimed = 0;
        /*  12-10: asked with every function inlined first (Stray's CombineLUTs sets: the original TIMEOUT on the G925 tablet, inlined
         * 144 ms, probe round 5) - its real colour grading; until an inlined LUT runs out of time too in this run (lut_inl_cut) */
        if (inline_on() && !inl_failed(key, nh) && !__atomic_load_n(&lut_inl_cut, __ATOMIC_ACQUIRE)) {
            r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_INLINE, &itimed);
            if (r == VK_SUCCESS) {
                VKB_ONCE(VKB_LOG_WARN, "UE4 colour-grading LUT pipeline built with every function inlined instead of its neutral stand-in "
                                       "(its own colour grading; VKBRIDGE_COMPILE_INLINE=0: the stand-in) (logged once)");
                tls_inl_lut = 1;
                remember("vkCreateGraphicsPipelines", h, key, stg, nh, FB_INLINE);
                tls_inl_lut = 0;
                return r;
            }
            for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
            if (itimed) __atomic_store_n(&lut_inl_cut, 1, __ATOMIC_RELEASE);
        }
        /* known by lut_inl alone: the neutral one only once an inlined LUT ran out of time too; else (nothing to inline) the driver below */
        r = lut_now || __atomic_load_n(&lut_inl_cut, __ATOMIC_ACQUIRE)
                ? try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_LUT, &timed) : VK_ERROR_INITIALIZATION_FAILED;
        if (r == VK_SUCCESS) {
            if (!lut_now) {
                VKB_ONCE(VKB_LOG_WARN, "UE4 colour-grading LUT pipeline not seen before built with its neutral stand-in: the inlined form of one "
                                       "ran out of time in this run too (logged once)");
                remember("vkCreateGraphicsPipelines", h, key, stg, nh, FB_LUT);
                if (itimed) inl_mark(key, nh, "vkCreateGraphicsPipelines: with every function inlined it did not build either (f=2)");
            } else if (spins || cut) {
                VKB_ONCE(VKB_LOG_WARN, "UE4 colour-grading LUT pipeline not seen before built with its neutral stand-in at once: %s (logged once)",
                         spins ? "this driver's compiler spun on the shape with twice the limit" : "another LUT pipeline timed out in this run");
                if (!spins) remember("vkCreateGraphicsPipelines", h, key, stg, nh, FB_LUT); /* retried once in a later run, as a timed-out one */
            } else
                VKB_WARN("UE4 colour-grading LUT pipeline built with its neutral stand-in at once: the startup probe saw this "
                         "driver's compiler spin on the shape (VKBRIDGE_PROBE_APPLY=0: compile it)");
            return r;
        }
    }
    /* VKBRIDGE_LAYER_GS_FOLD=1: every foldable pass-through geometry stage goes, before any timeout. */
    if (n == 1 && layer_fold_always()) {
        int has_gs = 0;
        for (uint32_t s = 0; s < infos[0].stageCount; s++) has_gs |= infos[0].pStages[s].stage == VK_SHADER_STAGE_GEOMETRY_BIT;
        if (has_gs) {
            r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_NOGS, &timed);
            if (r == VK_SUCCESS) return r;
        }
    }
    r = armed_gfx(g, device, cache, n, infos, a, out, h, stg, nh, &timed, key);
    if (!timed) return r;
    if (tls_own) { /* the server's own converter: cut (its caller retries it in the background), nothing listed, no fallback */
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        tls_guard_fail = 1;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (tls_mcut_kb > 0) { /* cut for its memory: the stand-in only (its own shaders), never the same code again */
        char st[400], note[560];
        stages_text(h, stg, nh, st, sizeof(st));
        snprintf(note, sizeof(note), "vkCreateGraphicsPipelines, stages %s, cut at +%ld MB in %.1f s (a shader pre-caching compile's memory)", st,
                 tls_mcut_kb / 1024, tls_mcut_el);
        tls_mcut_kb = 0;
        add_stuck_x(key, nh, FB_STANDIN, 1, 1, note);
        vkb_compile_gate_drop();
        r = n == 1 ? try_fallback(g, device, cache, infos, a, out, h, stg, nh, FB_STANDIN, &timed) : VK_ERROR_INITIALIZATION_FAILED;
        if (r == VK_SUCCESS) return r;
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    /* before the slot is given back: a LUT pipeline that waited for it is asked inlined first, no wait of its own. Not after a time-out
     * of a device whose cache wedged the driver (add_stuck_x). Taken back below when the inlined form is not what built this one. */
    int lut = n == 1 && is_lut_pipeline(infos, h, nh) && !vkb_pcache_aside(vkb_srv_current_table());
    int lut_set = lut && lut_inl_may() && !__atomic_exchange_n(&lut_inl, 1, __ATOMIC_ACQ_REL);
    vkb_compile_gate_drop(); /* interrupted: its fallbacks and stand-in never hold a compile-gate slot (the G720 tablet froze behind 3 such) */
    tls_retry_cut = 1;
    /* The driver never finished: the fallbacks. By default only fragment-level ones - on the G925
     * the geometry fold and float_controls2 stripping did not help (each costs a timeout) - the
     * best picture first; VKBRIDGE_COMPILE_FALLBACKS=gsfold,fc2 tries those before them. */
    int order[7], norder = 0;
    if (n == 1) order[norder++] = FB_UNGUARD; /* nothing is compiled when no stage has the bridge's read guard: the real picture */
    const char *extra = vkb_srv_env("VKBRIDGE_COMPILE_FALLBACKS");
    if (extra && strstr(extra, "gsfold")) order[norder++] = FB_NOGS;
    if (extra && strstr(extra, "fc2")) order[norder++] = FB_RELAXED;
    int inl_tried = 0, inl_built = 0;
    if (inline_on() && n == 1) order[norder++] = FB_INLINE, inl_tried = 1; /* the same code without calls first: the real picture */
    order[norder++] = FB_LUT;
    order[norder++] = FB_STANDIN;
    for (int k = 0; n == 1 && k < norder; k++) {
        r = try_fallback(g, device, cache, infos, a, out, h, stg, nh, order[k], &timed);
        if (r == VK_SUCCESS) {
            VKB_ERR("  the pipeline was built with its fallback: %s%s", fb_names[order[k]],
                    order[k] == FB_STANDIN ? " (its draws are wrong; the game goes on)"
                    : order[k] == FB_LUT    ? " (no colour grading; the picture keeps its content)"
                                            : "");
            inl_built = order[k] == FB_INLINE;
            if (lut && inl_built && lut_inl_may()) __atomic_store_n(&lut_inl, 1, __ATOMIC_RELEASE);
            else if (lut_set) __atomic_store_n(&lut_inl, 0, __ATOMIC_RELEASE);
            tls_inl_lut = inl_built && is_lut_pipeline(infos, h, nh); /* written m=4 f=1: an older build gives the neutral LUT */
            remember("vkCreateGraphicsPipelines", h, key, stg, nh, order[k]);
            tls_inl_lut = 0;
            if (inl_tried && !inl_built && order[k] != FB_UNGUARD) inl_mark(key, nh, "vkCreateGraphicsPipelines: built with every function inlined it was not either (f=2)");
            if (order[k] == FB_LUT) __atomic_store_n(&lut_cut, 1, __ATOMIC_RELEASE);
            return r;
        }
    }
    if (lut_set) __atomic_store_n(&lut_inl, 0, __ATOMIC_RELEASE);
    VKB_ERR("  no fallback built the pipeline: the call fails");
    remember("vkCreateGraphicsPipelines", h, key, stg, nh, FB_FAIL);
    for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
    return VK_ERROR_INITIALIZATION_FAILED;
}

/* Past the compile runners' cap (cj_held >= VKBRIDGE_COMPILE_HELD_MAX): a vkd3d-proton compute create the guard handles is not
 * compiled on its calling thread, where one asleep in the driver is never interrupted (the G720 tablet's T7 freeze): it fails with
 * tls_guard_fail and gd_CreateComputePipelines gives the compute stand-in (the pool's) at once. tls_cj_full: its line says so. */
static int compute_standin_on(vkb_guard *g);
static __thread int tls_cj_full;
static int cj_full_standin(vkb_guard *g, uint32_t n)
{
    if (n != 1 || !cj_enabled() || !timeout_sig || tls_late_cap > 0 || !compute_standin_on(g)) return 0;
    double lim = late_lim(tls_limit > 0 ? tls_limit : g->limit);
    if (!(lim > 0 || (lim == 0 && timeout_s > 0))) return 0; /* no limit: not interrupted, nothing held for it */
    return __atomic_load_n(&cj_held, __ATOMIC_RELAXED) >= cj_held_max;
}

__attribute__((noinline)) static VkResult armed_compute(vkb_guard *g, VkDevice device, VkPipelineCache cache, uint32_t n,
                                                        const VkComputePipelineCreateInfo *infos, const VkAllocationCallbacks *a,
                                                        VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                                                        const uint64_t *key)
{
    *timed = 0;
    if (__atomic_load_n(&g->solo, __ATOMIC_ACQUIRE) && !tls_solo) solo_gate(g); /* 0 unless a contained crash's retry runs */
    if (g->dying) {
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    {
        VkResult pr = VK_ERROR_INITIALIZATION_FAILED;
        if (pcc_try(g, 1, device, cache, n, infos, a, out, h, stg, nh, key, &pr, timed)) return pr;
    }
    {
        VkResult rr = VK_ERROR_INITIALIZATION_FAILED;
        guard_arm fa;
        double el = 0;
        fa.sig = 0;
        if (cj_call(g, 1, device, cache, n, infos, a, out, h, stg, nh, key, &rr, timed, &fa, &el)) {
            if (*timed && g->dying) { /* let go by its device's destroy: a plain failure, nothing on the stuck list */
                *timed = 0;
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (*timed) {
                const char *cn = tls_variant ? "vkCreateComputePipelines (fallback)" : "vkCreateComputePipelines";
                tls_guard_fail = 1;
                if (tls_mcut_kb > 0) mcut_line(g, cn, h, stg, nh, tls_mcut_kb, tls_mcut_el);
                else timed_out(g, cn, h, NULL, stg, nh, el, 1);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            if (fa.sig) {
                tls_guard_fail = 1;
                int defer = fa.sig != SIGABRT && crash_retry_may(g, n, key); /* a driver abort: not again */
                contained(g, "vkCreateComputePipelines", &fa, defer);
                for (uint32_t i = 0; i < n; i++) log_stage(&infos[i].stage, i, n);
                if (defer) return compute_crash_retry(g, device, cache, infos, a, out, h, stg, nh, timed, key);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (uint32_t i = 0; rr == VK_SUCCESS && out && i < n; i++) vkb_ll_pipeline(out[i], h, stg, n == 1 ? nh : 0, 1, n == 1 ? stages_write(h, nh) : -1);
            if (rr == VK_SUCCESS && n == 1) late_built(g, "vkCreateComputePipelines", h, stg, nh, key, el);
            return rr;
        }
    }
    if (cj_full_standin(g, n)) {
        char st[400];
        stages_text(h, stg, nh, st, sizeof(st));
        VKB_WARN("compile runners: all %d held: %s on device %u (stages %s) is not compiled on its calling thread (vkd3d-proton: the "
                 "compute stand-in at once; one asleep in the driver there would not be interrupted)",
                 cj_held_max, tls_variant ? "vkCreateComputePipelines (fallback)" : "vkCreateComputePipelines", g->t->id, st);
        tls_guard_fail = 1;
        tls_cj_full = 1;
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    guard_arm arm;
    arm.prev = tls_arm;
    arm.base = 0;
    arm.timed_out = 0;
    watch_slot *volatile w = NULL;
    if (sigsetjmp(arm.jb, 1)) {
        double el = w ? mono_s() - w->start : 0;
        watch_end(w);
        tls_guard_fail = 1;
        if (arm.timed_out) {
            *timed = 1;
            timed_out(g, tls_variant ? "vkCreateComputePipelines (fallback)" : "vkCreateComputePipelines", h, NULL, stg, nh, el, 0);
        } else {
            int defer = arm.sig != SIGABRT && crash_retry_may(g, n, key); /* a driver abort: not again */
            contained(g, "vkCreateComputePipelines", &arm, defer);
            for (uint32_t i = 0; i < n; i++) log_stage(&infos[i].stage, i, n);
            if (defer) {
                for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
                return compute_crash_retry(g, device, cache, infos, a, out, h, stg, nh, timed, key);
            }
        }
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    tls_arm = &arm;
    w = watch_begin(&arm, NULL, "vkCreateComputePipelines", g->t->id, late_lim(tls_limit > 0 ? tls_limit : g->limit), h, stg, nh, n ? &infos[0].stage : NULL, 1, key, 2);
    if (n && !test_noopt_spared(infos[0].flags)) test_fault(&infos[0].stage, n, sizeof(*infos));
    test_fbstage(infos, n, sizeof(*infos), 1);
    VkResult r = g->compute(device, cache, n, infos, a, out);
    tls_arm = arm.prev;
    watch_end(w);
    for (uint32_t i = 0; r == VK_SUCCESS && out && i < n; i++) vkb_ll_pipeline(out[i], h, stg, n == 1 ? nh : 0, 1, n == 1 ? stages_write(h, nh) : -1);
    return r;
}

static VkResult compute_crash_retry(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkComputePipelineCreateInfo *infos,
                                    const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh, int *timed,
                                    const uint64_t *key)
{
    crash_retry c;
    if (!crash_retry_begin(g, &c, "vkCreateComputePipelines", h, stg, nh)) {
        if (out) out[0] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult r = armed_compute(g, device, cache, 1, infos, a, out, h, stg, nh, timed, key);
    crash_retry_end(g, &c, r, *timed);
    if (r == VK_SUCCESS) tls_guard_fail = 0; /* built: not the guard's failure */
    else if (out) out[0] = VK_NULL_HANDLE;
    return r;
}

static VkResult compute_relaxed(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkComputePipelineCreateInfo *info,
                                const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh)
{
    fb_build b;
    uint32_t ns = 0;
    int timed = 0;
    if (!fb_stages(g, device, &info->stage, 1, h, FB_RELAXED, &b, &ns)) return VK_ERROR_INITIALIZATION_FAILED;
    VkComputePipelineCreateInfo ci = *info;
    ci.stage = b.st[0];
    tls_variant = 1;
    VkResult r = armed_compute(g, device, cache, 1, &ci, a, out, h, stg, nh, &timed, NULL);
    tls_variant = 0;
    fb_free(g, device, &b);
    VKB_WARN("compile fallback (%s) for compute stage h-%016llx: %s", fb_names[FB_RELAXED], (unsigned long long)h[0],
             r == VK_SUCCESS ? "built" : timed ? "timed out too" : "failed");
    return r;
}

/* FB_ICB (spirv_icbdyn.c): the compute stage with its uniform-array loads by a float-made index turned into selects. Mali's
 * compiler on the G925 r49p1 never finished Lies of P's tone-mapping shaders; the rewritten copy built in 81 ms on the S11
 * Ultra with the same output. *applied = 0 when the stage has no such load (nothing compiled). note: a stuck-pipelines line
 * written right before the compile (a listed pipeline's one try, i=1). */
static VkResult compute_icb(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkComputePipelineCreateInfo *info,
                            const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint64_t *key, const uint32_t *stg,
                            uint32_t nh, int *applied, const char *note)
{
    fb_build b;
    uint32_t ns = 0;
    int timed = 0;
    *applied = 0;
    if (!fb_stages(g, device, &info->stage, 1, h, FB_ICB, &b, &ns)) return VK_ERROR_INITIALIZATION_FAILED;
    *applied = 1;
    if (note) icb_mark(key, nh, note);
    VkComputePipelineCreateInfo ci = *info;
    ci.stage = b.st[0];
    double t0 = mono_s();
    tls_variant = 1;
    tls_fb_code = b.icb_code, tls_fb_size = b.icb_size;
    VkResult r = armed_compute(g, device, cache, 1, &ci, a, out, h, stg, nh, &timed, NULL);
    tls_fb_code = NULL, tls_fb_size = 0;
    tls_variant = 0;
    unsigned loads = b.icb_loads;
    fb_free(g, device, &b);
    VKB_WARN("compile fallback (icb: %u uniform-array loads by a float-made index made selects) for compute stage h-%016llx: %s in %.2f s",
             loads, (unsigned long long)h[0], r == VK_SUCCESS ? "built" : timed ? "timed out too" : "failed", mono_s() - t0);
    return r;
}

/* FB_UNGUARD (spirv_robustssbo.c): the compute stage without the storage-buffer read guards the bridge put in. Mali's compiler on the G925
 * r49p1 never finished four of Resident Evil 4's compute shaders with them (600-780 reads each) and the game ran without those
 * effects; without them they build. *applied = 0 when the stage has no guard (nothing compiled). */
static VkResult compute_unguarded(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkComputePipelineCreateInfo *info,
                                  const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh,
                                  int *applied, int *timed)
{
    fb_build b;
    uint32_t ns = 0;
    *applied = *timed = 0;
    if (!fb_stages(g, device, &info->stage, 1, h, FB_UNGUARD, &b, &ns)) return VK_ERROR_INITIALIZATION_FAILED;
    *applied = 1;
    VkComputePipelineCreateInfo ci = *info;
    ci.stage = b.st[0];
    double t0 = mono_s();
    tls_variant = 1;
    VkResult r = armed_compute(g, device, cache, 1, &ci, a, out, h, stg, nh, timed, NULL);
    tls_variant = 0;
    unsigned guards = b.icb_loads;
    fb_free(g, device, &b);
    VKB_WARN("compile fallback (read guard taken out: %u reads) for compute stage h-%016llx: %s in %.2f s", guards, (unsigned long long)h[0],
             r == VK_SUCCESS ? "built" : *timed ? "timed out too" : "failed", mono_s() - t0);
    return r;
}

/* FB_OPAQUE_LOOP (spirv_loopopaque.c, PowerVR only): the compute stage with its literal loop bounds >= 17 made opaque. PowerVR's
 * compiler (DXT 25.1) never finished a 32-step probe loop of a UE game's hash-table shader; the copy built in 0.25 s. *applied = 0
 * when the stage has no such loop or the device is not PowerVR's (nothing compiled). */
static VkResult compute_opaque(vkb_guard *g, VkDevice device, VkPipelineCache cache, const VkComputePipelineCreateInfo *info,
                               const VkAllocationCallbacks *a, VkPipeline *out, const uint64_t *h, const uint32_t *stg, uint32_t nh,
                               int *applied)
{
    fb_build b;
    uint32_t ns = 0;
    int timed = 0;
    *applied = 0;
    if (!g->pvr) return VK_ERROR_INITIALIZATION_FAILED;
    if (!fb_stages(g, device, &info->stage, 1, h, FB_OPAQUE_LOOP, &b, &ns)) return VK_ERROR_INITIALIZATION_FAILED;
    *applied = 1;
    VkComputePipelineCreateInfo ci = *info;
    ci.stage = b.st[0];
    double t0 = mono_s();
    tls_variant = 1;
    tls_fb_code = b.icb_code, tls_fb_size = b.icb_size;
    VkResult r = armed_compute(g, device, cache, 1, &ci, a, out, h, stg, nh, &timed, NULL);
    tls_fb_code = NULL, tls_fb_size = 0;
    tls_variant = 0;
    unsigned bounds = b.icb_loads;
    fb_free(g, device, &b);
    VKB_WARN("compile fallback (opaque loop: %u loop bounds made opaque) for compute stage h-%016llx: %s in %.2f s", bounds,
             (unsigned long long)h[0], r == VK_SUCCESS ? "built" : timed ? "timed out too" : "failed", mono_s() - t0);
    return r;
}

static VkResult compute_guarded(VkDevice device, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *infos,
                                const VkAllocationCallbacks *a, VkPipeline *out)
{
    vkb_guard *g = find(device);
    if (!g) return VK_ERROR_INITIALIZATION_FAILED;
    if (g->poisoned) { /* -3, as any one pipeline that failed: DEVICE_LOST made vkd3d-proton / DXVK take the device as gone */
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (cap_active(g)) {
        uint32_t nref = 0;
        for (uint32_t i = 0; i < n; i++) nref += cap_refuses(g, "vkCreateComputePipelines", &infos[i].stage, 1, sizeof(infos[i].stage), NULL);
        if (nref) {
            for (uint32_t i = 0; i < n; i++)
                if (cap_refuses(g, NULL, &infos[i].stage, 1, sizeof(infos[i].stage), NULL)) out[i] = VK_NULL_HANDLE;
                else if (compute_guarded(device, cache, 1, &infos[i], a, &out[i]) != VK_SUCCESS) out[i] = VK_NULL_HANDLE;
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    if (!armable()) {
        if (n && !test_noopt_spared(infos[0].flags)) test_fault(&infos[0].stage, n, sizeof(*infos));
        test_fbstage(infos, n, sizeof(*infos), 1);
        return g->compute(device, cache, n, infos, a, out);
    }
    uint64_t v = 0, h[1] = {n ? stage_hash(&infos[0].stage, &v) : 0};
    uint64_t key[1] = {h[0] ? h[0] ^ v : 0};
    uint32_t stg[1] = {VK_SHADER_STAGE_COMPUTE_BIT};
    uint32_t nh = n ? 1 : 0;
    int timed = 0;
    VkResult r;
    tls_dkey = g->dkey;
    int known = tls_own ? 0 : is_stuck(key, nh);
    int cx = known ? crash_of(key, nh) : 0; /* in flight when the driver crashed on its own thread: as in gfx_guarded */
    if (cx == 2 && n == 1) { /* listed by a contained crash in this run: only the same pipeline (stage + layout) is held back */
        uint64_t cl = crash_layout_of(key, nh);
        if (cl && cl != (uint64_t)(uintptr_t)infos[0].layout) known = 0, cx = 0;
    }
    if (cx >= 2 && n == 1 && crash_driver_check(key, nh, g->dkey, h, stg, "compute")) cx = crash_of(key, nh);
    double base = g->limit > 0 ? g->limit : g->limit < 0 ? 0 : timeout_s;
    if (known - 1 == FB_NOOPT && n == 1) { /* family E step 2: the driver crashed on it optimised in an earlier run, built without */
        VkComputePipelineCreateInfo ci = infos[0];
        ci.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
        VKB_ONCE(VKB_LOG_INFO, "compute pipelines the driver crashed on when optimised (stuck-pipelines m=6) are built without optimisation (logged once)");
        r = armed_compute(g, device, cache, 1, &ci, a, out, h, stg, nh, &timed, key);
        if (r != VK_SUCCESS && out) out[0] = VK_NULL_HANDLE;
        return r;
    }
    if (known - 1 == FB_ICB && n == 1) { /* built from its select-chain copy in an earlier run: that copy at once */
        int applied = 0;
        VKB_ONCE(VKB_LOG_INFO, "compute pipelines listed as built from their select-chain copy (stuck-pipelines m=7) are built that way at once (logged once)");
        r = compute_icb(g, device, cache, infos, a, out, h, key, stg, nh, &applied, NULL);
        if (r != VK_SUCCESS) {
            tls_guard_fail = 1;
            if (out) out[0] = VK_NULL_HANDLE;
        }
        return r;
    }
    if (known - 1 == FB_UNGUARD && n == 1) { /* built without its read guard in an earlier run: that way at once, no wait */
        int applied = 0, ut = 0;
        r = compute_unguarded(g, device, cache, infos, a, out, h, stg, nh, &applied, &ut);
        if (r == VK_SUCCESS) return r;
        if (out) out[0] = VK_NULL_HANDLE;
        if (applied) {
            char st[400], note[480];
            stages_text(h, stg, nh, st, sizeof(st));
            snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, without its read guard it did not build: asked as before", st);
            add_stuck(key, nh, FB_FAIL, 1, note);
            tls_guard_fail = 1;
            return r;
        }
        known = 0; /* no guard in it now (the switch is off): a pipeline like any other */
    }
    if (known - 1 == FB_OPAQUE_LOOP && n == 1 && g->pvr) { /* built from its opaque-bound copy in an earlier run: that copy at once */
        int applied = 0;
        VKB_ONCE(VKB_LOG_INFO, "compute pipelines listed as built with their loop bounds made opaque (stuck-pipelines m=9) are built that way at once (logged once)");
        r = compute_opaque(g, device, cache, infos, a, out, h, stg, nh, &applied);
        if (r != VK_SUCCESS) {
            char st[400], note[480];
            stages_text(h, stg, nh, st, sizeof(st));
            snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, its opaque-bound copy did not build: asked as before", st);
            add_stuck(key, nh, FB_FAIL, 1, note);
            tls_guard_fail = 1;
            if (out) out[0] = VK_NULL_HANDLE;
        }
        return r;
    }
    if (known - 1 == FB_FAIL && n == 1 && !cx && !icb_tried(key, nh)) {
        /* listed as never built (an earlier run, an older build): its select-chain copy once, when it has such loads */
        char st[400], note[480];
        stages_text(h, stg, nh, st, sizeof(st));
        snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, select-chain copy asked once", st);
        int applied = 0;
        r = compute_icb(g, device, cache, infos, a, out, h, key, stg, nh, &applied, note);
        if (applied && r == VK_SUCCESS) {
            snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, built from the select-chain copy", st);
            add_stuck(key, nh, FB_ICB, 1, note);
            return r;
        }
        if (applied) {
            for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
            tls_guard_fail = 1;
            return r; /* one try per run (the line went in first) */
        }
    }
    /* a crash suspect's try waits for a run in which this device has not crashed yet: a second contained crash on a device
     * with two crashing shaders would be its third (POISON_AT) and lose the device */
    int crash_wait = cx >= 2 && __atomic_load_n(&g->crashes, __ATOMIC_RELAXED) > 0;
    int slow = known - 1 == FB_SLOW, tries = !crash_wait && (slow || known - 1 == FB_FAIL) && n == 1 && (base > 0 || cx) ? stuck_tries_take(key, nh, known - 1) : 0;
    if (tries) {
        /* a failed one tries the next limit; a slow one builds with its own */
        int step = slow ? tries : tries + 1;
        double lim = base * (double)(1 << (step - 1)), t0 = mono_s();
        char st[400], note[480];
        stages_text(h, stg, nh, st, sizeof(st));
        if (cx && !slow) {
            VKB_WARN("compute stage h-%016llx crashed the driver in an earlier run: asked of the driver again without optimisation (try %d of %d)",
                     (unsigned long long)h[0], step, RETRY_MAX);
            snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, try %d after the driver's crash", st, step);
            add_stuck_x(key, nh, FB_FAIL, step, cx, note); /* first */
        } else if (!slow) {
            VKB_WARN("compute stage h-%016llx failed to build in an earlier run: tried again with %.0f s (try %d of %d)",
                     (unsigned long long)h[0], lim, step, RETRY_MAX);
            snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, try %d with %.0f s", st, step, lim);
            add_stuck(key, nh, FB_FAIL, step, note); /* first: a try that hangs is not repeated */
        }
        if (!slow && !cx && n == 1) { /* a shader with the bridge's read guard in it: without the guard first */
            int applied = 0, ut = 0;
            tls_limit = lim;
            tls_trying = 1;
            r = compute_unguarded(g, device, cache, infos, a, out, h, stg, nh, &applied, &ut);
            tls_trying = 0;
            tls_limit = 0;
            if (applied && r == VK_SUCCESS) {
                VKB_WARN("  built without its read guard, in %.1f s: built that way from now on (stuck-pipelines m=11)", mono_s() - t0);
                snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, built without its read guard", st);
                add_stuck(key, nh, FB_UNGUARD, 1, note);
                return r;
            }
            if (out) out[0] = VK_NULL_HANDLE;
            if (applied && ut) return r; /* the driver does not finish it either way: no second wait with the guard in */
        }
        if (!slow && !cx && n == 1 && g->pvr) { /* PowerVR: the rewritten module with its literal loop bounds made opaque first */
            int applied = 0;
            tls_limit = lim;
            tls_trying = 1;
            r = compute_opaque(g, device, cache, infos, a, out, h, stg, nh, &applied);
            tls_trying = 0;
            tls_limit = 0;
            if (applied && r == VK_SUCCESS) {
                VKB_WARN("  built with its loop bounds made opaque, in %.1f s: built that way from now on (stuck-pipelines m=9)", mono_s() - t0);
                snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, built with its loop bounds made opaque", st);
                add_stuck(key, nh, FB_OPAQUE_LOOP, 1, note);
                return r;
            }
            if (out) out[0] = VK_NULL_HANDLE;
        }
        tls_limit = lim;
        tls_trying = 1;
        VkComputePipelineCreateInfo noopt;
        const VkComputePipelineCreateInfo *use = infos;
        if (cx && !slow && n == 1) { /* family E step 2: the try after a crash goes without optimisation */
            crash_layout_set(key, nh, (uint64_t)(uintptr_t)infos[0].layout); /* this run's held-back pipeline is this one */
            noopt = infos[0];
            noopt.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
            use = &noopt;
        }
        r = armed_compute(g, device, cache, n, use, a, out, h, stg, nh, &timed, key);
        tls_trying = 0;
        tls_limit = 0;
        if (r == VK_SUCCESS && cx && !slow) {
            VKB_WARN("  built without optimisation, in %.1f s: built that way from now on (stuck-pipelines m=6)", mono_s() - t0);
            snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, built without optimisation after the crash", st);
            add_stuck(key, nh, FB_NOOPT, 1, note);
            return r;
        }
        if (r == VK_SUCCESS) {
            if (!slow) {
                VKB_WARN("  built this time, in %.1f s: built with %.0f s from now on", mono_s() - t0, lim);
                snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, %.1f s of %.0f s", st, mono_s() - t0, lim);
                add_stuck(key, nh, FB_SLOW, step, note);
            }
            return r;
        }
        if (slow && timed && step < RETRY_MAX) {
            snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, timed out with %.0f s", st, lim);
            add_stuck(key, nh, FB_FAIL, step, note); /* the next run tries the next limit */
        }
        VKB_ERR("  %s with %.0f s: the call fails", timed ? "timed out" : "failed", lim);
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return r;
    }
    if (known && !slow) {
        vkb_compile_gate_drop(); /* a listed suspect: its fallback or stand-in without a compile-gate slot */
        if (cx == 1) crash_given(key, nh, known - 1, h, stg, "vkCreateComputePipelines");
        VKB_ONCE(VKB_LOG_WARN, "a compute pipeline the driver never finished compiling was asked for again: its fallback at once (logged once)");
        r = known - 1 == FB_RELAXED && n == 1 ? compute_relaxed(g, device, cache, infos, a, out, h, stg, nh) : VK_ERROR_INITIALIZATION_FAILED;
        if (r != VK_SUCCESS) tls_guard_fail = 1;
        if (r != VK_SUCCESS)
            for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return r;
    }
    int crashes0 = __atomic_load_n(&g->crashes, __ATOMIC_RELAXED);
    r = armed_compute(g, device, cache, n, infos, a, out, h, stg, nh, &timed, key);
    if (!timed && r != VK_SUCCESS && n == 1 && __atomic_load_n(&g->crashes, __ATOMIC_RELAXED) > crashes0) {
        char st[400], note[560];
        stages_text(h, stg, nh, st, sizeof(st));
        snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, contained driver crash; a later run asks again without optimisation", st);
        add_stuck_x(key, nh, FB_FAIL, 1, 2, note);
        crash_layout_set(key, nh, (uint64_t)(uintptr_t)infos[0].layout);
    }
    if (!timed) return r;
    if (tls_mcut_kb > 0) { /* cut for its memory: no fallback compile of the same code (it would grow again) */
        char st[400], note[560];
        stages_text(h, stg, nh, st, sizeof(st));
        snprintf(note, sizeof(note), "vkCreateComputePipelines, stages %s, cut at +%ld MB in %.1f s (a shader pre-caching compile's memory)", st,
                 tls_mcut_kb / 1024, tls_mcut_el);
        tls_mcut_kb = 0;
        add_stuck_x(key, nh, FB_FAIL, 1, 1, note);
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    int ug_applied = 0, ug_timed = 0;
    if (n == 1 && compute_unguarded(g, device, cache, infos, a, out, h, stg, nh, &ug_applied, &ug_timed) == VK_SUCCESS) {
        VKB_ERR("  the compute pipeline was built with its fallback: %s", fb_names[FB_UNGUARD]);
        remember("vkCreateComputePipelines", h, key, stg, nh, FB_UNGUARD);
        return VK_SUCCESS;
    }
    int icb_applied = 0;
    if (n == 1 && compute_icb(g, device, cache, infos, a, out, h, key, stg, nh, &icb_applied, NULL) == VK_SUCCESS) {
        VKB_ERR("  the compute pipeline was built with its fallback: %s", fb_names[FB_ICB]);
        remember("vkCreateComputePipelines", h, key, stg, nh, FB_ICB);
        return VK_SUCCESS;
    }
    if (n == 1 && compute_relaxed(g, device, cache, infos, a, out, h, stg, nh) == VK_SUCCESS) {
        VKB_ERR("  the compute pipeline was built with its fallback: %s", fb_names[FB_RELAXED]);
        remember("vkCreateComputePipelines", h, key, stg, nh, FB_RELAXED);
        return VK_SUCCESS;
    }
    VKB_ERR("  no fallback built the compute pipeline: the call fails");
    remember("vkCreateComputePipelines", h, key, stg, nh, FB_FAIL);
    if (icb_applied) icb_mark(key, nh, "vkCreateComputePipelines: its select-chain copy timed out or failed too (not asked that way again)");
    for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
    return VK_ERROR_INITIALIZATION_FAILED;
}

/* A listed module the driver built when asked again: off the list */
static void module_built(uint64_t mh)
{
    char note[480];
    VKB_WARN("  the driver built it this time");
    snprintf(note, sizeof(note), "vkCreateShaderModule, stages 0x0=h-%016llx, built when asked again", (unsigned long long)mh);
    add_stuck(&mh, 1, FB_SLOW, 1, note);
}

static VkResult module_guarded(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out)
{
    vkb_guard *g = find(device);
    if (!g) return VK_ERROR_INITIALIZATION_FAILED;
    /* a poisoned device still makes modules (t114): the compile is the risk, and its pipelines are refused */
    uint64_t mh = ci && ci->pCode ? spirv_hash(ci->pCode, ci->codeSize) : 0;
    double base = g->limit > 0 ? g->limit : g->limit < 0 ? 0 : timeout_s, lim = g->limit;
    int asked = 0;
    if (mh && is_stuck(&mh, 1)) {
        /* as a failed compute pipeline: tried again in later runs, written down first, each time with twice the limit */
        int tries = base > 0 ? stuck_tries_take(&mh, 1, FB_FAIL) : 0;
        if (!tries) {
            VKB_ONCE(VKB_LOG_WARN, "a shader module the driver never finished compiling was asked for again: refused (logged once)");
            if (out) *out = VK_NULL_HANDLE;
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        char note[480];
        asked = tries + 1;
        lim = base * (double)(1 << tries);
        VKB_WARN("a shader module the driver never finished compiling: the driver is asked again with %.0f s (try %d of %d)", lim, asked, RETRY_MAX);
        snprintf(note, sizeof(note), "vkCreateShaderModule, stages 0x0=h-%016llx, try %d with %.0f s", (unsigned long long)mh, asked, lim);
        add_stuck(&mh, 1, FB_FAIL, asked, note);
    }
    if (!armable()) {
        VkResult r = g->module(device, ci, a, out);
        if (r == VK_SUCCESS && out) mod_remember(*out, ci, g->t->id);
        if (r == VK_SUCCESS && asked) module_built(mh);
        return r;
    }
    guard_arm arm;
    arm.prev = tls_arm;
    arm.base = 0;
    arm.timed_out = 0;
    watch_slot *volatile w = NULL;
    if (sigsetjmp(arm.jb, 1)) {
        watch_end(w);
        if (arm.timed_out) {
            uint64_t h = mh;
            uint32_t stg = 0;
            timed_out(g, "vkCreateShaderModule", &h, &h, &stg, 1, 0, 0);
            if (!asked) remember("vkCreateShaderModule", &h, &h, &stg, 1, FB_FAIL); /* a try is on the list already, with its number */
            else __atomic_store_n(&retry_cut, 1, __ATOMIC_RELAXED);
            if (out) *out = VK_NULL_HANDLE;
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        contained(g, "vkCreateShaderModule", &arm, 0);
        if (out) *out = VK_NULL_HANDLE;
        VKB_ERR("  module of %zu bytes", ci->codeSize);
        /* A module the driver died on is saved by nobody else (dumps happen after success). */
        if (vkb_emu_dumping()) {
            static int seq;
            char path[600];
            snprintf(path, sizeof(path), "%s/dump-spirv/crash-%d.spv", vkb_pcache_dir(), __atomic_fetch_add(&seq, 1, __ATOMIC_RELAXED));
            FILE *f = fopen(path, "wb");
            if (f) {
                fwrite(ci->pCode, 1, ci->codeSize, f);
                fclose(f);
                VKB_ERR("  saved as %s", path);
            }
        }
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    tls_arm = &arm;
    w = watch_begin(&arm, NULL, "vkCreateShaderModule", g->t->id, lim, NULL, NULL, 0, NULL, 0, NULL, 0);
    VkResult r = g->module(device, ci, a, out);
    tls_arm = arm.prev;
    watch_end(w);
    if (r == VK_SUCCESS && out) mod_remember(*out, ci, g->t->id);
    if (r == VK_SUCCESS && asked) module_built(mh);
    return r;
}

/* Every pipeline creation timed for the session report (server_report.c); the slow ones with their
 * stages' hashes. */
static void account(VkDevice device, int compute, uint32_t n, const void *infos, double t0, VkResult r)
{
    double ms = (mono_s() - t0) * 1000.0;
    vkb_guard *g = find(device);
    char st[400];
    st[0] = 0;
    if ((ms >= 2000.0 || r != VK_SUCCESS) && n) { /* slow, or failed: its stages name it */
        uint64_t h[STAGES_MAX], key[STAGES_MAX];
        uint32_t stg[STAGES_MAX], nh;
        if (compute) {
            const VkComputePipelineCreateInfo *ci = infos;
            h[0] = stage_hash(&ci->stage, &key[0]);
            stg[0] = ci->stage.stage;
            nh = 1;
        } else {
            nh = gfx_hashes(infos, n, h, stg, key);
        }
        stages_text(h, stg, nh, st, sizeof(st));
    }
    vkb_report_compile(g ? g->t : NULL, compute, n, ms, r, st);
    if (g && g->t->proc) vkb_probe_client_work();
    if (g && !vkb_bg_compile && vkb_hitch_on(g->t->proc)) { /* a recipe replay's compile is not the game's hitch */
        uint64_t a = (uint64_t)(t0 * 1e9);
        vkb_hitch_compile(g->t->proc, compute ? "compute pipelines" : "graphics pipelines", n, a, a + (uint64_t)(ms * 1e6), r);
    }
    if (compute && r < 0 && g) vkb_spvfix_compute_failed(g->t, n, infos, r); /* once per device */
}

/*
 * Pipeline cache hits. Steam's shader pre-caching (fossilize_replay, keyed steam<id>.dl/.run) fills
 * files the game takes in at its start (server_pcache.c); whether that saves the game any compiling
 * shows only in what the driver says about each pipeline: VkPipelineCreationFeedback's
 * APPLICATION_PIPELINE_CACHE_HIT (core in Vulkan 1.3). Each pipeline gets a feedback structure
 * (its own, if the app chained one, is read instead) and the device counts what was found in the
 * cache; the count goes to the session report and the log when the device goes. Devices below 1.3
 * (fossilize_replay replaying a 1.1 archive among them) are not asked.
 * Off by default: it puts a structure on every pipeline the game makes, and no Mali driver has been
 * run with that yet (a feedback bug in the driver would hit every game, for a number only the
 * report reads). VKBRIDGE_CACHE_FEEDBACK=1 turns it on, VKBRIDGE_NO_CACHE_FEEDBACK=1 off whatever
 * else says; both are preset keys, so a game's preset file can do either. The first Mali run (G720 r44p1,
 * 12-05) did hit such a bug: see fb_wrap's per-stage array.
 */
#define FB_BATCH 64

static int cache_feedback(vkb_srv_table *t)
{
    const char *off = vkb_srv_env("VKBRIDGE_NO_CACHE_FEEDBACK");
    if (off && *off && strcmp(off, "0")) return 0;
    const char *on = vkb_srv_env("VKBRIDGE_CACHE_FEEDBACK");
    if (!on || !*on || !strcmp(on, "0")) return 0;
    uint32_t real = t->pd ? t->pd->info.real_api_version : 0;
    return t->api_version >= VK_API_VERSION_1_3 && real >= VK_API_VERSION_1_3;
}

static VkPipelineCreationFeedbackCreateInfo *chained_feedback(const void *pnext)
{
    for (const VkBaseInStructure *b = pnext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) return (VkPipelineCreationFeedbackCreateInfo *)b;
    return NULL;
}

typedef struct fb_batch {
    VkPipelineCreationFeedbackCreateInfo info[FB_BATCH];
    VkPipelineCreationFeedback fb[FB_BATCH];
    const VkPipelineCreationFeedback *seen[FB_BATCH]; /* where each pipeline's feedback lands */
    uint32_t n;
} fb_batch;

/* Copies of the create infos with a feedback structure in front of each chain that has none; NULL:
 * not asked (the originals go to the driver). compute: the infos are VkComputePipelineCreateInfo, else graphics.
 * Each structure gets a real per-stage array (pipelineStageCreationFeedbackCount = 1 for compute, the pipeline's
 * stageCount for graphics), held after the copies in the same block: the Mali-G720 r44p1 driver (X820, No Man's Sky,
 * 12-05) writes the per-stage feedback through pPipelineStageCreationFeedbacks without reading the count, and a
 * count of 0 with a NULL array (legal) was a SIGSEGV at address 0 in vkCreateComputePipelines on the first pipeline
 * (host/fbstages_test.sh, VKBRIDGE_TEST_CRASH_PIPELINE=fbstage). A graphics pipeline with more stages than
 * FB_STAGES gets no structure (nothing is counted for it) rather than an array too short for such a driver. */
#define FB_STAGES 8
static void *fb_wrap(vkb_guard *g, fb_batch *b, uint32_t n, const void *infos, size_t isize, int compute)
{
    b->n = 0;
    if (!g || !g->feedback || !infos || !n || n > FB_BATCH) return NULL;
    size_t head = (size_t)n * isize;
    head = (head + 15) & ~(size_t)15;
    uint8_t *copy = malloc(head + (size_t)n * FB_STAGES * sizeof(VkPipelineCreationFeedback));
    if (!copy) return NULL;
    memcpy(copy, infos, (size_t)n * isize);
    VkPipelineCreationFeedback *stages = (VkPipelineCreationFeedback *)(copy + head);
    for (uint32_t i = 0; i < n; i++) {
        VkBaseOutStructure *ci = (VkBaseOutStructure *)(copy + (size_t)i * isize);
        VkPipelineCreationFeedbackCreateInfo *own = chained_feedback(ci->pNext);
        if (own) {
            /* the app's own (read, not counted when it has nowhere to write: a second structure
             * of the same type would be invalid) */
            b->seen[i] = own->pPipelineCreationFeedback;
            continue;
        }
        uint32_t nst = compute ? 1 : ((const VkGraphicsPipelineCreateInfo *)ci)->stageCount;
        if (nst > FB_STAGES) {
            b->seen[i] = NULL;
            continue;
        }
        VkPipelineCreationFeedback *st = stages + (size_t)i * FB_STAGES;
        memset(st, 0, FB_STAGES * sizeof(*st));
        b->fb[i] = (VkPipelineCreationFeedback){0, 0};
        b->info[i] = (VkPipelineCreationFeedbackCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, ci->pNext, &b->fb[i], nst, st};
        ci->pNext = (VkBaseOutStructure *)&b->info[i];
        b->seen[i] = &b->fb[i];
    }
    b->n = n;
    return copy;
}

/* Where the driver's time goes (VKBRIDGE_CACHE_FEEDBACK): pipelines found in the cache vs built, from each feedback's duration
 * (No Man's Sky on the Mali-G720 r44p1: ~10 ms per create with a warm cache of its own - slow hits or misses?). Log only. */
static void fb_time_line(vkb_guard *g, const char *when)
{
    uint64_t built = __atomic_load_n(&g->built, __ATOMIC_RELAXED), hits = __atomic_load_n(&g->hits, __ATOMIC_RELAXED);
    uint64_t hn = __atomic_load_n(&g->hit_ns, __ATOMIC_RELAXED), mn = __atomic_load_n(&g->miss_ns, __ATOMIC_RELAXED);
    uint64_t miss = built - hits;
    VKB_INFO("device %u: creation feedback %s: %llu found in the cache, driver %.1f ms in all, %.2f ms each, longest %.1f ms; "
             "%llu not found (compiled), driver %.1f ms in all, %.2f ms each, longest %.1f ms", g->t->id, when, (unsigned long long)hits, hn / 1e6,
             hits ? hn / 1e6 / hits : 0.0, __atomic_load_n(&g->hit_max_ns, __ATOMIC_RELAXED) / 1e6, (unsigned long long)miss, mn / 1e6,
             miss ? mn / 1e6 / miss : 0.0, __atomic_load_n(&g->miss_max_ns, __ATOMIC_RELAXED) / 1e6);
}

static void fb_count(vkb_guard *g, const fb_batch *b, const VkPipeline *out, VkResult r)
{
    if (!g || !b->n || (r != VK_SUCCESS && r != VK_PIPELINE_COMPILE_REQUIRED)) return;
    uint64_t built = 0, hits = 0;
    for (uint32_t i = 0; i < b->n; i++) {
        if ((out && out[i] == VK_NULL_HANDLE) || !b->seen[i]) continue;
        VkPipelineCreationFeedbackFlags f = b->seen[i]->flags;
        if (!(f & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)) continue;
        built++;
        int hit = !!(f & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
        hits += hit;
        uint64_t d = b->seen[i]->duration;
        __atomic_add_fetch(hit ? &g->hit_ns : &g->miss_ns, d, __ATOMIC_RELAXED);
        uint64_t *mx = hit ? &g->hit_max_ns : &g->miss_max_ns, old = __atomic_load_n(mx, __ATOMIC_RELAXED);
        while (d > old && !__atomic_compare_exchange_n(mx, &old, d, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
    uint64_t was = __atomic_fetch_add(&g->built, built, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->hits, hits, __ATOMIC_RELAXED);
    /* every 256 built: a game killed at its end never prints the device's end line */
    if (built && (was >> 8) != ((was + built) >> 8)) fb_time_line(g, "so far");
    if (built) vkb_report_cache_hits(g->t, built, hits);
}

/* Timed for the hitch line only when the process has it on (VKBRIDGE_HITCH_MS, server_hitch.c):
 * a module is cheap to make in most drivers, the server's SPIR-V rewrites are not always. */
static VkResult VKAPI_CALL gd_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                VkShaderModule *out)
{
    vkb_guard *g = find(device);
    vkb_srv_proc *p = g ? g->t->proc : NULL;
    if (p) vkb_probe_client_work();
    if (vkb_bg_compile || !vkb_hitch_on(p)) return module_guarded(device, ci, a, out); /* (a recipe replay's: not the game's hitch) */
    uint64_t t0 = vkb_hitch_now();
    VkResult r = module_guarded(device, ci, a, out);
    vkb_hitch_compile(p, "shader module", 1, t0, vkb_hitch_now(), r);
    return r;
}

/* the driver's vkDestroyShaderModule by table id, kept past the guard's own end (a layer above may still hold the wrapper) */
static PFN_vkDestroyShaderModule mn_destroy_mod[MAX_TABLES];
static VkDevice mn_destroy_dev[MAX_TABLES];

static uint32_t hook_id(VkDevice device)
{
    vkb_srv_table *t = vkb_srv_current_table();
    uint32_t id = t && t->device == device && t->id < MAX_TABLES ? t->id : MAX_TABLES;
    for (uint32_t i = 0; id == MAX_TABLES && i < MAX_TABLES; i++)
        if (mn_destroy_dev[i] == device && mn_destroy_mod[i]) id = i;
    return id;
}

static void VKAPI_CALL gd_DestroyShaderModule(VkDevice device, VkShaderModule m, const VkAllocationCallbacks *a)
{
    uint32_t id = hook_id(device);
    PFN_vkDestroyShaderModule next = id < MAX_TABLES ? mn_destroy_mod[id] : NULL;
    if (!__atomic_load_n(&code_keep, __ATOMIC_RELAXED)) mod_forget(m);
    if (cj_defer_destroy(CJH_MODULE, device, CJ_H(m), (void (*)(void))next, a)) return; /* named by a compile still in the driver */
    if (next) next(device, m, a);
}

/* The objects a pipeline compile names besides its modules: a destroy waits while a compile runner's call that names it runs
 * past its caller (cj_defer_destroy); the driver's own by table id, as for modules */
static PFN_vkDestroyPipelineLayout mn_destroy_layout[MAX_TABLES];
static PFN_vkDestroyRenderPass mn_destroy_rp[MAX_TABLES];
static PFN_vkDestroyPipelineCache mn_destroy_cache[MAX_TABLES];

static void rf_forget(VkDevice device);
static void VKAPI_CALL gd_DestroyPipelineLayout(VkDevice device, VkPipelineLayout l, const VkAllocationCallbacks *a)
{
    rf_forget(device);
    uint32_t id = hook_id(device);
    PFN_vkDestroyPipelineLayout next = id < MAX_TABLES ? mn_destroy_layout[id] : NULL;
    if (cj_defer_destroy(CJH_LAYOUT, device, CJ_H(l), (void (*)(void))next, a)) return;
    if (next) next(device, l, a);
}

static void VKAPI_CALL gd_DestroyRenderPass(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks *a)
{
    rf_forget(device);
    uint32_t id = hook_id(device);
    PFN_vkDestroyRenderPass next = id < MAX_TABLES ? mn_destroy_rp[id] : NULL;
    if (cj_defer_destroy(CJH_RENDERPASS, device, CJ_H(rp), (void (*)(void))next, a)) return;
    if (next) next(device, rp, a);
}

static void VKAPI_CALL gd_DestroyPipelineCache(VkDevice device, VkPipelineCache c, const VkAllocationCallbacks *a)
{
    uint32_t id = hook_id(device);
    PFN_vkDestroyPipelineCache next = id < MAX_TABLES ? mn_destroy_cache[id] : NULL;
    if (cj_defer_destroy(CJH_CACHE, device, CJ_H(c), (void (*)(void))next, a)) return;
    if (next) next(device, c, a);
}

/* VKBRIDGE_TEST_PIPELINE_FAIL=<VkResult> (host tests): every pipeline create answers that result without
 * reaching the driver, so the failure lines and the report's per-result counts can be checked. */
static int test_pipeline_fail(void)
{
    static int v = 1;
    if (v == 1) {
        const char *e = vkb_srv_env("VKBRIDGE_TEST_PIPELINE_FAIL");
        v = e && *e ? atoi(e) : 0;
    }
    return v < 0 ? v : 0;
}

/* VKBRIDGE_TEST_COMPILE_MS=<ms> (host tests: bgcompile_test): every pipeline create sleeps this long right after it took its compile-gate
 * slot, a slow compiler held INSIDE the gate (VKBRIDGE_ASYNC_COMPILE_IMITATE_MS sleeps in the async layer, above the gate). Read once. */
static void test_compile_hold(void)
{
    static int ms = -1;
    if (__atomic_load_n(&ms, __ATOMIC_RELAXED) < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_TEST_COMPILE_MS");
        int v = e && *e ? atoi(e) : 0;
        if (v < 0 || v > 10000) v = 0;
        __atomic_store_n(&ms, v, __ATOMIC_RELAXED);
        if (v) VKB_INFO("test: every pipeline compile held %d ms in the compile gate (VKBRIDGE_TEST_COMPILE_MS)", v);
    }
    int v = __atomic_load_n(&ms, __ATOMIC_RELAXED);
    if (v > 0) usleep((useconds_t)v * 1000);
}

/*
 * Refused creates asked for again (No Man's Sky on the Pixel 10 Pro XL's PowerVR): Imagination's driver answers
 * VK_ERROR_UNKNOWN for some of the game's graphics pipelines, and the game asks for each again at once, 2-10 times within a second
 * (45 'asked for again' lines: 2 times in 0 s, 4 in 0-1 s, 8 in 1 s; the answer never changed). Each refusal costs ~90 ms of
 * the game's thread and the driver keeps ~2 MB of the server's heap for good (236 refusals: heap 55 MB before the game, 936 MB
 * at its end, 548 MB after every client had gone; our own layers keep ~0.3 KB per refusal: host/failleak_test.sh). On a phone
 * with no memory left that is ~0.5 GB more for the system to swap.
 *   - An exact repeat of a create the driver refused within RF_KEEP_S (5 s) gets the same VK_ERROR_UNKNOWN without the driver:
 *     the same create info in every field this layer reads (flags, every stage's code, entry point and specialization, every
 *     state structure and the structures chained to it that are listed in rf_key; any other chained structure: not kept),
 *     the same layout, render pass, subpass, base pipeline and pipeline cache. Past RF_KEEP_S the driver is asked again, so a
 *     refusal that would not repeat (memory) is never kept longer than the game's own retry burst. One create info per call
 *     (a batch goes as before). A destroyed layout or render pass clears the device's kept refusals (a handle made again).
 *   - The refused stages' SPIR-V goes to the session folder's failed-spv/ (refused-h-<hash>.spv, RF_SAVE_MAX per server), so a
 *     Send-logs upload carries what the driver would not build: the next step is building them (no refusal at all).
 * Counts at the device's end: "refused pipeline creates: N by the driver, M exact repeats answered without it ...".
 * VKBRIDGE_REFUSAL_REPEAT=0: every repeat goes to the driver again (the old way).
 */
#define RF_KEEP_S 5.0
#define RF_SAVE_MAX 48
static pthread_mutex_t rf_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned rf_saved_files;

static int rf_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_REFUSAL_REPEAT");
        v = !(e && *e == '0');
    }
    return v;
}

/* VKBRIDGE_GS_PASS=1 (a lead: reaches no game we have, 0 of 39 geometry modules; default off): a plain pass-through geometry stage (spirv_gspass.c) is left out of the pipeline. Mali has no geometry
 * hardware (the driver emulates the stage), and the vertex shader's outputs reach the fragment shader as they are. Decided
 * here, before the guard hashes the stages, so everything below (stuck lists, pipeline caches, lazy pipelines) sees the
 * pipeline that is really built. Kept: tessellation, a dynamic topology, a topology the geometry shader's output does not
 * equal (triangle strips and fans: the provoking vertex of every other triangle differs), a pipeline-statistics pool that counts
 * geometry shader work (vkCreateQueryPool, server_children.c) made before. A log line per dropped module pair (the first 32),
 * a count at the device's end is in vkb_gspass_counts. */
#ifndef GSPASS_DEFAULT
#define GSPASS_DEFAULT 0
#endif
static int gspass_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_GS_PASS");
        v = e && *e ? *e == '1' : GSPASS_DEFAULT;
        if (v) VKB_INFO("gspass: pass-through geometry stages are dropped (VKBRIDGE_GS_PASS=1; a lead, off by default)");
    }
    return v;
}

static uint64_t kv(uint64_t h, uint64_t v) { return mix(h, &v, sizeof(v)); }

/* The exact key of one graphics create info (0: a part this layer does not read, so it is not kept). */
static uint64_t rf_key(const VkGraphicsPipelineCreateInfo *ci, VkPipelineCache cache)
{
    uint64_t h = kv(0xcbf29ce484222325ull, 0x7266676678ull);
    h = kv(h, ci->flags);
    h = kv(h, ci->stageCount);
    if (!ci->stageCount || ci->stageCount > STAGES_MAX || !ci->pStages) return 0;
    for (uint32_t i = 0; i < ci->stageCount; i++) {
        const VkPipelineShaderStageCreateInfo *st = &ci->pStages[i];
        for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO)
                h = kv(h, ((const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *)b)->requiredSubgroupSize);
            else if (b->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) return 0;
        uint64_t v, c = stage_hash(st, &v);
        if (!c) return 0;
        h = kv(kv(kv(kv(h, st->flags), st->stage), c), v);
        const VkSpecializationInfo *si = st->pSpecializationInfo;
        h = kv(h, si ? (uint64_t)si->mapEntryCount << 32 | si->dataSize : ~0ull);
    }
    const VkPipelineVertexInputStateCreateInfo *vi = ci->pVertexInputState;
    if (vi) {
        for (const VkBaseInStructure *b = vi->pNext; b; b = b->pNext) {
            if (b->sType != VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR) return 0;
            const VkPipelineVertexInputDivisorStateCreateInfoKHR *d = (const void *)b;
            h = kv(h, d->vertexBindingDivisorCount);
            if (d->pVertexBindingDivisors) h = mix(h, d->pVertexBindingDivisors, d->vertexBindingDivisorCount * sizeof(*d->pVertexBindingDivisors));
        }
        h = kv(kv(h, vi->flags), vi->vertexBindingDescriptionCount);
        if (vi->pVertexBindingDescriptions)
            h = mix(h, vi->pVertexBindingDescriptions, vi->vertexBindingDescriptionCount * sizeof(*vi->pVertexBindingDescriptions));
        h = kv(h, vi->vertexAttributeDescriptionCount);
        if (vi->pVertexAttributeDescriptions)
            h = mix(h, vi->pVertexAttributeDescriptions, vi->vertexAttributeDescriptionCount * sizeof(*vi->pVertexAttributeDescriptions));
    } else h = kv(h, 1);
    const VkPipelineInputAssemblyStateCreateInfo *ia = ci->pInputAssemblyState;
    if (ia && ia->pNext) return 0;
    h = ia ? kv(kv(kv(h, ia->flags), ia->topology), ia->primitiveRestartEnable) : kv(h, 2);
    const VkPipelineTessellationStateCreateInfo *ts = ci->pTessellationState;
    if (ts && ts->pNext) return 0;
    h = ts ? kv(kv(h, ts->flags), ts->patchControlPoints) : kv(h, 3);
    const VkPipelineViewportStateCreateInfo *vp = ci->pViewportState;
    if (vp && vp->pNext) return 0;
    if (vp) {
        h = kv(kv(kv(h, vp->flags), vp->viewportCount), vp->scissorCount);
        if (vp->pViewports) h = mix(h, vp->pViewports, vp->viewportCount * sizeof(*vp->pViewports));
        if (vp->pScissors) h = mix(h, vp->pScissors, vp->scissorCount * sizeof(*vp->pScissors));
    } else h = kv(h, 4);
    const VkPipelineRasterizationStateCreateInfo *rs = ci->pRasterizationState;
    if (rs) {
        for (const VkBaseInStructure *b = rs->pNext; b; b = b->pNext) {
            if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT) {
                const VkPipelineRasterizationDepthClipStateCreateInfoEXT *d = (const void *)b;
                h = kv(kv(h, d->flags), d->depthClipEnable);
            } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT) {
                h = kv(h, ((const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT *)b)->provokingVertexMode);
            } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR) {
                const VkPipelineRasterizationLineStateCreateInfoKHR *l = (const void *)b;
                h = kv(kv(kv(kv(h, l->lineRasterizationMode), l->stippledLineEnable), l->lineStippleFactor), l->lineStipplePattern);
            } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT) {
                const VkPipelineRasterizationStateStreamCreateInfoEXT *r = (const void *)b;
                h = kv(kv(h, r->flags), r->rasterizationStream);
            } else return 0;
            h = kv(h, b->sType);
        }
        float f[5] = {rs->depthBiasConstantFactor, rs->depthBiasClamp, rs->depthBiasSlopeFactor, rs->lineWidth, 0};
        h = kv(kv(kv(kv(kv(h, rs->flags), rs->depthClampEnable), rs->rasterizerDiscardEnable), rs->polygonMode), rs->cullMode);
        h = kv(kv(h, rs->frontFace), rs->depthBiasEnable);
        h = mix(h, f, sizeof(f));
    } else h = kv(h, 5);
    const VkPipelineMultisampleStateCreateInfo *ms = ci->pMultisampleState;
    if (ms && ms->pNext) return 0;
    if (ms) {
        h = kv(kv(kv(kv(h, ms->flags), ms->rasterizationSamples), ms->sampleShadingEnable), ms->alphaToCoverageEnable);
        h = kv(h, ms->alphaToOneEnable);
        h = mix(h, &ms->minSampleShading, sizeof(ms->minSampleShading));
        if (ms->pSampleMask) h = mix(h, ms->pSampleMask, ((ms->rasterizationSamples + 31) / 32) * sizeof(*ms->pSampleMask));
        else h = kv(h, 6);
    } else h = kv(h, 7);
    const VkPipelineDepthStencilStateCreateInfo *ds = ci->pDepthStencilState;
    if (ds && ds->pNext) return 0;
    if (ds) {
        h = kv(kv(kv(kv(h, ds->flags), ds->depthTestEnable), ds->depthWriteEnable), ds->depthCompareOp);
        h = kv(kv(h, ds->depthBoundsTestEnable), ds->stencilTestEnable);
        h = mix(h, &ds->front, sizeof(ds->front));
        h = mix(h, &ds->back, sizeof(ds->back));
        h = mix(h, &ds->minDepthBounds, sizeof(ds->minDepthBounds));
        h = mix(h, &ds->maxDepthBounds, sizeof(ds->maxDepthBounds));
    } else h = kv(h, 8);
    const VkPipelineColorBlendStateCreateInfo *cb = ci->pColorBlendState;
    if (cb) {
        for (const VkBaseInStructure *b = cb->pNext; b; b = b->pNext) {
            if (b->sType != VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT) return 0;
            const VkPipelineColorWriteCreateInfoEXT *w = (const void *)b;
            h = kv(h, w->attachmentCount);
            if (w->pColorWriteEnables) h = mix(h, w->pColorWriteEnables, w->attachmentCount * sizeof(*w->pColorWriteEnables));
        }
        h = kv(kv(kv(kv(h, cb->flags), cb->logicOpEnable), cb->logicOp), cb->attachmentCount);
        if (cb->pAttachments) h = mix(h, cb->pAttachments, cb->attachmentCount * sizeof(*cb->pAttachments));
        h = mix(h, cb->blendConstants, sizeof(cb->blendConstants));
    } else h = kv(h, 9);
    const VkPipelineDynamicStateCreateInfo *dy = ci->pDynamicState;
    if (dy && dy->pNext) return 0;
    if (dy) {
        h = kv(kv(h, dy->flags), dy->dynamicStateCount);
        if (dy->pDynamicStates) h = mix(h, dy->pDynamicStates, dy->dynamicStateCount * sizeof(*dy->pDynamicStates));
    } else h = kv(h, 10);
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
            const VkPipelineRenderingCreateInfo *r = (const void *)b;
            h = kv(kv(h, r->viewMask), r->colorAttachmentCount);
            if (r->pColorAttachmentFormats) h = mix(h, r->pColorAttachmentFormats, r->colorAttachmentCount * sizeof(VkFormat));
            h = kv(kv(h, r->depthAttachmentFormat), r->stencilAttachmentFormat);
        } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR) {
            h = kv(h, ((const VkPipelineCreateFlags2CreateInfoKHR *)b)->flags);
        } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT) {
            const VkPipelineRobustnessCreateInfoEXT *r = (const void *)b;
            h = kv(kv(kv(kv(h, r->storageBuffers), r->uniformBuffers), r->vertexInputs), r->images);
        } else if (b->sType != VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) {
            return 0; /* libraries and everything else: not kept */
        }
        h = kv(h, b->sType);
    }
    h = kv(kv(kv(h, (uint64_t)(uintptr_t)ci->layout), (uint64_t)(uintptr_t)ci->renderPass), ci->subpass);
    h = kv(kv(kv(h, (uint64_t)(uintptr_t)ci->basePipelineHandle), (uint64_t)(int64_t)ci->basePipelineIndex), (uint64_t)(uintptr_t)cache);
    return h ? h : 1;
}

/* 1: the driver refused this exact create within RF_KEEP_S (the caller answers VK_ERROR_UNKNOWN without it) */
static int rf_again(vkb_guard *g, uint64_t key, double now)
{
    int hit = 0;
    pthread_mutex_lock(&rf_lock);
    for (unsigned i = 0; i < sizeof(g->rf) / sizeof(g->rf[0]) && !hit; i++)
        if (g->rf[i].key == key && now - g->rf[i].t <= RF_KEEP_S) hit = 1;
    if (hit) g->rf_again++;
    uint64_t n = g->rf_again;
    pthread_mutex_unlock(&rf_lock);
    if (hit && n == 1)
        VKB_INFO("device %u: a graphics pipeline the driver refused (VK_ERROR_UNKNOWN) %.0f s ago at most was asked for again, the same "
                 "create: answered the same without the driver (each refusal costs the driver's compile and keeps its memory; "
                 "VKBRIDGE_REFUSAL_REPEAT=0: asked again)", g->t->id, RF_KEEP_S);
    return hit;
}

/* The refused stages' SPIR-V into the session folder's failed-spv/ (once per code, RF_SAVE_MAX per server) */
static void rf_save(vkb_guard *g, const VkGraphicsPipelineCreateInfo *ci)
{
    char sdir[620];
    if (__atomic_load_n(&rf_saved_files, __ATOMIC_RELAXED) >= RF_SAVE_MAX || !vkb_report_dir(sdir, sizeof(sdir)) || !*sdir) return;
    for (uint32_t i = 0; i < ci->stageCount && i < STAGES_MAX; i++) {
        const VkPipelineShaderStageCreateInfo *st = &ci->pStages[i];
        uint64_t v, h = stage_hash(st, &v);
        if (!h) continue;
        char path[800];
        snprintf(path, sizeof(path), "%s/failed-spv/refused-h-%016llx.spv", sdir, (unsigned long long)h);
        if (access(path, F_OK) == 0) continue;
        if (__atomic_add_fetch(&rf_saved_files, 1, __ATOMIC_RELAXED) > RF_SAVE_MAX) return;
        size_t size = 0;
        uint32_t *code = NULL;
        for (const VkBaseInStructure *b = st->pNext; b && !code; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                const VkShaderModuleCreateInfo *m = (const void *)b;
                if (m->pCode && (code = malloc(m->codeSize))) memcpy(code, m->pCode, size = m->codeSize);
            }
        if (!code && st->module) code = code_get_module(st->module, h, &size);
        if (!code) continue;
        char d[640];
        snprintf(d, sizeof(d), "%s/failed-spv", sdir);
        mkdir(d, 0700);
        FILE *f = fopen(path, "wb");
        int ok = f && fwrite(code, 1, size, f) == size;
        if (f && fclose(f) != 0) ok = 0;
        if (f && !ok) unlink(path);
        free(code);
        if (ok) {
            __atomic_add_fetch(&g->rf_saved, 1, __ATOMIC_RELAXED);
            VKB_INFO("device %u: a refused graphics pipeline's stage 0x%x (h-%016llx, %zu bytes) saved to failed-spv/", g->t->id, st->stage,
                     (unsigned long long)h, size);
        }
    }
}

/* After the driver's answer: a VK_ERROR_UNKNOWN is kept with its key (key 0: counted, not kept) and its stages saved */
static void rf_note(vkb_guard *g, uint64_t key, double now, const VkGraphicsPipelineCreateInfo *ci)
{
    pthread_mutex_lock(&rf_lock);
    g->rf_refused++;
    if (key) {
        unsigned i = g->rf_next++ % (sizeof(g->rf) / sizeof(g->rf[0]));
        g->rf[i].key = key, g->rf[i].t = now;
    } else {
        g->rf_unkeyed++;
    }
    pthread_mutex_unlock(&rf_lock);
    rf_save(g, ci);
}

/* A layout or render pass destroyed: its handle may come back for another one; the device's kept refusals go */
static void rf_forget(VkDevice device)
{
    vkb_guard *g = find(device);
    if (!g) return;
    pthread_mutex_lock(&rf_lock);
    memset(g->rf, 0, sizeof(g->rf));
    pthread_mutex_unlock(&rf_lock);
}
typedef struct gspass_memo {
    uint64_t gs, vs;
    int8_t kind; /* 0: kept; else VKB_GSPASS_* */
    int8_t used;
} gspass_memo;
#define GSPASS_MEMO 512
static gspass_memo gspass_tab[GSPASS_MEMO];
static pthread_mutex_t gspass_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned gspass_dropped, gspass_kept, gspass_said, gspass_said_kept;

/* The pipeline without its geometry stage in *wi / wst when it is a plain pass-through, else 0. */
static int gspass_rewrite(const VkGraphicsPipelineCreateInfo *in, VkGraphicsPipelineCreateInfo *wi, VkPipelineShaderStageCreateInfo *wst)
{
    if (in->stageCount < 2 || in->stageCount > STAGES_MAX || !in->pStages || !in->pInputAssemblyState || tls_own || tls_retrying) return 0;
    if (__atomic_load_n(&vkb_gspass_stats_pool, __ATOMIC_ACQUIRE)) return 0;
    int gs = -1, vs = -1;
    for (uint32_t i = 0; i < in->stageCount; i++) {
        VkShaderStageFlagBits s = in->pStages[i].stage;
        if (s == VK_SHADER_STAGE_GEOMETRY_BIT) gs = (int)i;
        else if (s == VK_SHADER_STAGE_VERTEX_BIT) vs = (int)i;
        else if (s != VK_SHADER_STAGE_FRAGMENT_BIT) return 0; /* tessellation, mesh */
    }
    if (gs < 0 || vs < 0 || in->pStages[gs].pSpecializationInfo || in->pStages[vs].pSpecializationInfo) return 0;
    const VkPipelineDynamicStateCreateInfo *ds = in->pDynamicState;
    for (uint32_t i = 0; ds && i < ds->dynamicStateCount; i++)
        if (ds->pDynamicStates[i] == VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY) return 0;
    VkPrimitiveTopology topo = in->pInputAssemblyState->topology;
    uint64_t v0 = 0, v1 = 0, gh = stage_hash(&in->pStages[gs], &v0), vh = stage_hash(&in->pStages[vs], &v1);
    unsigned slot = (unsigned)((gh * 0x9E3779B97F4A7C15ull ^ vh) >> 40) % GSPASS_MEMO;
    int kind = -1;
    pthread_mutex_lock(&gspass_lock);
    for (unsigned k = 0; k < 4 && kind < 0; k++) {
        gspass_memo *m = &gspass_tab[(slot + k) % GSPASS_MEMO];
        if (m->used && m->gs == gh && m->vs == vh) kind = m->kind;
    }
    pthread_mutex_unlock(&gspass_lock);
    const char *why = NULL;
    if (kind < 0) {
        size_t gsz = 0, vsz = 0;
        int gown = 0, vown = 0, k = 0;
        uint32_t *gc = stage_code(&in->pStages[gs], gh, &gsz, &gown), *vc = stage_code(&in->pStages[vs], vh, &vsz, &vown);
        if (gc && vc && vkb_gs_passthrough(gc, gsz, vc, vsz, &k, &why)) kind = k;
        else kind = 0;
        if (gown) free(gc);
        if (vown) free(vc);
        pthread_mutex_lock(&gspass_lock);
        for (unsigned j = 0; j < 4; j++) {
            gspass_memo *m = &gspass_tab[(slot + j) % GSPASS_MEMO];
            if (!m->used || j == 3) {
                m->gs = gh, m->vs = vh, m->kind = (int8_t)kind, m->used = 1;
                break;
            }
        }
        pthread_mutex_unlock(&gspass_lock);
        if (!kind && gc && vc && __atomic_add_fetch(&gspass_said_kept, 1, __ATOMIC_RELAXED) <= 16)
            VKB_INFO("gspass: kept the geometry stage h-%016llx (vertex h-%016llx): %s", (unsigned long long)gh, (unsigned long long)vh, why ? why : "?");
    }
    int topo_ok = kind == VKB_GSPASS_POINTS ? topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : kind == VKB_GSPASS_LINES  ? topo == VK_PRIMITIVE_TOPOLOGY_LINE_LIST || topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP
                : kind == VKB_GSPASS_TRIANGLES ? topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : 0;
    if (!kind || !topo_ok) {
        __atomic_add_fetch(&gspass_kept, 1, __ATOMIC_RELAXED);
        return 0;
    }
    uint32_t nst = 0;
    for (uint32_t i = 0; i < in->stageCount; i++)
        if ((int)i != gs) wst[nst++] = in->pStages[i];
    *wi = *in;
    wi->stageCount = nst;
    wi->pStages = wst;
    unsigned nd = __atomic_add_fetch(&gspass_dropped, 1, __ATOMIC_RELAXED);
    if (__atomic_add_fetch(&gspass_said, 1, __ATOMIC_RELAXED) <= 32)
        VKB_WARN("gspass: dropped the pass-through geometry stage h-%016llx (%s in, vertex h-%016llx); %u dropped so far", (unsigned long long)gh,
                 kind == VKB_GSPASS_POINTS ? "points" : kind == VKB_GSPASS_LINES ? "lines" : "triangles", (unsigned long long)vh, nd);
    return 1;
}


static VkResult VKAPI_CALL gd_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                     const VkGraphicsPipelineCreateInfo *infos, const VkAllocationCallbacks *a,
                                                     VkPipeline *out)
{
    /* server_compile_gate.c: waits before the driver, not timed; a background connection's (vkb_bg_compile: the DXVK state cache) only in spare slots */
    int gate = vkb_bg_compile ? vkb_compile_gate_enter_bg(n ? infos[0].flags : 0) : vkb_compile_gate_enter(n ? infos[0].flags : 0);
    test_compile_hold();
    double t0 = mono_s();
    vkb_guard *g = find(device);
    /* VKBRIDGE_GS_PASS: pass-through geometry stages left out (gspass_rewrite) */
    VkGraphicsPipelineCreateInfo *gp_infos = NULL;
    VkPipelineShaderStageCreateInfo *gp_st = NULL;
    if (n && infos && gspass_on()) {
        int any = 0;
        for (uint32_t i = 0; i < n && !any; i++)
            for (uint32_t s = 0; s < infos[i].stageCount && !any; s++) any = infos[i].pStages && infos[i].pStages[s].stage == VK_SHADER_STAGE_GEOMETRY_BIT;
        if (any) {
            gp_infos = malloc(n * sizeof(*gp_infos));
            gp_st = malloc((size_t)n * STAGES_MAX * sizeof(*gp_st));
            int changed = 0;
            for (uint32_t i = 0; gp_infos && gp_st && i < n; i++)
                if (gspass_rewrite(&infos[i], &gp_infos[i], &gp_st[(size_t)i * STAGES_MAX])) changed = 1;
                else gp_infos[i] = infos[i];
            if (changed && gp_infos && gp_st) infos = gp_infos;
            else free(gp_infos), free(gp_st), gp_infos = NULL, gp_st = NULL;
        }
    }
    /* (after the gs-pass rewrite: the key is that of the pipeline really built) */
    /* an exact repeat of a create the driver refused a moment ago: the same answer, no driver call (rf_key above) */
    uint64_t rkey = g && n == 1 && rf_on() ? rf_key(&infos[0], cache) : 0;
    if (rkey && rf_again(g, rkey, t0)) {
        vkb_compile_gate_leave(gate);
        out[0] = VK_NULL_HANDLE;
        account(device, 0, n, infos, t0, VK_ERROR_UNKNOWN);
        free(gp_infos);
        free(gp_st);
        return VK_ERROR_UNKNOWN;
    }
    fb_batch b;
    VkGraphicsPipelineCreateInfo *w = fb_wrap(g, &b, n, infos, sizeof(*infos), 0);
    VkResult r;
    if (test_pipeline_fail()) {
        for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
        r = (VkResult)test_pipeline_fail();
    } else {
        int ser = serial_enter(g);
        r = gfx_guarded(device, cache, n, w ? w : infos, a, out);
        serial_leave(g, ser);
    }
    if (r == VK_ERROR_UNKNOWN && g && n == 1 && rf_on()) rf_note(g, rkey, mono_s(), &infos[0]); /* the guard itself never answers -13 */
    vkb_compile_gate_leave(gate);
    fb_count(g, &b, out, r);
    account(device, 0, n, infos, t0, r);
    free(w);
    free(gp_infos);
    free(gp_st);
    return r;
}

/* Family E (GitHub #78 Mega Man Star Force, #61 Spider-Man; DRVCRASH family E: the Arm r49 driver crashing inside
 * vkCreateComputePipelines): a compute create the guard made fail (a contained crash, a time-out with no fallback, a
 * listed suspect) reaches vkd3d-proton as E_FAIL and the game closes (#78: every launch, ~15 s in; also when
 * stuck-pipelines skips the driver). For a vkd3d-proton instance only, such a create gets the EMPTY COMPUTE STAND-IN:
 * a real pipeline from a shader with no bindings that returns at once, on the game's own layout (a shader that uses no
 * binding fits any layout): its dispatches run and write nothing, the effect is missing, the game goes on. No driver
 * call on the crashing shader is added (the device's contained-crash count, POISON_AT, is unchanged). DXVK skips a
 * failed pipeline's dispatches itself and native apps handle the error: both keep today's failure. A crash-to-running
 * fix, not the cause (the players' r49p1 beta driver). One line per stand-in with the shader's hash and why; a count at
 * the device's end. VKBRIDGE_COMPUTE_STANDIN=0 turns it off (tests). */
/* OpCapability Shader; OpMemoryModel Logical GLSL450; OpEntryPoint GLCompute %4 "main"; OpExecutionMode %4 LocalSize 1 1 1;
 * %2 = OpTypeVoid; %3 = OpTypeFunction %2; %4 = OpFunction %2 None %3; OpLabel; OpReturn; OpFunctionEnd */
static const uint32_t standin_cs[] = {
    0x07230203, 0x00010000, 0x00000000, 0x00000006, 0x00000000, 0x00020011, 0x00000001, 0x0003000e, 0x00000000, 0x00000001,
    0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x00060010, 0x00000004, 0x00000011, 0x00000001, 0x00000001,
    0x00000001, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00050036, 0x00000002, 0x00000004, 0x00000000,
    0x00000003, 0x000200f8, 0x00000005, 0x000100fd, 0x00010038};
static uint32_t standin_cs_given;

static int compute_standin_on(vkb_guard *g)
{
    static int v = -1;
    if (v < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_COMPUTE_STANDIN");
        v = !(e && *e == '0');
    }
    return v && g && g->t && g->t->parent && g->t->parent->vkd3d && !g->poisoned;
}

/* VKBRIDGE_TEST_STANDIN_BLOCK (host/standpool_test.sh): a stand-in's own driver compile waits as the G720 tablet's (Mali-G720, RE
 * Village, a 0.3 s limit) did. =1: while a compile runner held past its caller (running late or stopped for good) names the
 * same pipeline layout: the stand-ins that never came back on the device were those whose own shader's compile, on the
 * game's layout, was stopped in the driver; one asked before that stop, or as that compile ended, came back. =any: while any
 * runner is held. A runner stopped for good never lets go, so that wait never ends. */
static int cj_held_names(uint64_t layout)
{
    int hit = 0;
    pthread_mutex_lock(&cj_lock);
    for (cjob *j = cj_jobs; j && !hit; j = j->next) {
        if (j->state != CJS_DETACHED) continue;
        if (!layout) hit = 1;
        for (int k = 0; k < j->nhold && !hit; k++) hit = j->hkind[k] == CJH_LAYOUT && j->hold[k] == layout;
    }
    pthread_mutex_unlock(&cj_lock);
    return hit;
}

static void test_standin_block(VkPipelineLayout layout)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_TEST_STANDIN_BLOCK");
        v = !e || !*e || *e == '0' ? 0 : !strcmp(e, "any") ? 2 : 1;
    }
    if (!v) return;
    int said = 0;
    while (cj_held_names(v == 2 ? 0 : CJ_H(layout))) {
        if (!said++)
            VKB_WARN("test: a stand-in's driver compile waits while a compile runner %s is held (VKBRIDGE_TEST_STANDIN_BLOCK)",
                     v == 2 ? "(any)" : "naming its pipeline layout");
        usleep(20000);
    }
}

/*
 * The stand-in's pool (the G720 tablet, Mali-G720, RE Village at a 0.3 s limit: the stand-in was a fresh driver compile on the
 * calling thread, on the game's own layout, and for a shader whose own compile, on that layout, was stopped in the driver it
 * never came back: the game's thread stayed in the call for good). Now the stand-in is an empty compute pipeline the device
 * made ahead: VKBRIDGE_STANDIN_POOL (4; 0 off, at most 16) of them per vkd3d-proton device, on the server's own EMPTY pipeline
 * layout and with no pipeline cache, made on a thread of the device's own (sp_main) beneath every layer above the guard (the
 * program's cache, the session cache, the lazy pipelines and the pipeline counts never see them). A stand-in takes one (a
 * handle of its own: the program destroys it as any pipeline) and the thread makes the next one; with none left, the old
 * compile on the calling thread, on the empty layout too. Valid with the program's sets and push constants: the shader uses
 * none, and a dispatch asks only for the sets and push constants a bound shader statically uses (VUID-vkCmdDispatch-None-08600,
 * -08601); binding a pipeline disturbs no bound set (only a vkCmdBindDescriptorSets with an incompatible layout does: Pipeline
 * Layout Compatibility), so the program's next pipeline still finds its sets. vkd3d-proton binds its root signature's sets and
 * push constants with that root signature's layout (vkCmdBindDescriptorSets / vkCmdPushConstants name the layout, not the
 * pipeline). A create with VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT keeps the old stand-in on its own layout. What it costs:
 * one empty-shader pipeline each (a few KB of driver memory), one sleeping thread per vkd3d-proton device; nothing is made on a
 * device that is not vkd3d-proton's.
 */
static int sp_size(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_STANDIN_POOL");
        int n = e && *e ? atoi(e) : 4;
        v = n < 0 ? 0 : n > 16 ? 16 : n;
    }
    return v;
}

/* the server's empty layout and the empty shader's module, made once (sp_lock not held: driver calls) */
static int sp_objects(vkb_guard *g, VkDevice device)
{
    if (!g->sp_layout && g->create_layout) {
        VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 0, NULL};
        VkPipelineLayout l = VK_NULL_HANDLE;
        if (g->create_layout(device, &lci, NULL, &l) == VK_SUCCESS) {
            pthread_mutex_lock(&g->sp_lock);
            if (!g->sp_layout) g->sp_layout = l, l = VK_NULL_HANDLE;
            pthread_mutex_unlock(&g->sp_lock);
            if (l && g->destroy_layout) g->destroy_layout(device, l, NULL);
        }
    }
    return g->sp_layout != VK_NULL_HANDLE;
}

/* one empty compute pipeline on the server's empty layout, no cache (module: the pool's own, else a fresh one) */
static VkResult sp_build(vkb_guard *g, VkDevice device, VkShaderModule keep, VkPipeline *out)
{
    test_standin_block(g->sp_layout);
    VkShaderModule m = keep;
    if (!m) {
        VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(standin_cs), standin_cs};
        if (g->module(device, &mci, NULL, &m) != VK_SUCCESS) return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", NULL};
    ci.layout = g->sp_layout;
    ci.basePipelineIndex = -1;
    VkResult r = g->compute(device, VK_NULL_HANDLE, 1, &ci, NULL, out);
    if (!keep && g->destroy_mod) g->destroy_mod(device, m, NULL);
    return r;
}

static void *sp_main(void *arg)
{
    vkb_guard *g = arg;
    VkDevice device = g->t->device;
    prctl(PR_SET_NAME, "vkb-standin", 0, 0, 0);
    pthread_mutex_lock(&g->sp_lock);
    for (;;) {
        while (!g->sp_stop && (g->sp_n >= g->sp_want || g->dying || g->poisoned)) pthread_cond_wait(&g->sp_cv, &g->sp_lock);
        if (g->sp_stop) break;
        g->sp_busy = 1;
        pthread_mutex_unlock(&g->sp_lock);
        VkPipeline p = VK_NULL_HANDLE;
        VkResult r = VK_ERROR_INITIALIZATION_FAILED;
        if (sp_objects(g, device)) {
            if (!g->sp_module) {
                VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(standin_cs), standin_cs};
                VkShaderModule m = VK_NULL_HANDLE;
                if (g->module(device, &mci, NULL, &m) == VK_SUCCESS) g->sp_module = m; /* only this thread sets it */
            }
            if (g->sp_module) r = sp_build(g, device, g->sp_module, &p);
        }
        pthread_mutex_lock(&g->sp_lock);
        g->sp_busy = 0;
        if (r == VK_SUCCESS && p) {
            g->sp_pipe[g->sp_n++] = p; /* sp_n < sp_want <= 16: room */
            g->sp_made++;
        } else if (++g->sp_fails >= 3) {
            g->sp_want = 0;
            VKB_WARN("compute stand-in pool: device %u: the driver made no empty compute pipeline 3 times (%d): no pool (stand-ins made "
                     "on the calling thread as before)", g->t->id, (int)r);
        }
        pthread_cond_broadcast(&g->sp_cv);
    }
    pthread_mutex_unlock(&g->sp_lock);
    return NULL;
}

/* at the device's creation, vkd3d-proton devices only: the pool's thread, which makes the pipelines at once */
static void sp_start(vkb_guard *g)
{
    pthread_mutex_init(&g->sp_lock, NULL);
    pthread_cond_init(&g->sp_cv, NULL);
    int n = sp_size();
    if (!n || !g->create_layout || !g->destroy_layout || !g->destroy_mod || !g->destroy_pipe) return;
    g->sp_want = n;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 256 << 10);
    if (pthread_create(&g->sp_thread, &at, sp_main, g) == 0) g->sp_started = 1;
    else g->sp_want = 0;
    pthread_attr_destroy(&at);
}

/* a pipeline of the pool (VK_NULL_HANDLE: none left); the thread makes the next */
static VkPipeline sp_take(vkb_guard *g)
{
    VkPipeline p = VK_NULL_HANDLE;
    if (!g->sp_started) return p;
    pthread_mutex_lock(&g->sp_lock);
    if (g->sp_n > 0) {
        p = g->sp_pipe[--g->sp_n];
        g->sp_pipe[g->sp_n] = VK_NULL_HANDLE;
        g->sp_given++;
        pthread_cond_broadcast(&g->sp_cv);
    }
    pthread_mutex_unlock(&g->sp_lock);
    return p;
}

/* settle (the device's teardown begins, g->dying set): the pool's thread is not in the driver, or the device is left alive. 1: still in */
static int sp_settle(vkb_guard *g, double bound)
{
    if (!g->sp_started) return 0;
    double until = mono_s() + bound;
    pthread_mutex_lock(&g->sp_lock);
    pthread_cond_broadcast(&g->sp_cv);
    while (g->sp_busy && mono_s() < until) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&g->sp_cv, &g->sp_lock, &ts);
    }
    int busy = g->sp_busy;
    pthread_mutex_unlock(&g->sp_lock);
    return busy;
}

/* the device's end (after settle: the thread is idle and makes nothing more): what the pool holds is destroyed, one line */
static void sp_end(vkb_guard *g)
{
    if (!g->sp_started) {
        if (g->sp_inline)
            VKB_INFO("compute stand-in pool: device %u: none (VKBRIDGE_STANDIN_POOL=0 or not made); %llu stand-in(s) made on the "
                     "calling thread; the compile gate holds %d now", g->t->id, (unsigned long long)g->sp_inline, vkb_compile_gate_inside());
        if (g->sp_layout && g->destroy_layout) g->destroy_layout(g->t->device, g->sp_layout, NULL);
        g->sp_layout = VK_NULL_HANDLE;
        return;
    }
    pthread_mutex_lock(&g->sp_lock);
    g->sp_stop = 1;
    pthread_cond_broadcast(&g->sp_cv);
    pthread_mutex_unlock(&g->sp_lock);
    pthread_join(g->sp_thread, NULL);
    VkDevice d = g->t->device;
    int left = g->sp_n;
    for (int i = 0; i < g->sp_n; i++) g->destroy_pipe(d, g->sp_pipe[i], NULL);
    g->sp_n = 0;
    if (g->sp_module) g->destroy_mod(d, g->sp_module, NULL);
    if (g->sp_layout) g->destroy_layout(d, g->sp_layout, NULL);
    g->sp_module = VK_NULL_HANDLE, g->sp_layout = VK_NULL_HANDLE;
    if (g->sp_given || g->sp_inline)
        VKB_INFO("compute stand-in pool: device %u: %llu made, %llu given out, %d destroyed at its end, %llu stand-in(s) made on the "
                 "calling thread (none left); the compile gate holds %d now",
                 g->t->id, (unsigned long long)g->sp_made, (unsigned long long)g->sp_given, left, (unsigned long long)g->sp_inline,
                 vkb_compile_gate_inside());
}

/* The stand-in: one of the pool's (*pooled 1), else made now on the calling thread on the server's empty layout (the
 * game's own layout only for a descriptor-buffer create, as before) */
static VkResult compute_standin(vkb_guard *g, VkDevice device, const VkComputePipelineCreateInfo *info, VkPipeline *out, int *pooled)
{
    *pooled = 0;
    int dbuf = (info->flags & VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT) != 0;
    if (!dbuf) {
        VkPipeline p = sp_take(g);
        if (p) {
            *out = p;
            *pooled = 1;
            return VK_SUCCESS;
        }
    }
    __atomic_add_fetch(&g->sp_inline, 1, __ATOMIC_RELAXED);
    if (!dbuf && sp_objects(g, device)) return sp_build(g, device, VK_NULL_HANDLE, out);
    test_standin_block(info->layout);
    VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(standin_cs), standin_cs};
    VkShaderModule m = VK_NULL_HANDLE;
    if (g->module(device, &mci, NULL, &m) != VK_SUCCESS) return VK_ERROR_INITIALIZATION_FAILED;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.flags = info->flags & VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", NULL};
    ci.layout = info->layout;
    ci.basePipelineIndex = -1;
    VkResult r = g->compute(device, VK_NULL_HANDLE, 1, &ci, NULL, out);
    if (g->destroy_mod) g->destroy_mod(device, m, NULL);
    return r;
}

static VkResult VKAPI_CALL gd_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                    const VkComputePipelineCreateInfo *infos, const VkAllocationCallbacks *a,
                                                    VkPipeline *out)
{
    int gate = vkb_bg_compile ? vkb_compile_gate_enter_bg(n ? infos[0].flags : 0) : vkb_compile_gate_enter(n ? infos[0].flags : 0);
    test_compile_hold();
    double t0 = mono_s();
    vkb_guard *g = find(device);
    fb_batch b;
    VkComputePipelineCreateInfo *w = fb_wrap(g, &b, n, infos, sizeof(*infos), 1);
    VkResult r;
    if (test_pipeline_fail()) {
        for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
        r = (VkResult)test_pipeline_fail();
    } else {
        tls_guard_fail = 0;
        tls_cj_full = 0;
        int crashes0 = g ? g->crashes : 0;
        int ser = serial_enter(g);
        r = compute_guarded(device, cache, n, w ? w : infos, a, out);
        if (r != VK_SUCCESS && tls_guard_fail && n == 1 && compute_standin_on(g)) {
            uint64_t v = 0, h0 = stage_hash(&infos[0].stage, &v);
            int crashed = g->crashes > crashes0; /* this call's own contained crash, else a time-out or a listed suspect */
            vkb_compile_gate_drop(); /* no stand-in work while holding a compile-gate slot */
            int pooled = 0;
            VkResult sr = compute_standin(g, device, &infos[0], out, &pooled);
            if (sr == VK_SUCCESS) {
                uint32_t k = __atomic_add_fetch(&standin_cs_given, 1, __ATOMIC_RELAXED);
                VKB_INFO("compute stand-in: compute stage h-%016llx failed by the guard (%s) on device %u (%s): the game (vkd3d-proton) gets "
                         "an empty compute pipeline instead of E_FAIL - its dispatches do nothing, that effect is missing (%u given by the server so far)",
                         (unsigned long long)h0, crashed ? "a contained driver crash" : tls_cj_full ? "every compile runner held" : "a time-out or a listed suspect", g->t->id,
                         pooled ? "from the pool" : "made now", k);
                save_standin_spirv(&infos[0].stage, h0);
                r = VK_SUCCESS;
            } else {
                VKB_WARN("compute stand-in for h-%016llx not built (%d): the call fails", (unsigned long long)h0, (int)sr);
                out[0] = VK_NULL_HANDLE;
            }
        }
        tls_guard_fail = 0;
        serial_leave(g, ser);
    }
    vkb_compile_gate_leave(gate);
    fb_count(g, &b, out, r);
    account(device, 1, n, infos, t0, r);
    free(w);
    return r;
}

/* ------------------------------------------------------------------ the startup probe */

/* ------------------------------------------------------------------ memory calls */

/*
 * Faults in the driver's vkAllocateMemory and vkBind*Memory are contained the same way (a player log:
 * Mali-G615 r44p1 faulted in vkBindImageMemory, a player log at the same driver pc in vkAllocateMemory,
 * SEGV_ACCERR both; the cause inside the driver is not known). The arm is a sigsetjmp without the
 * signal mask (no system call: a few stores per call; these calls are made when resources are
 * made, not per frame), and the signal is unblocked on the way back. What the program then sees:
 *   - an allocation fails with VK_ERROR_OUT_OF_DEVICE_MEMORY, which programs handle; a device's
 *     second contained memory fault takes the device as lost (server_lost.c);
 *   - a bind takes its device as lost at once: the image or buffer is left without memory (and a
 *     bind is asynchronous, the program was told VK_SUCCESS), so nothing of it may reach the GPU;
 *     the program's next submission or wait says VK_ERROR_DEVICE_LOST and it ends as after any
 *     loss, the other programs go on.
 * The same caveat as for compiles: a lock the driver held at the fault stays held. The process
 * limit (PROCESS_MAX) and VKBRIDGE_NO_CRASH_GUARD=1 apply.
 *
 * The stall watchdog (started at the first contained memory fault; nothing runs before one): a
 * later driver call that waits on such a lock never comes back, and without it the program, or
 * every program, would freeze with no end screen where the uncontained fault ended the session.
 * Once a second, the requests running for VKBRIDGE_MEM_STALL_S (30) seconds that do not wait by
 * design (fence/semaphore/idle waits, query results with a wait, pipeline compiles: those have
 * their own limits) are looked at:
 *   - one program stuck: its session is ended without touching the driver - its devices are
 *     stopped (refused, never destroyed, as after a driver thread's fault: server_lost.c) and its
 *     connections shut down, so it sees the server gone and ends; the others go on;
 *   - a second program stuck (at once, or after one was ended): the lock is the driver's for every
 *     program; the server ends (abort, with the stuck calls in its crash line), as the fault
 *     itself would have ended it before the containment, and the app shows its end screen.
 * VKBRIDGE_MEM_STALL_S=0 turns the watchdog off.
 */
/* the driver's memory calls by table id, kept past the guard's own end (a layer above may still
 * hold the wrapper): a call without a guard goes to the driver unguarded */
static PFN_vkAllocateMemory mn_alloc[MAX_TABLES];
static PFN_vkBindImageMemory mn_bind_img[MAX_TABLES];
static PFN_vkBindImageMemory2 mn_bind_img2[MAX_TABLES];
static PFN_vkBindBufferMemory mn_bind_buf[MAX_TABLES];
static PFN_vkBindBufferMemory2 mn_bind_buf2[MAX_TABLES];
static PFN_vkEndCommandBuffer mn_end[MAX_TABLES];

static uint32_t cur_id(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < MAX_TABLES ? t->id : 0;
}

#define MEM_ARM(g, call, failed, body) GUARD_ARM(g, call, mem_contained, failed, body)
#define GUARD_ARM(g, call, on_fault, failed, body)                                                        \
    do {                                                                                                  \
        if (!(g) || (tls_arm && !tls_arm->base) || !armable()) {                                          \
            body;                                                                                         \
            break;                                                                                        \
        }                                                                                                 \
        guard_arm arm;                                                                                    \
        arm.prev = tls_arm;                                                                               \
        arm.base = 0;                                                                                     \
        arm.timed_out = 0;                                                                                \
        if (sigsetjmp(arm.jb, 0)) {                                                                       \
            sigset_t un;                                                                                  \
            sigemptyset(&un);                                                                             \
            sigaddset(&un, arm.sig);                                                                      \
            pthread_sigmask(SIG_UNBLOCK, &un, NULL); /* the handler's own block: the jump kept it */     \
            on_fault(g, call, &arm, failed);                                                              \
            failed;                                                                                       \
            break;                                                                                        \
        }                                                                                                 \
        tls_arm = &arm;                                                                                   \
        body;                                                                                             \
        tls_arm = arm.prev;                                                                               \
    } while (0)

static double mem_stall_s = 30;

static void *mem_watch_main(void *arg)
{
    (void)arg;
    int ended = 0; /* the program ended for a stall: its stuck thread stays in the driver for good */
    for (;;) {
        struct timespec ts = {1, 0};
        nanosleep(&ts, NULL);
        vkb_srv_stuck_req st[8];
        int n = vkb_srv_stuck(mem_stall_s, st, 8), fresh = 0, k = -1;
        for (int i = 0; i < n; i++)
            if (st[i].pid != ended) fresh++, k = k < 0 ? i : k;
        if (!fresh) continue;
        if (!ended && fresh == 1) {
            VKB_ERR("memory fault watchdog: %s (pid %d) has been in %s for %.0f s, after a driver fault in %s on device %u was "
                    "contained: most likely waiting on a driver lock that fault left held (%s). Its session ends: its devices are left as they are, the "
                    "other programs go on", st[k].comm, st[k].pid, st[k].cmd, st[k].secs, mem_fault_call ? mem_fault_call : "?",
                    mem_fault_dev, st[k].probe[0] ? st[k].probe : "its thread not readable");
            int d = vkb_srv_end_proc(st[k].pid, "a call of its program stuck in the driver after a contained memory fault");
            VKB_ERR("memory fault watchdog: %d device(s) of pid %d stopped, its connections closed", d, st[k].pid);
            ended = st[k].pid;
            continue;
        }
        char msg[800];
        snprintf(msg, sizeof(msg),
                 "memory fault watchdog: %s (pid %d) has been in %s for %.0f s%s, after a driver fault in %s on device %u was "
                 "contained: a second program stuck behind it, so the lock is the driver's for every program; the server ends now, as the fault would "
                 "have ended it",
                 st[k].comm, st[k].pid, st[k].cmd, st[k].secs, ended ? " (a program was ended for this before)" : " (and another program)",
                 mem_fault_call ? mem_fault_call : "?", mem_fault_dev);
        VKB_ERR("%s", msg); /* then the crash line of the abort names the calls still in the driver */
        abort();
    }
    return NULL;
}

static void mem_watch_start(void)
{
    static int started;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    const char *e = vkb_srv_env_global("VKBRIDGE_MEM_STALL_S");
    if (e && *e) mem_stall_s = atof(e);
    if (mem_stall_s <= 0) {
        VKB_INFO("memory fault watchdog: off (VKBRIDGE_MEM_STALL_S=%s)", e);
        return;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, mem_watch_main, NULL) != 0) {
        VKB_WARN("memory fault watchdog: no thread");
        return;
    }
    pthread_detach(th);
    VKB_INFO("memory fault watchdog: on (a call stuck %.0f s ends its program; a second program stuck ends the server)", mem_stall_s);
}

/* A stopped driver compiler thread may hold a lock a later call waits on: the memory fault watchdog's stall rule */
static void cpark_watch_start(void)
{
    if (!mem_fault_call) mem_fault_call = "the driver's compiler thread (stopped)";
    mem_watch_start();
}

static void drv_alloc_line(void);

static void mem_contained(vkb_guard *g, const char *call, const guard_arm *a, ...)
{
    mem_fault_call = call;
    mem_fault_dev = g->t->id;
    mem_watch_start();
    int mine = __atomic_add_fetch(&g->mem_crashes, 1, __ATOMIC_RELAXED);
    int total = charge(g->t->id);
    int bind = strncmp(call, "vkBind", 6) == 0;
    const vkb_srv_proc *p = g->t->proc;
    VKB_ERR("CONTAINED driver crash: signal %d (address %p) in %s on device %u (%s, pid %d) - %s, the other programs go on "
            "(%d memory fault(s) on this device, %d contained in the process%s)",
            a->sig, a->addr, call, g->t->id, p && p->comm[0] ? p->comm : "?", p ? p->pid : 0,
            bind ? "the device is taken as lost" : mine >= 2 ? "the allocation fails and the device is taken as lost"
                                                            : "the allocation fails (VK_ERROR_OUT_OF_DEVICE_MEMORY)",
            mine, total, cap_reached(total));
    fault_detail(call, a);
    if (!strcmp(call, "vkAllocateMemory")) drv_alloc_line();
    VKB_ERR("  driver locks held at the fault stay held: a hang in a later driver call would be this crash's doing");
    /* after the account: the lines right below CONTAINED stay its detail (tests and readers take them so) */
    vkb_exit_times_at_fault(a->t_mono, a->t_wall, g->t->id, p ? p->pid : 0, p ? p->comm : NULL);
    if (bind || mine >= 2) vkb_lost_mark(g->t, bind ? "a driver fault in a memory bind was contained" : "two driver faults in its allocations were contained");
}

/* What the driver itself is given in vkAllocateMemory, kept per thread while the call runs: the fault detail's
 * 'allocation of' line is the request at its entry, before export emulation re-types it and the errata take the
 * dedicated struct off, so a fault log could not tell which import faulted (a player's G615 r44p1, libGLES_mali.so+0xa177bc).
 * Plain stores in the thread's own memory; the text is made only after a contained fault. */
static __thread struct {
    const VkMemoryAllocateInfo *ai; /* NULL outside the call */
} drv_alloc;

static void drv_alloc_line(void)
{
    const VkMemoryAllocateInfo *ai = drv_alloc.ai;
    if (!ai) return;
    char imp[64] = "no import", ded[48] = "not dedicated", exp[40] = "";
    for (const VkBaseInStructure *b = ai->pNext; b; b = b->pNext) {
        switch ((int)b->sType) {
        case VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR: {
            const VkImportMemoryFdInfoKHR *f = (const void *)b;
            struct stat st;
            if (f->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
                snprintf(imp, sizeof(imp), "dma-buf fd import (ino %llu)",
                         f->fd >= 0 && fstat(f->fd, &st) == 0 ? (unsigned long long)st.st_ino : 0ull);
            else
                snprintf(imp, sizeof(imp), "opaque fd import");
            break;
        }
        case VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT:
            snprintf(imp, sizeof(imp), "host pointer import");
            break;
        case VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID:
            snprintf(imp, sizeof(imp), "AHardwareBuffer import");
            break;
        case VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO: {
            const VkMemoryDedicatedAllocateInfo *d = (const void *)b;
            if (d->image) snprintf(ded, sizeof(ded), "dedicated to image %#llx", (unsigned long long)(uintptr_t)d->image);
            else if (d->buffer) snprintf(ded, sizeof(ded), "dedicated to buffer %#llx", (unsigned long long)(uintptr_t)d->buffer);
            break;
        }
        case VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO: {
            const VkExportMemoryAllocateInfo *e = (const void *)b;
            snprintf(exp, sizeof(exp), ", export %s", e->handleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT ? "dma-buf" : "other");
            break;
        }
        default:
            break;
        }
    }
    VKB_ERR("  the driver got: memory type %u, %llu bytes, %s, %s%s", ai->memoryTypeIndex, (unsigned long long)ai->allocationSize, imp, ded,
            exp);
}

static VKAPI_ATTR VkResult VKAPI_CALL gd_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a,
                                                        VkDeviceMemory *out)
{
    vkb_guard *g = find(device);
    __typeof__(mn_alloc[0]) next = g ? g->alloc : mn_alloc[cur_id()];
    if (!next) return VK_ERROR_DEVICE_LOST;
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    drv_alloc.ai = ai;
    MEM_ARM(g, "vkAllocateMemory", (*out = VK_NULL_HANDLE, r = VK_ERROR_OUT_OF_DEVICE_MEMORY), r = next(device, ai, a, out));
    drv_alloc.ai = NULL;
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gd_BindImageMemory(VkDevice device, VkImage img, VkDeviceMemory mem, VkDeviceSize off)
{
    vkb_guard *g = find(device);
    __typeof__(mn_bind_img[0]) next = g ? g->bind_img : mn_bind_img[cur_id()];
    if (!next) return VK_ERROR_DEVICE_LOST;
    VkResult r = VK_ERROR_DEVICE_LOST;
    MEM_ARM(g, "vkBindImageMemory", r = VK_ERROR_DEVICE_LOST, r = next(device, img, mem, off));
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gd_BindImageMemory2(VkDevice device, uint32_t n, const VkBindImageMemoryInfo *bi)
{
    vkb_guard *g = find(device);
    __typeof__(mn_bind_img2[0]) next = g ? g->bind_img2 : mn_bind_img2[cur_id()];
    if (!next) return VK_ERROR_DEVICE_LOST;
    VkResult r = VK_ERROR_DEVICE_LOST;
    MEM_ARM(g, "vkBindImageMemory2", r = VK_ERROR_DEVICE_LOST, r = next(device, n, bi));
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gd_BindBufferMemory(VkDevice device, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off)
{
    vkb_guard *g = find(device);
    __typeof__(mn_bind_buf[0]) next = g ? g->bind_buf : mn_bind_buf[cur_id()];
    if (!next) return VK_ERROR_DEVICE_LOST;
    VkResult r = VK_ERROR_DEVICE_LOST;
    MEM_ARM(g, "vkBindBufferMemory", r = VK_ERROR_DEVICE_LOST, r = next(device, buf, mem, off));
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gd_BindBufferMemory2(VkDevice device, uint32_t n, const VkBindBufferMemoryInfo *bi)
{
    vkb_guard *g = find(device);
    __typeof__(mn_bind_buf2[0]) next = g ? g->bind_buf2 : mn_bind_buf2[cur_id()];
    if (!next) return VK_ERROR_DEVICE_LOST;
    VkResult r = VK_ERROR_DEVICE_LOST;
    MEM_ARM(g, "vkBindBufferMemory2", r = VK_ERROR_DEVICE_LOST, r = next(device, n, bi));
    return r;
}

/*
 * The driver's vkEndCommandBuffer of a client's command buffer, at the end of its replay (server_conn.c).
 * a player log (Xiaomi XRing O3, Mali-G2-Ultra r56p0 beta, Animal Well through vkd3d-proton): the server died
 * twice at the same driver pc, a read of address 0x18 in the driver's End of vkd3d-proton's query-reset
 * command buffer (begin, vkCmdResetQueryPool, the query mirror's barrier and fill: valid commands, the
 * cause inside the driver is not known), and took Steam with it. Such a fault is now contained: the end
 * fails (submits leave the command buffer out), and the device is stopped (server_lost.c: taken as lost,
 * its requests refused, never reached again nor destroyed) - the driver's state of that command buffer
 * and its pool is broken, and the program's teardown (pool reset and destroy, vkDestroyDevice) would walk
 * it again. Its program sees its device lost and ends; the other programs go on; the device's memory
 * comes back when the session ends. The memory fault watchdog (above) covers a driver lock the fault left
 * held. Only ends inside a client's replay are armed (the server's own command buffers end as before);
 * the arm is the memory calls' (no system call). VKBRIDGE_END_GUARD=0 turns it off, and the process
 * limit and VKBRIDGE_NO_CRASH_GUARD=1 apply.
 */
static void end_contained(vkb_guard *g, const char *call, const guard_arm *a, ...)
{
    mem_fault_call = call;
    mem_fault_dev = g->t->id;
    mem_watch_start();
    int mine = __atomic_add_fetch(&g->end_crashes, 1, __ATOMIC_RELAXED);
    int total = charge(g->t->id);
    const vkb_srv_proc *p = g->t->proc;
    VKB_ERR("CONTAINED driver crash: signal %d (address %p) in %s on device %u (%s, pid %d) - the command buffer is not recorded "
            "and the device is stopped (taken as lost, not reached again), its program ends, the other programs go on "
            "(%d on this device, %d contained in the process%s)",
            a->sig, a->addr, call, g->t->id, p && p->comm[0] ? p->comm : "?", p ? p->pid : 0, mine, total,
            cap_reached(total));
    char tail[640];
    int n = 0;
    uint32_t done = vkb_srv_replay_n, first = done > VKB_REPLAY_RING ? done - VKB_REPLAY_RING : 0;
    for (uint32_t i = first; i < done && n >= 0 && n < (int)sizeof(tail) - 1; i++) {
        const char *name = vkb_srv_replay_ring[i % VKB_REPLAY_RING];
        n += snprintf(tail + n, sizeof(tail) - (size_t)n, "%s%s", n ? " " : "", name ? name : "?");
    }
    if (n <= 0) snprintf(tail, sizeof(tail), "(no commands)");
    VKB_ERR("  replaying command buffer %p, %u command(s); %s: %s", (void *)vkb_srv_replay_cb, done,
            first ? "the last of the stream" : "the stream", tail);
    fault_detail(call, a);
    VKB_ERR("  driver locks held at the fault stay held: a hang in a later driver call would be this crash's doing");
    /* after the account: the lines right below CONTAINED stay its detail (tests and readers take them so) */
    vkb_exit_times_at_fault(a->t_mono, a->t_wall, g->t->id, p ? p->pid : 0, p ? p->comm : NULL);
    vkb_lost_stop(g->t, "a driver fault in vkEndCommandBuffer was contained");
}

static VKAPI_ATTR VkResult VKAPI_CALL gd_EndCommandBuffer(VkCommandBuffer cb)
{
    uint32_t id = cur_id();
    vkb_guard *g = __atomic_load_n(&guards[id], __ATOMIC_ACQUIRE);
    if (g && g->t != vkb_srv_current_table()) g = NULL;
    PFN_vkEndCommandBuffer next = g ? g->end : mn_end[id];
    if (!next) return VK_ERROR_DEVICE_LOST;
    if (!vkb_srv_replay_cb) return next(cb); /* the server's own command buffers */
    if (g && vkb_lost_stopped(g->t)) return VK_ERROR_DEVICE_LOST; /* a fault earlier in this replay stopped it */
    VkResult r = VK_ERROR_DEVICE_LOST;
    GUARD_ARM(g, "vkEndCommandBuffer", end_contained, r = VK_ERROR_DEVICE_LOST, r = next(cb));
    return r;
}

/*
 * One guard around every driver call a connection thread makes for its client (a player log: Mali-G1-Ultra
 * faulted at 0x32 in vkQueueSubmit2; No Man's Sky's last crash, a player log: a near-null read in
 * the driver's vkCmdDraw / vkCmdDrawIndexed inside a replay; the divisor emulation's call through a
 * missing entry point): each ended the one server with Steam, the compositor and every program. The
 * specific arms above cover the calls whose failure a program can take (a pipeline, an allocation, an
 * End); everything else a connection thread does for its client now has this one beneath them.
 *
 * Cost: none per request. The arm is set once when the thread starts serving (and again after a
 * contained fault): the connection's whole loop runs inside it, so no request, submit or draw does
 * anything more than before. The specific arms nest on top of it as before (GUARD_ARM ignores it).
 *
 * A fault it catches (server_conn.c conn_recover then): the program's device is stopped as after a
 * fault in its End (server_lost.c: taken as lost, its requests refused - the client answers
 * VK_ERROR_DEVICE_LOST, as for any refused call - never reached again nor destroyed): the driver's state
 * of what it was doing is broken, and its teardown would walk it again. The request is answered with
 * that refusal (no reply left hanging), the stall watchdog above covers a lock the fault left held, the
 * other programs go on. A fault in an instance-level request (no device) refuses that request only.
 * The crash line's account is logged (the call, inside a replay its command N of M and the stream's
 * tail, the fault's code, pc as library + offset, address, arguments, other calls in flight).
 * VKBRIDGE_REQ_GUARD=0 turns it off (the A/B: the fault ends the server as before); the process limit
 * (PROCESS_MAX) and VKBRIDGE_NO_CRASH_GUARD=1 apply. Bridge code that held a lock of its own at the fault
 * leaves it held too: the same stall watchdog.
 */
int vkb_guard_serve(void (*loop)(void *), void *arg, vkb_guard_caught *f)
{
    static int off = -1;
    guard_env();
    if (off < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_REQ_GUARD");
        off = e && *e == '0';
        if (off && !guard_off) VKB_INFO("request guard off (VKBRIDGE_REQ_GUARD=0): a driver fault on a connection thread ends the server");
    }
    if (off || guard_off || tls_arm) {
        loop(arg);
        return 0;
    }
    guard_arm arm;
    memset(&arm, 0, sizeof(arm));
    arm.base = 1;
    arm.prev = NULL;
    if (sigsetjmp(arm.jb, 1)) { /* the mask as it was here: the handler's block of the signal is undone */
        tls_arm = NULL;
        f->sig = arm.sig;
        f->code = arm.code;
        f->addr = arm.addr;
        f->pc = arm.pc;
        f->snap = arm.snap;
        f->nra = arm.nra < 6 ? arm.nra : 6;
        for (int i = 0; i < f->nra; i++) f->ra[i] = arm.ra[i];
        f->t_mono = arm.t_mono;
        f->t_wall = arm.t_wall;
        return 1;
    }
    tls_arm = &arm;
    loop(arg);
    tls_arm = NULL;
    return 0;
}

int vkb_guard_request_contained(vkb_srv_table *t, const char *call, const char *where, const vkb_guard_caught *f)
{
    int total = t && t->is_device ? charge(t->id) : __atomic_add_fetch(&process_crashes, 1, __ATOMIC_RELAXED);
    int dev = t && t->is_device;
    const vkb_srv_proc *p = t ? t->proc : vkb_srv_crash_client();
    mem_fault_call = call;
    mem_fault_dev = t ? t->id : 0;
    mem_watch_start();
    VKB_ERR("CONTAINED driver crash: signal %d (address %p) in %s%s%s%s on %s %u (%s, pid %d) - %s, the other programs go on "
            "(%d contained in the process%s)",
            f->sig, f->addr, call ? call : "?", where ? " (" : "", where ? where : "", where ? ")" : "", dev ? "device" : "table",
            t ? t->id : 0, p && p->comm[0] ? p->comm : "?", p ? p->pid : 0,
            dev ? "the device is stopped (taken as lost, not reached again): its program gets VK_ERROR_DEVICE_LOST and ends"
                : "the request is refused",
            total, cap_reached(total));
    if (vkb_srv_replay_cb) {
        char tail[640];
        int n = 0;
        uint32_t done = vkb_srv_replay_n, first = done > VKB_REPLAY_RING ? done - VKB_REPLAY_RING : 0;
        for (uint32_t i = first; i < done && n >= 0 && n < (int)sizeof(tail) - 1; i++) {
            const char *name = vkb_srv_replay_ring[i % VKB_REPLAY_RING];
            n += snprintf(tail + n, sizeof(tail) - (size_t)n, "%s%s", n ? " " : "", name ? name : "?");
        }
        if (n <= 0) snprintf(tail, sizeof(tail), "(no commands)");
        VKB_ERR("  replaying command buffer %p, command %u of its stream; %s: %s", (void *)vkb_srv_replay_cb, done,
                first ? "the last of the stream" : "the stream", tail);
    }
    guard_arm a;
    memset(&a, 0, sizeof(a));
    a.sig = f->sig;
    a.addr = f->addr;
    a.code = f->code;
    a.pc = f->pc;
    a.snap = f->snap;
    a.nra = f->nra < GUARD_RA ? f->nra : GUARD_RA;
    for (int i = 0; i < a.nra; i++) a.ra[i] = f->ra[i];
    fault_detail(call ? call : "?", &a);
    VKB_ERR("  driver locks held at the fault stay held: a hang in a later driver call would be this crash's doing");
    /* after the account: the lines right below CONTAINED stay its detail (tests and readers take them so) */
    vkb_exit_times_at_fault(f->t_mono, f->t_wall, t ? t->id : 0, p ? p->pid : 0, p ? p->comm : NULL);
    if (dev) vkb_lost_stop(t, "a driver fault in one of its program's calls was contained");
    return total;
}

const uint32_t *vkb_guard_lut_standin(size_t *size)
{
    *size = sizeof(lut_standin_fs);
    return lut_standin_fs;
}

int vkb_guard_armable(void)
{
    guard_env();
    return armable();
}

void vkb_guard_contained_elsewhere(const char *call, uint32_t dev)
{
    charge(dev);
    mem_fault_call = call;
    mem_fault_dev = dev;
    mem_watch_start();
}

void vkb_guard_watch_start(void)
{
    guard_env();
    if (!guard_off) watch_env();
}

int vkb_guard_run(const char *what, double limit_s, void (*fn)(void *), void *arg, int *sig)
{
    guard_env();
    if (sig) *sig = 0;
    if (guard_off) {
        fn(arg);
        return VKB_GUARD_DONE;
    }
    watch_env();
    guard_arm arm;
    arm.prev = tls_arm;
    arm.base = 0;
    arm.timed_out = 0;
    watch_slot *volatile w = NULL;
    if (sigsetjmp(arm.jb, 1)) {
        watch_end(w);
        if (sig) *sig = arm.sig;
        return arm.timed_out ? VKB_GUARD_TIMED_OUT : VKB_GUARD_CRASHED;
    }
    tls_arm = &arm;
    w = watch_begin(&arm, NULL, what, 0, 0, NULL, NULL, 0, NULL, 0, NULL, 0);
    if (w) {
        pthread_mutex_lock(&watch_lock);
        w->limit = limit_s;
        w->warned = 1; /* the probe says what it was doing itself */
        pthread_mutex_unlock(&watch_lock);
    }
    fn(arg);
    tls_arm = arm.prev;
    watch_end(w);
    return VKB_GUARD_DONE;
}

void vkb_guard_device_init(vkb_srv_table *t)
{
    guard_env();
    if (!guard_off) watch_env();
    if (guard_off || t->id >= MAX_TABLES || !t->real.vkCreateGraphicsPipelines || !t->real.vkCreateComputePipelines ||
        !t->real.vkCreateShaderModule)
        return;
    vkb_guard *g = calloc(1, sizeof(*g));
    if (!g) return;
    g->t = t;
    {
        const char *why;
        double lim = timeout_for(vkb_mode(), &why, 1);
        g->limit = lim > 0 ? lim : -1;
        if (lim != timeout_s) VKB_INFO("compile watchdog: device %u interrupts after %.0f s (%s)", t->id, lim, why);
    }
    g->feedback = cache_feedback(t);
    g->pcc = t->pcc ? 1 : 0;
    {
        /* (Forza Horizon 4 on a Mali-G925 r49p1, a player log): per game (a preset), off by default */
        const char *v = vkb_srv_env("VKBRIDGE_VS_STANDIN");
        g->vss = v && *v == '1';
        /* Forza Horizon 4 on the Mali-G925 r49p1 (0.5.7 player logs, 12-03..12-05): its compiler faults (SIGSEGV 0x40) with two or more
         * compiles in flight, and after one fault every later compile of the device faults (the guard's own stand-ins too), so the
         * third poisons the device and the game dies. Per game (a preset), off by default: all of the device's pipeline creates
         * (graphics and compute, the guard's retries and stand-ins inside one) take turns; the cost is a slower first compile of a
         * game that compiles on many threads (nothing once its pipelines are cached). */
        const char *tv = vkb_srv_env("VKBRIDGE_TEST_FAULT_EVERY");
        int te = tv && *tv ? atoi(tv) : 0;
        if (te != __atomic_exchange_n(&test_every, te > 0 ? te : 0, __ATOMIC_RELAXED) && te > 0)
            VKB_WARN("device %u: VKBRIDGE_TEST_FAULT_EVERY=%d: about 1 in %d of the program's graphics pipelines fault on purpose (a test)", t->id, te, te);
        const char *sv = vkb_srv_env("VKBRIDGE_COMPILE_SERIAL");
        g->serial = sv && *sv == '1';
        pthread_mutex_init(&g->serial_mu, NULL);
        if (g->serial)
            VKB_INFO("device %u: VKBRIDGE_COMPILE_SERIAL=1: one pipeline compile at a time on this device (the others wait before the driver)",
                     t->id);
        /* a contained tessellation compile crash: no TCS/TES to the driver from then on, a tessellation-free stand-in (tess_standin); =0 off */
        const char *ts = vkb_srv_env("VKBRIDGE_TESS_STANDIN");
        g->tss = !(ts && *ts == '0');
        if (!g->tss) VKB_INFO("device %u: VKBRIDGE_TESS_STANDIN=0: a tessellation pipeline that crashes the driver fails, as before", t->id);
        if (g->vss)
            VKB_INFO("device %u: VKBRIDGE_VS_STANDIN=1: a compile that crashes again alone gets its stand-in, a stand-in that crashes "
                     "too a stand-in vertex shader, one strike per create", t->id);
    }
    cap_device(g, t);
    {
        const vkb_srv_table *inst = t->parent;
        uint64_t k = 0xcbf29ce484222325ull;
        if (inst && inst->real.vkGetPhysicalDeviceProperties && t->physical) {
            VkPhysicalDeviceProperties pp;
            memset(&pp, 0, sizeof(pp));
            inst->real.vkGetPhysicalDeviceProperties(t->physical, &pp);
            uint32_t w[3] = {pp.vendorID, pp.deviceID, pp.driverVersion};
            k = mix(k, w, sizeof(w));
            k = mix(k, pp.deviceName, strnlen(pp.deviceName, sizeof(pp.deviceName)));
            g->pvr = vkb_driver_is_powervr(&pp, vkb_driver_id(&t->real, t->physical, t->api_version));
        }
        {
            const char *fp = getenv("VKBRIDGE_TEST_PVR");
            if (fp && *fp && *fp != '0') g->pvr = 1;
        }
        const char *salt = getenv("VKBRIDGE_TEST_DKEY_SALT"); /* host tests: another driver build */
        if (salt && *salt) k = mix(k, salt, strlen(salt));
        g->dkey = k;
    }
    g->gfx = t->real.vkCreateGraphicsPipelines;
    g->compute = t->real.vkCreateComputePipelines;
    g->module = t->real.vkCreateShaderModule;
    g->create_layout = t->real.vkCreatePipelineLayout;
    g->destroy_layout = t->real.vkDestroyPipelineLayout; /* before the guard's own hooks below */
    g->destroy_mod = t->real.vkDestroyShaderModule;
    g->destroy_pipe = t->real.vkDestroyPipeline;
    __atomic_store_n(&guards[t->id], g, __ATOMIC_RELEASE);
    t->real.vkCreateGraphicsPipelines = t->dt.vkCreateGraphicsPipelines = gd_CreateGraphicsPipelines;
    t->real.vkCreateComputePipelines = t->dt.vkCreateComputePipelines = gd_CreateComputePipelines;
    t->real.vkCreateShaderModule = t->dt.vkCreateShaderModule = gd_CreateShaderModule;
    /* a module's code goes with it (VKBRIDGE_GUARD_KEEP_CODE=1: the ring keeps it, modules not hooked) */
    {
        const char *keep = vkb_srv_env_global("VKBRIDGE_GUARD_KEEP_CODE");
        int k = keep && *keep && strcmp(keep, "0") ? 1 : 0;
        if (k && !__atomic_exchange_n(&code_keep, 1, __ATOMIC_RELAXED))
            VKB_INFO("compile guard: shader module code kept after the module is destroyed, until the 96 MB ring drops it (VKBRIDGE_GUARD_KEEP_CODE)");
        int runners = __atomic_load_n(&cj_on, __ATOMIC_ACQUIRE) == 1;
        if ((!__atomic_load_n(&code_keep, __ATOMIC_RELAXED) || runners) && t->real.vkDestroyShaderModule) {
            mn_destroy_mod[t->id] = t->real.vkDestroyShaderModule;
            mn_destroy_dev[t->id] = t->device;
            if (t->dt.vkDestroyShaderModule == t->real.vkDestroyShaderModule) t->dt.vkDestroyShaderModule = gd_DestroyShaderModule;
            t->real.vkDestroyShaderModule = gd_DestroyShaderModule;
        }
        /* compile runners: the other objects a compile names, and the late pipeline's destroy beneath the layers */
        g->destroy_pipe = t->real.vkDestroyPipeline;
        if (runners && mn_destroy_mod[t->id] && mn_destroy_dev[t->id] == t->device) {
            if (t->real.vkDestroyPipelineLayout) {
                mn_destroy_layout[t->id] = t->real.vkDestroyPipelineLayout;
                if (t->dt.vkDestroyPipelineLayout == t->real.vkDestroyPipelineLayout) t->dt.vkDestroyPipelineLayout = gd_DestroyPipelineLayout;
                t->real.vkDestroyPipelineLayout = gd_DestroyPipelineLayout;
            }
            if (t->real.vkDestroyRenderPass) {
                mn_destroy_rp[t->id] = t->real.vkDestroyRenderPass;
                if (t->dt.vkDestroyRenderPass == t->real.vkDestroyRenderPass) t->dt.vkDestroyRenderPass = gd_DestroyRenderPass;
                t->real.vkDestroyRenderPass = gd_DestroyRenderPass;
            }
            if (t->real.vkDestroyPipelineCache) {
                mn_destroy_cache[t->id] = t->real.vkDestroyPipelineCache;
                if (t->dt.vkDestroyPipelineCache == t->real.vkDestroyPipelineCache) t->dt.vkDestroyPipelineCache = gd_DestroyPipelineCache;
                t->real.vkDestroyPipelineCache = gd_DestroyPipelineCache;
            }
        }
    }
    if (compute_standin_on(g)) sp_start(g); /* vkd3d-proton: the compute stand-in's pool */
    else {
        pthread_mutex_init(&g->sp_lock, NULL);
        pthread_cond_init(&g->sp_cv, NULL);
    }
    /* the memory calls (VKBRIDGE_MEM_GUARD=0: not) */
    const char *eg = vkb_srv_env_global("VKBRIDGE_END_GUARD");
    if (!(eg && *eg == '0') && t->real.vkEndCommandBuffer) {
        g->end = mn_end[t->id] = t->real.vkEndCommandBuffer;
        if (t->dt.vkEndCommandBuffer == t->real.vkEndCommandBuffer) t->dt.vkEndCommandBuffer = gd_EndCommandBuffer;
        t->real.vkEndCommandBuffer = gd_EndCommandBuffer;
    }
    const char *mg = vkb_srv_env_global("VKBRIDGE_MEM_GUARD");
    if (mg && *mg == '0') return;
#define MEM_HOOK(field, fn, save)                                                                    \
    do {                                                                                             \
        if (t->real.field) {                                                                         \
            g->save = mn_##save[t->id] = t->real.field;                                              \
            if (t->dt.field == t->real.field) t->dt.field = (fn);                                   \
            t->real.field = (fn);                                                                    \
        }                                                                                            \
    } while (0)
    MEM_HOOK(vkAllocateMemory, gd_AllocateMemory, alloc);
    MEM_HOOK(vkBindImageMemory, gd_BindImageMemory, bind_img);
    MEM_HOOK(vkBindImageMemory2, gd_BindImageMemory2, bind_img2);
    MEM_HOOK(vkBindBufferMemory, gd_BindBufferMemory, bind_buf);
    MEM_HOOK(vkBindBufferMemory2, gd_BindBufferMemory2, bind_buf2);
#undef MEM_HOOK
}

int vkb_guard_mem_faults(const vkb_srv_table *t)
{
    if (!t || t->id >= MAX_TABLES) return 0;
    vkb_guard *g = __atomic_load_n(&guards[t->id], __ATOMIC_ACQUIRE);
    return g && g->t == t ? __atomic_load_n(&g->mem_crashes, __ATOMIC_RELAXED) : 0;
}

/* The device's contained faults leave the count once its program has let go of it: destroyed, or left as it is (stopped
 * after a fault, a sync-fd export or a compile still in the driver) when its program destroyed it or its instance, or
 * ended. A device left as it is is never destroyed in the driver, so its charge would otherwise stay for the server's
 * life. The exchange makes it once: a later destroy of the same device finds nothing left to give back. why: NULL on the
 * destroy path, else how the device was let go. */
void vkb_guard_device_release(const vkb_srv_table *t, const char *why)
{
    if (!t || !t->is_device || t->id >= MAX_TABLES) return;
    int was = __atomic_exchange_n(&charged[t->id], 0, __ATOMIC_RELAXED);
    if (was <= 0) return;
    int left = __atomic_sub_fetch(&process_crashes, was, __ATOMIC_RELAXED);
    if (why)
        VKB_INFO("device %u left as it is (%s): its %d contained crash(es) no longer count toward the limit of %d (%d from programs "
                 "still running)", t->id, why, was, PROCESS_MAX, left);
    else
        VKB_INFO("device %u gone: its %d contained crash(es) no longer count toward the limit of %d (%d from programs still running)",
                 t->id, was, PROCESS_MAX, left);
}

void vkb_guard_device_destroy(vkb_srv_table *t)
{
    if (t->id >= MAX_TABLES) return;
    if (__atomic_load_n(&test_abort_locked, __ATOMIC_ACQUIRE)) { /* host test: the lock an abort left held (waits for good) */
        VKB_WARN("test: vkDestroyDevice takes the driver lock the abort left held");
        pthread_mutex_lock(&test_abort_lock);
        pthread_mutex_unlock(&test_abort_lock);
    }
    if (test_crash == 9) __atomic_add_fetch(&sj_dev_gen[t->id], 1, __ATOMIC_RELEASE); /* =stackjob: its worker's check */
    vkb_guard_device_release(t, NULL);
    vkb_guard *g = guards[t->id];
    if (!g || g->t != t) return;
    __atomic_store_n(&guards[t->id], NULL, __ATOMIC_RELEASE);
    sp_end(g); /* the stand-in pool's pipelines, module and layout (the device still lives) */
    if (g->built)
        VKB_INFO("device %u: %llu pipelines built, %llu of them found in the pipeline cache (the driver's creation feedback)", t->id,
                 (unsigned long long)g->built, (unsigned long long)g->hits);
    if (g->built) fb_time_line(g, "at the end");
    t->real.vkCreateGraphicsPipelines = g->gfx;
    t->real.vkCreateComputePipelines = g->compute;
    t->real.vkCreateShaderModule = g->module;
    if (mn_destroy_mod[t->id] && mn_destroy_dev[t->id] == t->device) {
        if (t->dt.vkDestroyShaderModule == gd_DestroyShaderModule) t->dt.vkDestroyShaderModule = mn_destroy_mod[t->id];
        if (t->real.vkDestroyShaderModule == gd_DestroyShaderModule) t->real.vkDestroyShaderModule = mn_destroy_mod[t->id];
        if (mn_destroy_layout[t->id]) {
            if (t->dt.vkDestroyPipelineLayout == gd_DestroyPipelineLayout) t->dt.vkDestroyPipelineLayout = mn_destroy_layout[t->id];
            if (t->real.vkDestroyPipelineLayout == gd_DestroyPipelineLayout) t->real.vkDestroyPipelineLayout = mn_destroy_layout[t->id];
        }
        if (mn_destroy_rp[t->id]) {
            if (t->dt.vkDestroyRenderPass == gd_DestroyRenderPass) t->dt.vkDestroyRenderPass = mn_destroy_rp[t->id];
            if (t->real.vkDestroyRenderPass == gd_DestroyRenderPass) t->real.vkDestroyRenderPass = mn_destroy_rp[t->id];
        }
        if (mn_destroy_cache[t->id]) {
            if (t->dt.vkDestroyPipelineCache == gd_DestroyPipelineCache) t->dt.vkDestroyPipelineCache = mn_destroy_cache[t->id];
            if (t->real.vkDestroyPipelineCache == gd_DestroyPipelineCache) t->real.vkDestroyPipelineCache = mn_destroy_cache[t->id];
        }
    }
    if (g->cj_calls) {
        double nc = (double)g->cj_calls;
        VKB_INFO("device %u: compile runners: %llu pipeline call(s), %.1f us each on average beyond the driver's own time (hand-off and "
                 "copy; at most %.0f us): copy %.1f us, runner's wake %.1f us, caller's wake %.1f us each; %llu runner(s) started; driver "
                 "%.2f ms each; %llu call(s) on a slower core than the caller's, %llu on a faster one",
                 t->id, (unsigned long long)g->cj_calls, g->cj_ns_sum / 1e3 / nc, g->cj_ns_max / 1e3, g->cj_prep_ns / 1e3 / nc,
                 g->cj_wake_ns / 1e3 / nc, g->cj_back_ns / 1e3 / nc, (unsigned long long)g->cj_new, g->cj_drv_ns / 1e6 / nc,
                 (unsigned long long)g->cj_slower, (unsigned long long)g->cj_faster);
    }
    if (g->rf_refused)
        VKB_INFO("device %u: refused pipeline creates: %llu graphics by the driver (VK_ERROR_UNKNOWN; %llu not kept: a part not read), "
                 "%llu exact repeats answered again without the driver (within %.0f s of its refusal), %llu stage(s) saved to failed-spv/",
                 t->id, (unsigned long long)g->rf_refused, (unsigned long long)g->rf_unkeyed, (unsigned long long)g->rf_again, RF_KEEP_S,
                 (unsigned long long)g->rf_saved);
    if (g->pcc_tries)
        VKB_INFO("device %u: cache hits on the calling thread: %llu of %llu flagged tries answered there, %.1f us each on the caller; %llu "
                 "slow (over %.0f ms)%s%s", t->id, (unsigned long long)g->pcc_hits, (unsigned long long)g->pcc_tries,
                 g->pcc_ns / 1e3 / (double)g->pcc_tries, (unsigned long long)g->pcc_slow, PCC_SLOW_S * 1e3, g->pcc_why[0] ? "; turned off: " : "",
                 g->pcc_why);
    if (g->serial)
        VKB_INFO("device %u: VKBRIDGE_COMPILE_SERIAL: %llu pipeline create(s) waited for another of the device's, %.1f s in all",
                 t->id, (unsigned long long)g->serial_waits, g->serial_wait_s);
    mn_destroy_dev[t->id] = VK_NULL_HANDLE; /* a late call through a layer's saved wrapper: the clean-up beneath destroys what it misses */
    mod_forget_device(t->id);
#define MEM_UNHOOK(field, fn, save)                                                                  \
    do {                                                                                             \
        if (g->save) {                                                                               \
            if (t->dt.field == (fn)) t->dt.field = g->save;                                         \
            if (t->real.field == (fn)) t->real.field = g->save;                                     \
        }                                                                                            \
    } while (0)
    MEM_UNHOOK(vkAllocateMemory, gd_AllocateMemory, alloc);
    MEM_UNHOOK(vkBindImageMemory, gd_BindImageMemory, bind_img);
    MEM_UNHOOK(vkBindImageMemory2, gd_BindImageMemory2, bind_img2);
    MEM_UNHOOK(vkBindBufferMemory, gd_BindBufferMemory, bind_buf);
    MEM_UNHOOK(vkBindBufferMemory2, gd_BindBufferMemory2, bind_buf2);
    MEM_UNHOOK(vkEndCommandBuffer, gd_EndCommandBuffer, end);
#undef MEM_UNHOOK
    free(g);
}

/* The loss record's 'writes memory' flag for a pipeline's stages (hashes h): each code scanned once (cached by hash), never twice
 * in a compile path. 1 a stage writes, 0 none, -1 a stage's code not kept. */
#define WRITES_SLOTS 4096
static struct { uint64_t h; int8_t w; } writes_cache[WRITES_SLOTS];
int stages_write(const uint64_t *h, uint32_t nh)
{
    int any = 0, unknown = 0;
    for (uint32_t s = 0; s < nh; s++) {
        if (!h[s]) {
            unknown = 1;
            continue;
        }
        uint32_t slot = (uint32_t)(h[s] ^ (h[s] >> 29)) & (WRITES_SLOTS - 1);
        int w;
        pthread_mutex_lock(&watch_lock);
        if (writes_cache[slot].h == h[s]) w = writes_cache[slot].w;
        else {
            code_entry *e = code_find(h[s]);
            w = e && e->code ? spirv_writes(e->code, e->size) : -1;
            if (w >= 0) writes_cache[slot].h = h[s], writes_cache[slot].w = (int8_t)w;
        }
        pthread_mutex_unlock(&watch_lock);
        if (w < 0) {
            static int said;
            if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
                VKB_INFO("loss record: the code of stage h-%016llx is not kept here, its pipelines are not flagged for writes (said once)",
                         (unsigned long long)h[s]);
        }
        if (w == 1) any = 1;
        else if (w < 0) unknown = 1;
    }
    return any ? 1 : unknown ? -1 : 0;
}

/* The compile watchdog's limit for a device's pipeline compiles in seconds (0: none), for server_async.c's late mode:
 * its caller waits this long before it hands back a stand-in. */
/* 1: the device is being destroyed (its compiles fail from now on, not for their shaders' sake): the converters' own build says so
 * instead of 'failed to build' */
int vkb_guard_device_dying(VkDevice device)
{
    vkb_guard *g = find(device);
    return g && g->dying;
}

double vkb_guard_limit_s(VkDevice device)
{
    vkb_guard *g = find(device);
    double l = g ? g->limit : 0;
    return l > 0 ? l : l < 0 ? 0 : timeout_s;
}
