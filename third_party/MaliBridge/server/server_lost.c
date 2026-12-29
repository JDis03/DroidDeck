/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * A lost device stays one program's problem. The one server serves every program; one program's
 * device loss must not reach into the others.
 *
 * Why: a player log (Pixel 9, Mali-G715, driver r54p3, WoW Classic through vkd3d-proton): the game's
 * device was lost (vkWaitForFences -4), the game submitted four more times (each -4), and 19 ms
 * after the fourth the driver's own thread (mali-event-hand: basep_event_thread ->
 * basep_cpu_queue_process -> signal_fence_cb -> device_faults_handler_internal::record_internal)
 * read address 0x101; the server died with Steam, the compositor and everything. a player log (G715
 * Immortalis, r38p1, which has no device-fault recording) took 25 submits after its loss and lived.
 *
 * Two parts, both off the path of a device that works:
 *   1. The latch. A device is taken as lost when a submission (vkQueueSubmit, vkQueueSubmit2,
 *      vkQueueBindSparse) returns VK_ERROR_DEVICE_LOST (the driver refused the work itself), when
 *      the bridge itself says so (server_guard.c, a contained fault in a bind), or when the driver
 *      confirms a lost answer of a fence or semaphore wait: a wait whose -4 the poll right after
 *      repeats is only a suspicion, and the device is latched when a second answer says lost again
 *      - a submission's -4, or a wait's or a fence status's -4 at least CONFIRM_MS and at most
 *      SUSPECT_MS later - with no VK_SUCCESS of a wait, poll or fence status in between; a lost
 *      answer later than SUSPECT_MS is a new suspicion (the clearing VK_SUCCESS may never reach the
 *      server: the client answers finished fences itself). Arm's job-manager drivers end a
 *      timed-out semaphore wait with a -4 that a poll takes back (server_wait.c, the A1 black
 *      screen); a slow one can still say -4 on the first poll and work again after it, and a
 *      wait or fence status that answers VK_SUCCESS after a suspicion clears it (the device ran
 *      work: "said lost, then fine", logged). The app gets the driver's answers as they come,
 *      as without the latch, until the latch is set. From then on, submissions,
 *      waits and fence/semaphore polls on it return VK_ERROR_DEVICE_LOST without reaching the
 *      driver: a lost device runs nothing more, and every new submission is one more fence the
 *      driver's thread signals with an error (the path a player log's driver died on). Vulkan allows
 *      exactly this: once a device is lost, these calls may return VK_ERROR_DEVICE_LOST. Installed
 *      beneath every layer, so the layers' own submissions stop too. A device that works pays one
 *      load of its flag per call. VKBRIDGE_LOST_LATCH=0 turns it off (the A/B).
 *   2. A driver thread that faults after a loss. A SIGSEGV or SIGBUS on one of the driver's own
 *      threads (named "mali-..."; never one of the server's) with the pc in Arm's driver, while a
 *      device is latched lost: the thread is stopped for good inside the crash handler instead of
 *      taking the process down (on_crash, server_main.c). Arm's driver runs an event thread per
 *      GPU context (each VkDevice its own), so what stops is the lost device's event handling;
 *      whatever lock that thread held stays held, so the lost device (every device latched lost at
 *      that moment) is "stopped" as a whole: the server refuses every further request on it
 *      without reaching the driver (the client takes the refusal as a lost device), and it is never
 *      destroyed or freed - its process's exit leaves it, and its instance, as they are, as a
 *      sync-fd export still blocked in the driver already does. The memory it holds stays until
 *      the session ends. If the driver's event thread was not the device's own after all, other
 *      programs' waits stop finishing: a watchdog sees calls in the driver and none finishing for
 *      STALL_S and lets the stopped thread go on to die exactly as before (debuggerd's tombstone
 *      of its own fault). At most PARK_MAX threads; past that, as before. VKBRIDGE_NO_CRASH_GUARD=1
 *      or VKBRIDGE_LOST_PARK=0 turns it off.
 *      With no device latched, a device whose one lost answer nothing has confirmed or taken back yet (part 1's suspicion, at most
 *      SUSPECT_PARK_MS old) counts as the lost one: a player log (Mali-G57) had one lost answer of a semaphore wait, then
 *      "mali-cmar-backe" read a wild address 5 s later while the program still waited, and every program died with the server.
 *      A suspicion a VK_SUCCESS took back does not count: the server dies of that fault as before.
 *   3. The driver's event thread faulting with NO device lost (Mali-G925 r49p1 player logs, three games on three devices:
 *      after a GPU fault or a 5-s submit stall, thread "mali-event-hand" read address 0x0 in libGLES_mali.so, no Vulkan
 *      call on it; that driver keeps the loss to itself, so part 2 never applied and every program died). At each
 *      vkCreateDevice on Arm's driver the process's "mali-event-hand" threads are listed before and after the driver's
 *      call (one create at a time, under a lock), and the new ones are noted as that device's and its program's. The map is
 *      trusted only while every live event thread is one a create started: a create that missed the lock (2 s) makes the
 *      window's holder note nothing, and an event thread found that no create started turns this part off for the session. A
 *      SIGSEGV/SIGBUS on such a noted thread (pc in the driver, no request on it) stops every device of THAT program
 *      (refused, never destroyed), parks the thread as part 2 does, and the watchdog thread ends that program's session
 *      (vkb_srv_end_proc: its connections closed, it sees the server gone and exits). Steam, the compositor and the overlay
 *      keep their devices and the server; if a thread of that program stays in the driver (waiting on what the stopped
 *      thread would signal) its stopped devices' memory is given back END_STUCK_S after the end anyway. The release rule is
 *      part 2's with a shorter limit (EV_STALL_S): if the thread was every device's after all, calls stop coming back and
 *      it dies of its fault as before. This part runs first for an event thread, whether or not a device is lost. A thread
 *      not noted: as before, with a line saying so. Cost on a device that
 *      works: two listings of /proc/self/task per vkCreateDevice on Arm's driver; nothing per call. VKBRIDGE_EVENT_PARK=0
 *      (or either switch above) turns it off.
 *
 * Imitation (host tests), VKBRIDGE_TEST_LOST=<n>[:after|:loss]: beneath the latch, the n-th
 * submission of a device of the program VKBRIDGE_TEST_LOST_COMM names (default lost_check) and every call the latch covers after it return VK_ERROR_DEVICE_LOST
 * (an imitated loss). ":after": every submission that reaches the imitated lost device after the
 * loss starts a thread named "mali-event-hand" that faults inside the real driver (a driver
 * query writing through address 0x101), as a player log's driver did on the submissions after its loss.
 * ":loss": that thread starts at the loss itself, where the latch cannot help.
 * ":blip": the n-th FENCE WAIT answers -4 and so does the poll right after it, then the driver
 * answers as it is (the device is fine): a slow job-manager driver's transient; ":blip:again": the
 * next fence wait does it once more. ":stop" (with the memory-fault watchdog, server_guard.c): a
 * device that watchdog stops has its "mali-event-hand" thread fault right after, and while that
 * thread is parked every fence wait hangs in the imitated driver (the driver needed the thread);
 * VKBRIDGE_TEST_PARK_STALL_S shortens the release's STALL_S. ":wait": the device
 * is lost from the n-th fence wait on (waits, polls and submissions answer -4). ":wait:evt": as
 * ":wait", and every submission that reaches the lost device starts the faulting "mali-event-hand"
 * thread, as ":after" does: a player log's own order (the loss first answered by vkWaitForFences, then the
 * game's submissions answered -4, then the driver's event thread faulted).
 * VKBRIDGE_TEST_EVTHREAD=<n>[:shared] (host tests, the event threads' own imitation, no loss at all): each vkCreateDevice of
 * the program VKBRIDGE_TEST_LOST_COMM names starts, inside the driver's call, a thread named "mali-event-hand" that waits;
 * that device's n-th submission makes it fault inside the real driver (a driver query writing through address 0x101), with
 * no lost answer anywhere (Mali-G925 r49p1 player logs: the driver keeps the loss to itself, then its event thread reads
 * address 0x0). ":shared": while such a thread is stopped every fence wait hangs in the driver (the thread was every
 * device's after all). ":hang": the submission that sets off the fault never comes back while the thread is stopped (a
 * program's call in the driver waiting on what that thread would signal). ":stray": one more "mali-event-hand" thread
 * starts outside any vkCreateDevice (the driver started one inside another call).
 * ":destroy" (with any of the above): the imitated driver's vkDestroyDevice of a device the imitation lost faults (a write
 * through address 0x101), as Arm's driver did on a Mali-G2-Ultra when the server destroyed a lost device its program had
 * left at its exit (a player log: SIGSEGV in libGLES_mali.so under vkDestroyDevice, the one server with every program).
 * ":destroyabort": that vkDestroyDevice aborts instead (a player log, Mali-G2-Ultra-NX: 'Scudo ERROR: invalid chunk state
 * when deallocating' under the driver's vkDestroyDevice of a lost device: signal 6, which the crash guard does not contain).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "vkb_lostlog.h"

#include <dlfcn.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PARK_MAX 4
#define STALL_S 30
#define EV_STALL_S 10   /* part 3's parks only: healthy calls come back in ms; a shared thread freezes everyone at most this long */
#define END_STUCK_S 5   /* part 3: an ended program still in the driver this long has its memory given back anyway */
#define CONFIRM_MS 100 /* a wait's lost answer is confirmed by another this much later (not the same burst of polls) */
#define SUSPECT_MS 2000 /* ... and no later than this: an older suspicion nothing confirmed is dropped, the next lost answer is a new one */
#define SUSPECT_PARK_MS 30000 /* a driver thread's fault this long after a lost answer nothing confirmed or took back is that device's */
#define ASYNC_SAY_S 10  /* a lost device's asynchronous lost answers: one count line at most this often */

typedef struct lost_dev {
    vkb_srv_table *t;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkQueueBindSparse sparse;
    PFN_vkWaitForFences wait_fences;
    PFN_vkWaitSemaphores wait_sems;
    PFN_vkGetFenceStatus fence_status;
    PFN_vkGetSemaphoreCounterValue sem_value;
    PFN_vkDeviceWaitIdle device_idle;
    PFN_vkQueueWaitIdle queue_idle;
    PFN_vkCreateSemaphore create_sem; /* the loss record notes which semaphores are timelines (the hang record reads only those) */
    /* the fault record notes which images a command buffer writes (server_lostlog.c) */
    PFN_vkCreateImage create_image;
    PFN_vkCreateImageView create_view;
    PFN_vkCreateFramebuffer create_fb;
    /* a lost device's new objects (newobj_*): what they wrap */
    PFN_vkCreateCommandPool n_cmdpool;
    PFN_vkAllocateCommandBuffers n_cbs;
    PFN_vkCreateDescriptorPool n_descpool;
    PFN_vkAllocateDescriptorSets n_sets;
    PFN_vkCreateBuffer n_buffer;
    PFN_vkCreateImage n_image;
    PFN_vkAllocateMemory n_memory;
    unsigned long refused; /* new objects refused after the latch */
    /* the imitation's (host tests): what it wraps */
    PFN_vkQueueSubmit i_submit;
    PFN_vkQueueSubmit2 i_submit2;
    PFN_vkWaitForFences i_wait_fences;
    PFN_vkWaitSemaphores i_wait_sems;
    PFN_vkGetFenceStatus i_fence_status;
    /* the event threads' imitation (VKBRIDGE_TEST_EVTHREAD): what it wraps, the device's submissions so far */
    PFN_vkQueueSubmit e_submit;
    PFN_vkQueueSubmit2 e_submit2;
    PFN_vkWaitForFences e_wait_fences;
    uint32_t e_submits;
    volatile int lost;    /* latched */
    uint64_t suspect_ns;  /* a wait's lost answer not confirmed yet: when (0: none) */
    unsigned long blips;  /* suspicions a VK_SUCCESS took back */
    unsigned long stale;  /* suspicions dropped for age (SUSPECT_MS) */
    char why_buf[160];    /* a confirmed suspicion's reason (written once, before the latch) */
    int confirming;
    volatile int stopped; /* a driver thread stopped while it was lost: never touched again */
    uint32_t imi_submits, imi_waits;
    volatile int imi_lost;
    volatile int imi_blip; /* VKBRIDGE_TEST_LOST=<n>:blip: lost answers left before the driver's own again */
    const char *why;
    /* asynchronous calls answered VK_ERROR_DEVICE_LOST after the latch (vkb_lost_async): counted, not logged each */
    unsigned long async_n, async_cmd[4]; /* in all; by kind: vkQueueSubmit, vkQueueSubmit2, vkEndCommandBuffer, other */
    unsigned long async_said;            /* async_n at the last line */
    uint64_t async_said_ns;              /* when that line was written (0: none yet) */
    vkb_ll *ll;                          /* what it was given: the loss record (server_lostlog.c; NULL: off) */
} lost_dev;

static lost_dev *devs[VKB_MAX_TABLES];
/* calls on a command buffer carry no device: the current table's, else the first device's (one driver in the server) */
static PFN_vkCmdBeginRenderPass g_begin_rp;
static PFN_vkCmdBeginRenderPass2 g_begin_rp2;
static PFN_vkCmdBeginRendering g_begin_r;
static uint32_t devs_top; /* one past the highest id recorded: what a scan by handle covers */
static int latch_off = -1, park_off = -1;
static int imi_at = -1, imi_mode, imi_evt; /* imi_evt: ":wait:evt" */ /* VKBRIDGE_TEST_LOST: the n-th submission; 1 :after, 2 :loss; the n-th fence wait: 3 :blip, 4 :wait; 5 :stop */
static int imi_again; /* ":blip:again": the next fence wait blips again */
static int imi_destroy; /* ":destroy": vkDestroyDevice of an imitated lost device faults (1), ":destroyabort": aborts (2) */
static int imi_cmar; /* ":cmar" with :wait or :blip: after that lost answer a driver thread of another name ("mali-cmar-backe") faults */
static int imi_hang; /* ":hang": while a driver thread is stopped every other fence wait hangs in the driver, as with :stop */
static int imi_abort; /* ":abort": the imitated driver thread aborts as FORTIFY does on a destroyed mutex instead of faulting */
static PFN_vkDestroyDevice imi_destroy_next; /* the driver's (one driver in the server) */
static VkDevice imi_lost_devs[16]; /* devices the imitation lost: their vkDestroyDevice faults with :destroy */
static int evimi_at = -1, evimi_shared, evimi_hang, evimi_stray; /* VKBRIDGE_TEST_EVTHREAD: the n-th submission; :shared */
static int stall_s = STALL_S; /* VKBRIDGE_TEST_PARK_STALL_S (host tests) */
static int suspect_park_ms = SUSPECT_PARK_MS; /* VKBRIDGE_TEST_SUSPECT_PARK_MS (host tests) */
static volatile int lost_count, stopped_count, parked_threads;
static volatile int park_release; /* the watchdog lets the stopped threads die as before */
static volatile long progress, in_flight;
/* part 3: the driver's event threads by device (vkb_lost_evmap_*); read in the crash handler, so plain atomics */
#define EVMAP_MAX 64
typedef struct ev_ent {
    int tid;      /* 0: free */
    uint32_t id;  /* its device */
    int pid;      /* its device's program */
} ev_ent;
static ev_ent evmap[EVMAP_MAX];
static int evpark_off = -1;
static pthread_mutex_t evmap_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int end_pids[PARK_MAX]; /* programs whose event thread was stopped: the watchdog ends their sessions */
static volatile int ev_parked;           /* part 3's parks among parked_threads (its shorter limit applies when all are) */
static volatile int ev_broken;           /* an event thread no create started was seen: the map is not trusted (part 3 off) */
static volatile unsigned ev_unl_gen;     /* creates that missed the window's lock */
static volatile int ev_unl_active;       /* ... and are in the driver now */

/* VKBRIDGE_LOST_NEWOBJ (default on with the latch, =0 off): a device latched lost gets no new driver objects. Player logs (three
 * Mali-G2-Ultra-NX phones): Steam's steamwebhelper device was lost, and the program went on making per-frame command pools, command
 * buffers, descriptor pools and buffers on it (~200 a second, none freed: its fences never finished): 40-90 s later 13,109 / 16,089
 * live command pools and up to 8,244 descriptor pools, the server's heap 7-9 GB and 65,642 memory mappings, and Arm's driver aborted
 * the server (every program) inside the next vkAllocateCommandBuffers. Now such a call answers VK_ERROR_OUT_OF_HOST_MEMORY (a result
 * every one of them may return) without reaching the driver; destroys and frees go through. */
static int newobj_off = -1;

static void env_once(void)
{
    if (latch_off >= 0) return;
    const char *s = vkb_srv_env_global("VKBRIDGE_LOST_LATCH");
    latch_off = s && *s == '0';
    s = vkb_srv_env_global("VKBRIDGE_LOST_PARK");
    const char *g = vkb_srv_env_global("VKBRIDGE_NO_CRASH_GUARD");
    park_off = (s && *s == '0') || (g && *g && *g != '0');
    s = vkb_srv_env_global("VKBRIDGE_EVENT_PARK");
    evpark_off = park_off || (s && *s == '0');
    s = getenv("VKBRIDGE_TEST_LOST");
    if (s && *s) {
        imi_at = atoi(s);
        imi_mode = strstr(s, ":after") ? 1 : strstr(s, ":loss") ? 2 : strstr(s, ":blip") ? 3 : strstr(s, ":wait") ? 4 : strstr(s, ":stop") ? 5 : 0;
        imi_evt = imi_mode == 4 && strstr(s, ":evt") != NULL;
        imi_again = imi_mode == 3 && strstr(s, ":again") != NULL;
        imi_destroy = strstr(s, ":destroyabort") ? 2 : strstr(s, ":destroy") ? 1 : 0;
        imi_abort = strstr(s, ":abort") != NULL;
        imi_cmar = (imi_mode == 3 || imi_mode == 4) && strstr(s, ":cmar") != NULL;
        imi_hang = strstr(s, ":hang") != NULL;
        if (imi_abort) VKB_WARN("VKBRIDGE_TEST_LOST=%s: the imitated driver thread aborts (FORTIFY, a destroyed mutex) instead of faulting", s);
        if (imi_destroy)
            VKB_WARN("VKBRIDGE_TEST_LOST=%s: the driver's vkDestroyDevice of a device the imitation lost %s (imitated)", s,
                     imi_destroy == 2 ? "aborts" : "faults");
        if (imi_mode == 5)
            VKB_WARN("VKBRIDGE_TEST_LOST=%s: a device the memory-fault watchdog stops has its driver event thread fault after the "
                     "stop, and while it is stopped every fence wait hangs in the driver (imitated)", s);
        else if (imi_mode >= 3)
            VKB_WARN("VKBRIDGE_TEST_LOST=%s: a client device's fence wait %d answers VK_ERROR_DEVICE_LOST %s (imitated)", s, imi_at,
                     imi_mode == 3 ? "with its poll, then the device works again" : "and loses it");
        else
            VKB_WARN("VKBRIDGE_TEST_LOST=%s: a client device's submission %d loses it (imitated)", s, imi_at);
    }
    s = getenv("VKBRIDGE_TEST_EVTHREAD");
    if (s && *s) {
        evimi_at = atoi(s);
        evimi_shared = strstr(s, ":shared") != NULL;
        evimi_hang = strstr(s, ":hang") != NULL;
        evimi_stray = strstr(s, ":stray") != NULL;
        VKB_WARN("VKBRIDGE_TEST_EVTHREAD=%s: a client device's vkCreateDevice starts an imitated driver event thread; its submission %d "
                 "makes that thread fault, no device lost%s (imitated)", s, evimi_at,
                 evimi_shared ? "; while it is stopped every fence wait hangs in the driver" : "");
    }
    s = getenv("VKBRIDGE_TEST_PARK_STALL_S");
    if (s && atoi(s) > 0) stall_s = atoi(s);
    s = getenv("VKBRIDGE_TEST_SUSPECT_PARK_MS");
    if (s && atoi(s) > 0) suspect_park_ms = atoi(s);
    if (latch_off) VKB_INFO("lost devices: the latch is off (VKBRIDGE_LOST_LATCH=0)");
    s = vkb_srv_env_global("VKBRIDGE_LOST_NEWOBJ");
    newobj_off = latch_off || (s && *s == '0');
}

static lost_dev *dev_of_table(vkb_srv_table *t)
{
    return t && t->id < VKB_MAX_TABLES ? devs[t->id] : NULL;
}

/* The call's device: the current table's, else by handle (a server thread on another device's
 * behalf). */
static lost_dev *dev_of(VkDevice d)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (l && (!d || l->t->device == d)) return l;
    uint32_t top = __atomic_load_n(&devs_top, __ATOMIC_ACQUIRE);
    for (uint32_t i = 1; d && i < top; i++) {
        lost_dev *x = __atomic_load_n(&devs[i], __ATOMIC_ACQUIRE);
        if (x && x->t->device == d) return x;
    }
    return NULL;
}

static void *watch_main(void *arg);
static void imi_fault(lost_dev *l);
static void imi_note_lost(lost_dev *l);
static void async_counts(const lost_dev *l, char *out, size_t cap);

/* The watchdog of a stopped driver thread (vkb_lost_fault): started with the first lost device, by the
 * latch or by a stop (vkb_lost_stop), so that a thread parked after either can be released; never from
 * the crash handler. */
static void watch_start(void)
{
    static int watching;
    pthread_t th;
    if (!park_off && !__atomic_exchange_n(&watching, 1, __ATOMIC_ACQ_REL) && pthread_create(&th, NULL, watch_main, NULL) == 0)
        pthread_detach(th);
}

/* driver_said: the driver's own answer said lost (a submission's, a confirmed wait's): the loss record asks it for its
 * fault report; 0: the bridge took the device as lost (a contained fault), the driver is not asked */
static void latch(lost_dev *l, const char *why, int driver_said)
{
    if (!l || latch_off || __atomic_exchange_n(&l->lost, 1, __ATOMIC_ACQ_REL)) return;
    l->why = why;
    __atomic_add_fetch(&lost_count, 1, __ATOMIC_RELAXED);
    watch_start();
    VKB_ERR("device %u (pid %d) is lost (%s): its submissions and waits now answer VK_ERROR_DEVICE_LOST without reaching the "
            "driver; the other programs go on", l->t->id, l->t->proc ? l->t->proc->pid : 0, why);
    vkb_ll_lost(l->ll, why, driver_said); /* on a thread of its own */
}

void vkb_lost_mark(vkb_srv_table *t, const char *why)
{
    env_once();
    latch(dev_of_table(t), why, 0);
}

/* server_conn.c vkb_srv_end_proc (the memory-fault stall watchdog, server_guard.c): the device is
 * taken as lost and stopped - its requests are refused and it is never destroyed - because a
 * thread of its program is stuck in the driver behind a lock a contained fault left held. */
void vkb_lost_stop(vkb_srv_table *t, const char *why)
{
    env_once();
    lost_dev *l = dev_of_table(t);
    if (!l) return;
    if (!__atomic_exchange_n(&l->lost, 1, __ATOMIC_ACQ_REL)) {
        l->why = why;
        __atomic_add_fetch(&lost_count, 1, __ATOMIC_RELAXED);
        vkb_ll_lost(l->ll, why, 0); /* stopped: what it was given, the driver not asked */
    }
    /* a lost device now counts (vkb_lost_fault parks a driver thread's fault): its release must be able to come
     * (test11 audit P2: an A2 stop alone never started it, and a parked thread the driver needed froze every program) */
    watch_start();
    if (!__atomic_exchange_n(&l->stopped, 1, __ATOMIC_ACQ_REL)) __atomic_add_fetch(&stopped_count, 1, __ATOMIC_RELAXED);
    if (imi_mode == 5) imi_fault(l); /* host tests: the stopped device's driver event thread faults after the stop */
}

int vkb_lost_is(const vkb_srv_table *t)
{
    /* also from the pipeline cache's saver thread (server_pcache.c); relaxed: the same plain load as before on the hot path */
    lost_dev *l = t && t->id < VKB_MAX_TABLES ? __atomic_load_n(&devs[t->id], __ATOMIC_RELAXED) : NULL;
    return l && __atomic_load_n(&l->lost, __ATOMIC_RELAXED);
}

/* The time of the device's last driver GPU fault line (server_lostlog.c's fault reader; 0: none, or the loss records off) and
 * its burst count: for the stuck-timeline lines (server_wait.c). A plain racy read of two counters. */
uint64_t vkb_lost_fault_last_ns(const vkb_srv_table *t, uint32_t *bursts)
{
    lost_dev *l = t && t->id < VKB_MAX_TABLES ? __atomic_load_n(&devs[t->id], __ATOMIC_ACQUIRE) : NULL;
    vkb_ll *ll = l ? l->ll : NULL;
    if (bursts) *bursts = ll ? __atomic_load_n(&ll->fe_bursts, __ATOMIC_RELAXED) : 0;
    return ll ? __atomic_load_n(&ll->fe_last_ns, __ATOMIC_RELAXED) : 0;
}

int vkb_lost_stopped(const vkb_srv_table *t)
{
    if (!t || !__atomic_load_n(&stopped_count, __ATOMIC_RELAXED)) return 0;
    if (!t->is_device) {
        /* an instance with a stopped device: left as it is too */
        for (uint32_t i = 1; i < __atomic_load_n(&devs_top, __ATOMIC_ACQUIRE); i++) {
            lost_dev *x = __atomic_load_n(&devs[i], __ATOMIC_ACQUIRE);
            if (x && __atomic_load_n(&x->stopped, __ATOMIC_RELAXED) && x->t->parent == t) return 1;
        }
        return 0;
    }
    lost_dev *l = t->id < VKB_MAX_TABLES ? devs[t->id] : NULL;
    return l && __atomic_load_n(&l->stopped, __ATOMIC_RELAXED);
}

/* After a stop, the watchdog's view of the driver: calls in it and calls coming back. */
static inline int counting(void)
{
    return __atomic_load_n(&parked_threads, __ATOMIC_RELAXED) != 0;
}
#define ENTER() int cnt_ = counting(); if (cnt_) __atomic_add_fetch(&in_flight, 1, __ATOMIC_RELAXED)
#define LEAVE() if (cnt_) { __atomic_sub_fetch(&in_flight, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&progress, 1, __ATOMIC_RELAXED); }

static int is_lost(const lost_dev *l)
{
    return __atomic_load_n(&l->lost, __ATOMIC_RELAXED);
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* A wait's (or a fence status's) lost answer, repeated by the driver: the first is a suspicion,
 * one CONFIRM_MS or more after it with no VK_SUCCESS between latches the device. */
static void suspect(lost_dev *l, const char *what)
{
    if (latch_off) return;
    uint64_t now = mono_ns(), was = __atomic_load_n(&l->suspect_ns, __ATOMIC_ACQUIRE);
    if (!was) {
        if (__atomic_compare_exchange_n(&l->suspect_ns, &was, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && (vkb_ll_said(l->ll, what), 1))
            VKB_WARN("device %u (pid %d): %s answered VK_ERROR_DEVICE_LOST, and so did a poll right after: not taken as lost "
                     "until the driver says so again (a job-manager driver's timed-out wait can work again after it)",
                     l->t->id, l->t->proc ? l->t->proc->pid : 0, what);
        watch_start(); /* a driver thread's fault may be taken as this device's: its release must be able to come */
        return;
    }
    if (now - was < (uint64_t)CONFIRM_MS * 1000000ull) return; /* the same burst of polls */
    if (now - was > (uint64_t)SUSPECT_MS * 1000000ull) {
        /* too old to confirm: nothing said lost for SUSPECT_MS, and a VK_SUCCESS that would have taken it back may
         * never reach the server (the client answers finished fences itself). A job-manager driver's transients
         * (wait -4, poll -4, then it works) must not add up into a latch (test11 audit P3). */
        if (__atomic_compare_exchange_n(&l->suspect_ns, &was, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            unsigned long n = __atomic_add_fetch(&l->stale, 1, __ATOMIC_RELAXED);
            if (n <= 3 || n % 100 == 0)
                VKB_WARN("device %u (pid %d): %s answered VK_ERROR_DEVICE_LOST again %.1f s after a lost answer nothing confirmed "
                         "within %d ms: a new suspicion, not taken as lost (%lu time(s))", l->t->id, l->t->proc ? l->t->proc->pid : 0,
                         what, (now - was) / 1e9, SUSPECT_MS, n);
        }
        return;
    }
    if (__atomic_exchange_n(&l->confirming, 1, __ATOMIC_ACQ_REL)) return; /* another thread confirms it now */
    if (!is_lost(l)) {
        snprintf(l->why_buf, sizeof(l->why_buf), "%s answered VK_ERROR_DEVICE_LOST again %.0f ms after the first lost answer", what,
                 (now - was) / 1e6);
        latch(l, l->why_buf, 1);
    }
    __atomic_store_n(&l->confirming, 0, __ATOMIC_RELEASE);
}

/* A wait, poll or fence status that answered VK_SUCCESS: the device ran work; a suspicion is taken back. */
static inline void fine(lost_dev *l)
{
    if (__builtin_expect(!__atomic_load_n(&l->suspect_ns, __ATOMIC_RELAXED), 1)) return;
    if (!__atomic_exchange_n(&l->suspect_ns, 0, __ATOMIC_ACQ_REL)) return;
    vkb_ll_unsaid(l->ll);
    unsigned long n = __atomic_add_fetch(&l->blips, 1, __ATOMIC_RELAXED);
    if (n <= 3 || n % 100 == 0)
        VKB_INFO("device %u (pid %d): said lost, then finished work: not lost (%lu time(s))", l->t->id,
                 l->t->proc ? l->t->proc->pid : 0, n);
}

/* ------------------------------------------------------------------ the latch */

static VKAPI_ATTR VkResult VKAPI_CALL lo_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    vkb_ll_sub *rec = l->ll ? vkb_ll_submit(l->ll, 0, q, n, si, f) : NULL; /* the loss record's ring: stores only */
    ENTER();
    VkResult r = l->submit(q, n, si, f);
    LEAVE();
    vkb_ll_answer(l->ll, rec, r);
    if (r == VK_ERROR_DEVICE_LOST) latch(l, "vkQueueSubmit returned VK_ERROR_DEVICE_LOST", 1);
    vkb_ll_after_submit(l->ll); /* host tests: an imitated driver fault line */
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    vkb_ll_sub *rec = l->ll ? vkb_ll_submit(l->ll, 1, q, n, si, f) : NULL; /* the loss record's ring: stores only */
    ENTER();
    VkResult r = l->submit2(q, n, si, f);
    LEAVE();
    vkb_ll_answer(l->ll, rec, r);
    if (r == VK_ERROR_DEVICE_LOST) latch(l, "vkQueueSubmit2 returned VK_ERROR_DEVICE_LOST", 1);
    vkb_ll_after_submit(l->ll); /* host tests: an imitated driver fault line */
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_QueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo *bi, VkFence f)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    vkb_ll_sub *rec = l->ll ? vkb_ll_submit(l->ll, 2, q, n, bi, f) : NULL; /* the loss record's ring: stores only */
    ENTER();
    VkResult r = l->sparse(q, n, bi, f);
    LEAVE();
    vkb_ll_answer(l->ll, rec, r);
    if (r == VK_ERROR_DEVICE_LOST) latch(l, "vkQueueBindSparse returned VK_ERROR_DEVICE_LOST", 1);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_WaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout)
{
    lost_dev *l = dev_of(d);
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    ENTER();
    VkResult r = l->wait_fences(d, n, f, all, timeout);
    LEAVE();
    /* lost for real when the fence's status says so too */
    if (r == VK_SUCCESS) {
        fine(l);
        if (l->ll) vkb_ll_fences_done(l->ll, n, f, all);
    }
    else if (r == VK_ERROR_DEVICE_LOST && n && f && l->fence_status && l->fence_status(d, f[0]) == VK_ERROR_DEVICE_LOST)
        suspect(l, "vkWaitForFences");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
    lost_dev *l = dev_of(d);
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    ENTER();
    VkResult r = l->wait_sems(d, wi, timeout);
    LEAVE();
    /* Arm's job-manager drivers end a timed-out wait with -4 that a poll takes back (server_wait.c) */
    if (r == VK_SUCCESS) {
        fine(l);
        if (l->ll) vkb_ll_sems_done(l->ll, wi);
    } else if (r == VK_ERROR_DEVICE_LOST && wi && l->wait_sems(d, wi, 0) == VK_ERROR_DEVICE_LOST)
        suspect(l, "vkWaitSemaphores");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_CreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a,
                                                       VkSemaphore *s)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->create_sem) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = l->create_sem(d, ci, a, s);
    if (r == VK_SUCCESS && s && l->ll) {
        int tl = 0;
        for (const VkBaseInStructure *b = ci ? ci->pNext : NULL; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO)
                tl = ((const VkSemaphoreTypeCreateInfo *)b)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
        vkb_ll_sem_made(*s, tl);
    }
    return r;
}

/* a new object on a device latched lost: refused (counted; one line per device, then at powers of two from 1024) */
static int newobj_refused(lost_dev *l, const char *call)
{
    if (!l || newobj_off > 0 || !is_lost(l)) return 0;
    unsigned long n = __atomic_add_fetch(&l->refused, 1, __ATOMIC_RELAXED);
    if (n == 1 || (n >= 1024 && !(n & (n - 1))))
        VKB_WARN("device %u (pid %d%s%s) is lost: its new objects are refused without the driver (VK_ERROR_OUT_OF_HOST_MEMORY), %lu so far "
                 "(%s%s); a lost device's program that keeps making them would fill the server's memory mappings (VKBRIDGE_LOST_NEWOBJ=0: "
                 "as before)", l->t->id, l->t->proc ? l->t->proc->pid : 0, l->t->proc ? ", " : "", l->t->proc ? l->t->proc->comm : "", n,
                 n == 1 ? "first: " : "last: ", call);
    return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL no_CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a,
                                                           VkCommandPool *p)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->n_cmdpool) return VK_ERROR_INITIALIZATION_FAILED;
    if (newobj_refused(l, "vkCreateCommandPool")) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return l->n_cmdpool(d, ci, a, p);
}
static VKAPI_ATTR VkResult VKAPI_CALL no_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *cb)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->n_cbs) return VK_ERROR_INITIALIZATION_FAILED;
    if (newobj_refused(l, "vkAllocateCommandBuffers")) {
        for (uint32_t i = 0; ai && cb && i < ai->commandBufferCount; i++) cb[i] = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return l->n_cbs(d, ai, cb);
}
static VKAPI_ATTR VkResult VKAPI_CALL no_CreateDescriptorPool(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a,
                                                              VkDescriptorPool *p)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->n_descpool) return VK_ERROR_INITIALIZATION_FAILED;
    if (newobj_refused(l, "vkCreateDescriptorPool")) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return l->n_descpool(d, ci, a, p);
}
static VKAPI_ATTR VkResult VKAPI_CALL no_AllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *s)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->n_sets) return VK_ERROR_INITIALIZATION_FAILED;
    if (newobj_refused(l, "vkAllocateDescriptorSets")) {
        for (uint32_t i = 0; ai && s && i < ai->descriptorSetCount; i++) s[i] = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return l->n_sets(d, ai, s);
}
static VKAPI_ATTR VkResult VKAPI_CALL no_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *b)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->n_buffer) return VK_ERROR_INITIALIZATION_FAILED;
    if (newobj_refused(l, "vkCreateBuffer")) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return l->n_buffer(d, ci, a, b);
}
static VKAPI_ATTR VkResult VKAPI_CALL no_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *im)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->n_image) return VK_ERROR_INITIALIZATION_FAILED;
    if (newobj_refused(l, "vkCreateImage")) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return l->n_image(d, ci, a, im);
}
static VKAPI_ATTR VkResult VKAPI_CALL no_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a,
                                                        VkDeviceMemory *m)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->n_memory) return VK_ERROR_INITIALIZATION_FAILED;
    if (newobj_refused(l, "vkAllocateMemory")) return VK_ERROR_OUT_OF_HOST_MEMORY;
    return l->n_memory(d, ai, a, m);
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *im)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->create_image) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = l->create_image(d, ci, a, im);
    if (r == VK_SUCCESS && im) vkb_ll_image_made(*im, ci);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                         VkImageView *v)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->create_view) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = l->create_view(d, ci, a, v);
    if (r == VK_SUCCESS && v && ci) vkb_ll_view_made(*v, ci->image, ci->format);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_CreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *a,
                                                           VkFramebuffer *fb)
{
    lost_dev *l = dev_of(d);
    if (!l || !l->create_fb) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = l->create_fb(d, ci, a, fb);
    if (r == VK_SUCCESS && fb) vkb_ll_fb_made(*fb, ci);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL lo_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents sc)
{
    vkb_ll_render_pass(cb, bi);
    g_begin_rp(cb, bi, sc);
}

static VKAPI_ATTR void VKAPI_CALL lo_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, const VkSubpassBeginInfo *sbi)
{
    vkb_ll_render_pass(cb, bi);
    g_begin_rp2(cb, bi, sbi);
}

static VKAPI_ATTR void VKAPI_CALL lo_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    vkb_ll_rendering(cb, ri);
    g_begin_r(cb, ri);
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_GetFenceStatus(VkDevice d, VkFence f)
{
    lost_dev *l = dev_of(d);
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    VkResult r = l->fence_status(d, f);
    if (r == VK_SUCCESS) {
        fine(l);
        if (l->ll) vkb_ll_fences_done(l->ll, 1, &f, VK_TRUE);
    }
    /* a fence status's -4 only confirms a wait's: a poll loop alone never latches on its first answer */
    else if (r == VK_ERROR_DEVICE_LOST && __atomic_load_n(&l->suspect_ns, __ATOMIC_RELAXED)) suspect(l, "vkGetFenceStatus");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_GetSemaphoreCounterValue(VkDevice d, VkSemaphore s, uint64_t *v)
{
    lost_dev *l = dev_of(d);
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    return l->sem_value(d, s, v);
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_DeviceWaitIdle(VkDevice d)
{
    lost_dev *l = dev_of(d);
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    ENTER();
    VkResult r = l->device_idle(d);
    LEAVE();
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lo_QueueWaitIdle(VkQueue q)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (is_lost(l)) return VK_ERROR_DEVICE_LOST;
    ENTER();
    VkResult r = l->queue_idle(q);
    LEAVE();
    return r;
}

/* ------------------------------------------------------------------ the imitation (host tests) */

typedef struct imi_fault_arg {
    PFN_vkGetPhysicalDeviceQueueFamilyProperties query;
    VkPhysicalDevice pd;
} imi_fault_arg;

static void *imi_fault_main(void *arg)
{
    imi_fault_arg a = *(imi_fault_arg *)arg;
    free(arg);
    prctl(PR_SET_NAME, "mali-event-hand", 0, 0, 0);
    struct timespec ts = {0, 50000000}; /* a player log's came 111 ms after the loss, 19 ms after the last submission */
    nanosleep(&ts, NULL);
    if (imi_abort) { /* the stand-in driver library (VKBRIDGE_TEST_FAKE_DRIVER, tests/fakemali_drv.c) sets bionic's message and aborts */
        const char *path = getenv("VKBRIDGE_TEST_FAKE_DRIVER");
        void *h = path && *path ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL;
        void (*f)(void) = h ? (void (*)(void))dlsym(h, "fm_fortify_destroyed_mutex") : NULL;
        VKB_WARN("VKBRIDGE_TEST_LOST: the imitated driver's event thread aborts (FORTIFY, a destroyed mutex)%s", f ? "" : ": no stand-in driver, plain abort");
        if (f) f();
        abort();
    }
    VKB_WARN("VKBRIDGE_TEST_LOST: the imitated driver's event thread faults inside the driver");
    /* a driver query writing its count through address 0x101: the fault is inside the driver */
    a.query(a.pd, (uint32_t *)(uintptr_t)0x101, NULL);
    return NULL;
}

static void imi_fault(lost_dev *l)
{
    imi_fault_arg *a = malloc(sizeof(*a));
    if (!a) return;
    a->query = l->t->parent ? l->t->parent->real.vkGetPhysicalDeviceQueueFamilyProperties : NULL;
    if (!a->query) {
        free(a);
        return;
    }
    a->pd = l->t->physical;
    pthread_t th;
    if (pthread_create(&th, NULL, imi_fault_main, a) == 0) pthread_detach(th);
    else free(a);
}

/* :cmar: the fault comes 0.5 s after the lost answer (:wait, nothing has confirmed it), 1.5 s after a transient one (:blip, the
 * device has worked again since) */
static void *imi_cmar_main(void *arg)
{
    imi_fault_arg a = *(imi_fault_arg *)arg;
    free(arg);
    struct timespec ts = {imi_mode == 3 ? 1 : 0, 500000000};
    nanosleep(&ts, NULL);
    prctl(PR_SET_NAME, "mali-cmar-backe", 0, 0, 0);
    VKB_WARN("VKBRIDGE_TEST_LOST: the imitated driver's \"mali-cmar-backe\" thread faults inside the driver");
    a.query(a.pd, (uint32_t *)(uintptr_t)0x101, NULL);
    return NULL;
}

static void imi_cmar_start(lost_dev *l)
{
    imi_fault_arg *a = imi_cmar ? malloc(sizeof(*a)) : NULL;
    if (!a) return;
    a->query = l->t->parent ? l->t->parent->real.vkGetPhysicalDeviceQueueFamilyProperties : NULL;
    a->pd = l->t->physical;
    pthread_t th;
    if (a->query && pthread_create(&th, NULL, imi_cmar_main, a) == 0) pthread_detach(th);
    else free(a);
}

/* :destroy: the devices the imitation lost (their driver's vkDestroyDevice faults) */
static void imi_note_lost(lost_dev *l)
{
    if (!imi_destroy) return;
    for (int i = 0; i < 16; i++) {
        VkDevice was = VK_NULL_HANDLE;
        if (__atomic_compare_exchange_n(&imi_lost_devs[i], &was, l->t->device, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    }
}

static VKAPI_ATTR void VKAPI_CALL imi_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a)
{
    for (int i = 0; d && i < 16; i++)
        if (__atomic_load_n(&imi_lost_devs[i], __ATOMIC_ACQUIRE) == d) {
            __atomic_store_n(&imi_lost_devs[i], VK_NULL_HANDLE, __ATOMIC_RELEASE);
            if (imi_destroy == 2) {
                VKB_WARN("VKBRIDGE_TEST_LOST: the imitated driver's vkDestroyDevice of a lost device aborts (as Scudo's double-free check)");
                abort();
            }
            VKB_WARN("VKBRIDGE_TEST_LOST: the imitated driver's vkDestroyDevice of a lost device faults");
            *(volatile uint32_t *)(uintptr_t)0x101 = 1;
        }
    imi_destroy_next(d, a);
}

/* only the program the test names (VKBRIDGE_TEST_LOST_COMM, default lost_check): the others work */
static int imi_named(const lost_dev *l)
{
    const char *comm = getenv("VKBRIDGE_TEST_LOST_COMM");
    return l->t->proc && !strcmp(l->t->proc->comm, comm && *comm ? comm : "lost_check");
}

/* A fence wait reaching the imitated driver (:blip, :wait): the n-th answers -4. :blip: the poll
 * right after does too (a slow job-manager driver), then the driver answers as it is (fine);
 * :wait: the device is lost from it on (waits, polls and submissions answer -4). */
static int imi_wait(lost_dev *l)
{
    if (imi_mode < 3 || imi_mode > 4 || !imi_named(l)) return 0;
    int nth = (int)__atomic_add_fetch(&l->imi_waits, 1, __ATOMIC_RELAXED);
    if (nth != imi_at && !(imi_again && nth == imi_at + 1)) return 0;
    if (imi_mode == 3) {
        __atomic_store_n(&l->imi_blip, 1, __ATOMIC_RELEASE);
        VKB_WARN("VKBRIDGE_TEST_LOST: device %u: fence wait %d answers VK_ERROR_DEVICE_LOST, its poll too, then the device works (imitated)",
                 l->t->id, nth);
    } else {
        __atomic_store_n(&l->imi_lost, 1, __ATOMIC_RELEASE);
        imi_note_lost(l);
        VKB_WARN("VKBRIDGE_TEST_LOST: device %u lost (imitated) at its fence wait %d", l->t->id, imi_at);
    }
    imi_cmar_start(l);
    return 1;
}

static int imi_blip_take(lost_dev *l)
{
    int b = __atomic_load_n(&l->imi_blip, __ATOMIC_ACQUIRE);
    return b > 0 && __atomic_compare_exchange_n(&l->imi_blip, &b, b - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* A submission reaching the imitated driver: the n-th loses the device; after the loss each one
 * (":after") or the loss itself (":loss") makes the imitated event thread fault. */
static int imi_submit(lost_dev *l)
{
    if (__atomic_load_n(&l->imi_lost, __ATOMIC_ACQUIRE)) {
        if (imi_mode == 1 || imi_evt) imi_fault(l);
        return 1;
    }
    if (imi_mode >= 3 || !imi_named(l)) return 0; /* :blip and :wait count fence waits */
    if ((int)__atomic_add_fetch(&l->imi_submits, 1, __ATOMIC_RELAXED) != imi_at) return 0;
    __atomic_store_n(&l->imi_lost, 1, __ATOMIC_RELEASE);
    imi_note_lost(l);
    VKB_WARN("VKBRIDGE_TEST_LOST: device %u lost (imitated) at its submission %d", l->t->id, imi_at);
    if (imi_mode == 2) imi_fault(l);
    return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL imi_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (l && imi_submit(l)) return VK_ERROR_DEVICE_LOST;
    return l ? l->i_submit(q, n, si, f) : VK_ERROR_DEVICE_LOST;
}

static VKAPI_ATTR VkResult VKAPI_CALL imi_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (l && imi_submit(l)) return VK_ERROR_DEVICE_LOST;
    return l ? l->i_submit2(q, n, si, f) : VK_ERROR_DEVICE_LOST;
}

static VKAPI_ATTR VkResult VKAPI_CALL imi_WaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout)
{
    lost_dev *l = dev_of(d);
    if (l && __atomic_load_n(&l->imi_lost, __ATOMIC_ACQUIRE)) return VK_ERROR_DEVICE_LOST;
    if (!l) return VK_ERROR_DEVICE_LOST;
    if ((imi_mode == 5 || imi_hang) && __atomic_load_n(&parked_threads, __ATOMIC_ACQUIRE)) {
        /* :stop: the driver needed the stopped thread after all - every program's fence wait hangs in it */
        VKB_WARN("VKBRIDGE_TEST_LOST: device %u: a fence wait hangs in the imitated driver (a stopped driver thread)", l->t->id);
        while (!__atomic_load_n(&park_release, __ATOMIC_ACQUIRE)) {
            struct timespec ts = {0, 100000000};
            nanosleep(&ts, NULL);
        }
        return VK_ERROR_DEVICE_LOST;
    }
    VkResult r = l->i_wait_fences(d, n, f, all, timeout);
    return imi_wait(l) ? VK_ERROR_DEVICE_LOST : r;
}

static VKAPI_ATTR VkResult VKAPI_CALL imi_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t timeout)
{
    lost_dev *l = dev_of(d);
    if (l && (__atomic_load_n(&l->imi_lost, __ATOMIC_ACQUIRE) || imi_blip_take(l))) return VK_ERROR_DEVICE_LOST;
    return l ? l->i_wait_sems(d, wi, timeout) : VK_ERROR_DEVICE_LOST;
}

static VKAPI_ATTR VkResult VKAPI_CALL imi_GetFenceStatus(VkDevice d, VkFence f)
{
    lost_dev *l = dev_of(d);
    if (l && (__atomic_load_n(&l->imi_lost, __ATOMIC_ACQUIRE) || imi_blip_take(l))) return VK_ERROR_DEVICE_LOST;
    return l ? l->i_fence_status(d, f) : VK_ERROR_DEVICE_LOST;
}

/* ------------------------------------------------------------------ the event threads' imitation (host tests) */

typedef struct ev_imi {
    PFN_vkGetPhysicalDeviceQueueFamilyProperties query;
    VkPhysicalDevice pd;
    volatile int named, fire, gone;
} ev_imi;
static ev_imi *volatile evimi_of[VKB_MAX_TABLES]; /* by device id: its imitated event thread */

static void *evimi_main(void *arg)
{
    ev_imi *a = arg;
    prctl(PR_SET_NAME, "mali-event-hand", 0, 0, 0);
    __atomic_store_n(&a->named, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&a->fire, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&a->gone, __ATOMIC_ACQUIRE)) {
            free(a);
            return NULL;
        }
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    VKB_WARN("VKBRIDGE_TEST_EVTHREAD: the imitated driver event thread faults inside the driver, no device lost");
    a->query(a->pd, (uint32_t *)(uintptr_t)0x101, NULL);
    return NULL;
}

/* inside the driver's vkCreateDevice window (vkb_lost_evmap_end): the named program's device gets its imitated thread */
static void *evimi_start(const vkb_srv_proc *p, PFN_vkGetPhysicalDeviceQueueFamilyProperties query, VkPhysicalDevice pd)
{
    const char *comm = getenv("VKBRIDGE_TEST_LOST_COMM");
    if (evimi_at <= 0 || !query || !p || strcmp(p->comm, comm && *comm ? comm : "lost_check")) return NULL;
    ev_imi *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->query = query;
    a->pd = pd;
    pthread_t th;
    if (pthread_create(&th, NULL, evimi_main, a) != 0) {
        free(a);
        return NULL;
    }
    pthread_detach(th);
    for (int i = 0; i < 200 && !__atomic_load_n(&a->named, __ATOMIC_ACQUIRE); i++) {
        struct timespec ts = {0, 5000000};
        nanosleep(&ts, NULL);
    }
    return a;
}

static void *evimi_stray_main(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "mali-event-hand", 0, 0, 0);
    for (;;) pause();
    return NULL;
}

/* :stray: a "mali-event-hand" thread born outside any device's create (once) */
static void evimi_stray_start(void)
{
    static int started;
    pthread_t th;
    if (!evimi_stray || __atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    if (pthread_create(&th, NULL, evimi_stray_main, NULL) == 0) pthread_detach(th);
    struct timespec ts = {0, 50000000};
    nanosleep(&ts, NULL);
    VKB_WARN("VKBRIDGE_TEST_EVTHREAD: an imitated driver event thread started outside any device's create");
}

static void evimi_submit(lost_dev *l)
{
    ev_imi *a = l->t->id < VKB_MAX_TABLES ? evimi_of[l->t->id] : NULL;
    if (a && (int)__atomic_add_fetch(&l->e_submits, 1, __ATOMIC_RELAXED) == evimi_at) {
        VKB_WARN("VKBRIDGE_TEST_EVTHREAD: device %u: submission %d sets off its imitated event thread's fault", l->t->id, evimi_at);
        __atomic_store_n(&a->fire, 1, __ATOMIC_RELEASE);
        struct timespec ts = {0, 100000000}; /* the fault comes while the program is still there */
        nanosleep(&ts, NULL);
        if (evimi_hang) {
            VKB_WARN("VKBRIDGE_TEST_EVTHREAD: device %u: the submission stays in the imitated driver while its event thread is stopped",
                     l->t->id);
            while (!__atomic_load_n(&park_release, __ATOMIC_ACQUIRE)) nanosleep(&ts, NULL);
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL evimi_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (!l) return VK_ERROR_DEVICE_LOST;
    VkResult r = l->e_submit(q, n, si, f);
    evimi_submit(l);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL evimi_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    lost_dev *l = dev_of_table(vkb_srv_current_table());
    if (!l) return VK_ERROR_DEVICE_LOST;
    VkResult r = l->e_submit2(q, n, si, f);
    evimi_submit(l);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL evimi_WaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout)
{
    lost_dev *l = dev_of(d);
    if (!l) return VK_ERROR_DEVICE_LOST;
    if (evimi_shared && __atomic_load_n(&parked_threads, __ATOMIC_ACQUIRE)) {
        VKB_WARN("VKBRIDGE_TEST_EVTHREAD: device %u: a fence wait hangs in the imitated driver (its event thread is stopped)", l->t->id);
        while (!__atomic_load_n(&park_release, __ATOMIC_ACQUIRE)) {
            struct timespec ts = {0, 100000000};
            nanosleep(&ts, NULL);
        }
        return VK_ERROR_DEVICE_LOST;
    }
    return l->e_wait_fences(d, n, f, all, timeout);
}

/* ------------------------------------------------------------------ the driver's event threads by device */

/* the process's threads named "mali-event-hand" (not from the crash handler: opendir) */
static int ev_list(int *out, int max)
{
    DIR *d = opendir("/proc/self/task");
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < max) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[300], comm[32];
        snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t k = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (k <= 0) continue;
        comm[k] = 0;
        if (comm[k - 1] == '\n') comm[k - 1] = 0;
        if (!strcmp(comm, "mali-event-hand")) out[n++] = atoi(e->d_name);
    }
    closedir(d);
    return n;
}

void vkb_lost_evmap_begin(vkb_evsnap *s, int arm, const vkb_srv_proc *p)
{
    env_once();
    memset(s, 0, sizeof(*s));
    s->imi = (void *)p; /* until the window's end: the program (the imitation names one) */
    evimi_stray_start();
    if (evpark_off || latch_off || (!arm && evimi_at <= 0)) return;
    /* one create at a time, so that a new thread is this create's; a create stuck in the driver does not hold the others */
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 2;
    if (pthread_mutex_timedlock(&evmap_lock, &until) != 0) {
        VKB_WARN("event thread map: another device's create holds the driver for 2 s: this device's event threads are not noted, "
                 "nor are that create's");
        __atomic_add_fetch(&ev_unl_gen, 1, __ATOMIC_ACQ_REL);
        __atomic_add_fetch(&ev_unl_active, 1, __ATOMIC_ACQ_REL);
        s->unlocked = 1;
        return;
    }
    s->on = 1;
    s->gen0 = __atomic_load_n(&ev_unl_gen, __ATOMIC_ACQUIRE);
    s->n_before = ev_list(s->before, 128);
}

void vkb_lost_evmap_end(vkb_evsnap *s, PFN_vkGetPhysicalDeviceQueueFamilyProperties query, VkPhysicalDevice pd)
{
    const vkb_srv_proc *p = s->imi;
    s->imi = evimi_start(p, query, pd); /* host tests: the imitated driver starts its thread inside the create */
    if (s->unlocked) __atomic_sub_fetch(&ev_unl_active, 1, __ATOMIC_ACQ_REL);
    if (!s->on) return;
    int *now = s->now;
    int n = s->n_now = ev_list(now, 128);
    /* a create that missed the lock ran (or runs) its driver call inside this window: whose threads are new is not known */
    int mixed = __atomic_load_n(&ev_unl_gen, __ATOMIC_ACQUIRE) != s->gen0 || __atomic_load_n(&ev_unl_active, __ATOMIC_ACQUIRE) > 0;
    pthread_mutex_unlock(&evmap_lock);
    if (mixed || n >= 128 || s->n_before >= 128) {
        VKB_WARN("event thread map: %s: this device's event threads are not noted",
                 mixed ? "a create that missed the lock ran inside this one's window" : "too many event threads to list");
        s->on = 0;
        return;
    }
    for (int i = 0; i < n && s->n_new < (int)(sizeof(s->fresh) / sizeof(s->fresh[0])); i++) {
        int seen = 0;
        for (int j = 0; j < s->n_before && !seen; j++) seen = s->before[j] == now[i];
        if (!seen) s->fresh[s->n_new++] = now[i];
    }
}

static void ev_drop(uint32_t id)
{
    pthread_mutex_lock(&evmap_lock);
    for (int i = 0; i < EVMAP_MAX; i++)
        if (__atomic_load_n(&evmap[i].tid, __ATOMIC_ACQUIRE) && __atomic_load_n(&evmap[i].id, __ATOMIC_RELAXED) == id)
            __atomic_store_n(&evmap[i].tid, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&evmap_lock);
}

void vkb_lost_evmap_assign(vkb_srv_table *t, vkb_evsnap *s)
{
    ev_imi *a = s->imi;
    s->imi = NULL;
    if (a && (!t || t->id >= VKB_MAX_TABLES)) __atomic_store_n(&a->gone, 1, __ATOMIC_RELEASE);
    else if (a) __atomic_store_n(&evimi_of[t->id], a, __ATOMIC_RELEASE);
    if (!s->on || !t || t->id >= VKB_MAX_TABLES) return;
    int pid = t->proc ? t->proc->pid : 0, noted = 0, stray = 0;
    pthread_mutex_lock(&evmap_lock); /* the slots are written here only (and dropped at a destroy): one writer at a time */
    for (int k = 0; k < s->n_now; k++) { /* every event thread alive at the window's end: in the map, or new with this device */
        int known = 0;
        for (int j = 0; j < s->n_new && !known; j++) known = s->fresh[j] == s->now[k];
        for (int i = 0; i < EVMAP_MAX && !known; i++) known = __atomic_load_n(&evmap[i].tid, __ATOMIC_ACQUIRE) == s->now[k];
        if (!known) stray++;
    }
    if (stray && !__atomic_exchange_n(&ev_broken, 1, __ATOMIC_ACQ_REL))
        VKB_WARN("event thread map: device %u (pid %d): not every driver event thread was started by a device's create (%d not "
                 "known): the driver starts them elsewhere too, so an event thread's fault ends the server as before for the rest of "
                 "this session", t->id, pid, stray);
    for (int k = 0; k < s->n_new; k++) {
        /* a tid noted for a device gone (its thread ended, the number used again) is this one's now */
        for (int i = 0; i < EVMAP_MAX; i++)
            if (__atomic_load_n(&evmap[i].tid, __ATOMIC_ACQUIRE) == s->fresh[k]) __atomic_store_n(&evmap[i].tid, 0, __ATOMIC_RELEASE);
        for (int i = 0; i < EVMAP_MAX; i++) {
            int was = 0;
            if (__atomic_load_n(&evmap[i].tid, __ATOMIC_ACQUIRE)) continue;
            __atomic_store_n(&evmap[i].id, t->id, __ATOMIC_RELAXED);
            __atomic_store_n(&evmap[i].pid, pid, __ATOMIC_RELAXED);
            if (__atomic_compare_exchange_n(&evmap[i].tid, &was, s->fresh[k], 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                noted++;
                break;
            }
        }
    }
    pthread_mutex_unlock(&evmap_lock);
    VKB_INFO("event thread map: device %u (pid %d): %d driver event thread(s) started with it%s", t->id, pid, s->n_new,
             noted < s->n_new ? " (table full: not all noted)" : "");
    if (noted) watch_start(); /* the watchdog that ends a stopped thread's program exists before any fault */
}

/* From vkb_lost_fault (the crash handler): a noted event thread's fault with no device lost. Returns only when it does not
 * apply (0) or when the watchdog lets the thread die (1). */
static int ev_fault(int sig, const void *addr, uintptr_t pc, const char *lib_name, uintptr_t lib_off, const char *name)
{
    if (evpark_off != 0 || vkb_srv_current_cmd || strcmp(name, "mali-event-hand") != 0) return 0;
    int tid = (int)syscall(SYS_gettid), pid = 0;
    char line[700];
    int k;
    if (__atomic_load_n(&ev_broken, __ATOMIC_ACQUIRE)) {
        k = snprintf(line, sizeof(line), "vkbridge-server E driver event thread %d \"%s\" faulted with no device lost; the event "
                     "thread map is not trusted in this session (one was started outside a device's create): the server dies of it as before\n",
                     tid, name);
        vkb_crash_log_raw(line, k > 0 && k < (int)sizeof(line) ? (size_t)k : sizeof(line) - 1);
        return 0;
    }
    uint32_t id = 0;
    for (int i = 0; i < EVMAP_MAX && !pid; i++)
        if (__atomic_load_n(&evmap[i].tid, __ATOMIC_ACQUIRE) == tid) {
            id = __atomic_load_n(&evmap[i].id, __ATOMIC_RELAXED);
            pid = __atomic_load_n(&evmap[i].pid, __ATOMIC_RELAXED);
        }
    if (!pid) {
        k = snprintf(line, sizeof(line), "vkbridge-server E driver event thread %d \"%s\" faulted with no device lost and is not one a "
                     "device's create started (not noted): the server dies of it as before\n", tid, name);
        vkb_crash_log_raw(line, k > 0 && k < (int)sizeof(line) ? (size_t)k : sizeof(line) - 1);
        return 0;
    }
    /* its program's devices still there (not left, not stopped): refused from now on */
    int n = 0;
    const char *comm = "?";
    for (uint32_t i = 1; i < __atomic_load_n(&devs_top, __ATOMIC_ACQUIRE); i++) {
        lost_dev *x = __atomic_load_n(&devs[i], __ATOMIC_ACQUIRE);
        if (!x || !x->t->proc || x->t->proc->pid != pid || __atomic_load_n(&x->t->proc->left, __ATOMIC_ACQUIRE)) continue;
        comm = x->t->proc->comm;
        if (__atomic_exchange_n(&x->stopped, 1, __ATOMIC_RELAXED)) continue;
        __atomic_add_fetch(&stopped_count, 1, __ATOMIC_RELAXED);
        n++;
    }
    if (!n || __atomic_add_fetch(&parked_threads, 1, __ATOMIC_RELAXED) > PARK_MAX) return 0;
    __atomic_add_fetch(&ev_parked, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < PARK_MAX; i++) {
        int was = 0;
        if (__atomic_compare_exchange_n(&end_pids[i], &was, pid, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) break;
    }
    k = snprintf(line, sizeof(line),
                 "vkbridge-server E driver event thread %d \"%s\" faulted (signal %d, address %p, pc %p %s+0x%lx) with no device lost: "
                 "it was device %u's (pid %d, %s); that program's %d device(s) are stopped and its session ends, the thread is stopped, "
                 "the server and the other programs go on\n",
                 tid, name, sig, addr, (void *)pc, lib_name ? lib_name : "?", (unsigned long)lib_off, id, pid, comm, n);
    vkb_crash_log_raw(line, k > 0 && k < (int)sizeof(line) ? (size_t)k : sizeof(line) - 1);
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    while (!__atomic_load_n(&park_release, __ATOMIC_ACQUIRE)) {
        struct timespec ts = {1, 0};
        nanosleep(&ts, NULL);
    }
    sigdelset(&all, sig);
    pthread_sigmask(SIG_SETMASK, &all, NULL); /* dies of its own signal next */
    return 1;
}

/* ------------------------------------------------------------------ install */

#define LO_HOOK(field, fn, save)                                                                     \
    do {                                                                                             \
        if (t->real.field && t->dt.field == t->real.field) {                                        \
            l->save = t->real.field;                                                                 \
            t->dt.field = t->real.field = (fn);                                                      \
        }                                                                                            \
    } while (0)

void vkb_lost_device_init(vkb_srv_table *t)
{
    env_once();
    if (!t || t->id >= VKB_MAX_TABLES || !t->is_device) return;
    lost_dev *l = calloc(1, sizeof(*l));
    if (!l) return;
    l->t = t;
    if (imi_at > 0) {
        LO_HOOK(vkQueueSubmit, imi_QueueSubmit, i_submit);
        LO_HOOK(vkQueueSubmit2, imi_QueueSubmit2, i_submit2);
        LO_HOOK(vkWaitForFences, imi_WaitForFences, i_wait_fences);
        LO_HOOK(vkWaitSemaphores, imi_WaitSemaphores, i_wait_sems);
        LO_HOOK(vkGetFenceStatus, imi_GetFenceStatus, i_fence_status);
        if (imi_destroy && t->real.vkDestroyDevice && t->real.vkDestroyDevice != imi_DestroyDevice) {
            PFN_vkDestroyDevice was = NULL;
            __atomic_compare_exchange_n(&imi_destroy_next, &was, t->real.vkDestroyDevice, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            if (t->dt.vkDestroyDevice == t->real.vkDestroyDevice) t->dt.vkDestroyDevice = imi_DestroyDevice;
            t->real.vkDestroyDevice = imi_DestroyDevice;
        }
    }
    if (evimi_at > 0) {
        LO_HOOK(vkQueueSubmit, evimi_QueueSubmit, e_submit);
        LO_HOOK(vkQueueSubmit2, evimi_QueueSubmit2, e_submit2);
        LO_HOOK(vkWaitForFences, evimi_WaitForFences, e_wait_fences);
    }
    if (!latch_off) {
        LO_HOOK(vkQueueSubmit, lo_QueueSubmit, submit);
        LO_HOOK(vkQueueSubmit2, lo_QueueSubmit2, submit2);
        LO_HOOK(vkQueueBindSparse, lo_QueueBindSparse, sparse);
        LO_HOOK(vkWaitForFences, lo_WaitForFences, wait_fences);
        LO_HOOK(vkWaitSemaphores, lo_WaitSemaphores, wait_sems);
        LO_HOOK(vkGetFenceStatus, lo_GetFenceStatus, fence_status);
        LO_HOOK(vkGetSemaphoreCounterValue, lo_GetSemaphoreCounterValue, sem_value);
        LO_HOOK(vkDeviceWaitIdle, lo_DeviceWaitIdle, device_idle);
        LO_HOOK(vkQueueWaitIdle, lo_QueueWaitIdle, queue_idle);
        if (vkb_ll_wanted()) {
            LO_HOOK(vkCreateSemaphore, lo_CreateSemaphore, create_sem);
            LO_HOOK(vkCreateImage, lo_CreateImage, create_image);
            LO_HOOK(vkCreateImageView, lo_CreateImageView, create_view);
            LO_HOOK(vkCreateFramebuffer, lo_CreateFramebuffer, create_fb);
            /* the command-buffer hooks forward to one driver function for every device (the first device's): a call on a command
             * buffer names no device, and a server thread with no current table records commands too (the bridge's own) */
#define LO_CMD_HOOK(field, fn, g)                                                                        do {                                                                                                     if (t->real.field && t->dt.field == t->real.field) {                                                    PFN_##field was = NULL;                                                                              if (__atomic_compare_exchange_n(&g, &was, t->real.field, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || was == t->real.field)                 t->dt.field = t->real.field = (fn);                                                          }                                                                                                } while (0)
            LO_CMD_HOOK(vkCmdBeginRenderPass, lo_CmdBeginRenderPass, g_begin_rp);
            LO_CMD_HOOK(vkCmdBeginRenderPass2, lo_CmdBeginRenderPass2, g_begin_rp2);
            LO_CMD_HOOK(vkCmdBeginRendering, lo_CmdBeginRendering, g_begin_r);
#undef LO_CMD_HOOK
        }
    }
    if (!latch_off && !newobj_off) { /* outermost of the latch's hooks: a refused call reaches nothing beneath */
        LO_HOOK(vkCreateCommandPool, no_CreateCommandPool, n_cmdpool);
        LO_HOOK(vkAllocateCommandBuffers, no_AllocateCommandBuffers, n_cbs);
        LO_HOOK(vkCreateDescriptorPool, no_CreateDescriptorPool, n_descpool);
        LO_HOOK(vkAllocateDescriptorSets, no_AllocateDescriptorSets, n_sets);
        LO_HOOK(vkCreateBuffer, no_CreateBuffer, n_buffer);
        LO_HOOK(vkCreateImage, no_CreateImage, n_image);
        LO_HOOK(vkAllocateMemory, no_AllocateMemory, n_memory);
    }
    if (!latch_off) l->ll = vkb_ll_device_init(t); /* recorded in the latch's wrappers */
    if (l->ll) l->ll->sem_value = l->sem_value; /* the fault record reads the app's timelines beneath every layer */
    __atomic_store_n(&devs[t->id], l, __ATOMIC_RELEASE);
    for (uint32_t top = __atomic_load_n(&devs_top, __ATOMIC_RELAXED); top <= t->id;)
        if (__atomic_compare_exchange_n(&devs_top, &top, t->id + 1, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) break;
}

void vkb_lost_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    lost_dev *l = devs[t->id];
    if (!l || l->t != t || __atomic_load_n(&l->stopped, __ATOMIC_RELAXED)) return; /* a stopped device keeps its record: it is never destroyed */
    __atomic_store_n(&devs[t->id], NULL, __ATOMIC_RELEASE);
    ev_drop(t->id);
    ev_imi *ea = __atomic_exchange_n(&evimi_of[t->id], NULL, __ATOMIC_ACQ_REL);
    if (ea && !__atomic_load_n(&ea->fire, __ATOMIC_ACQUIRE)) __atomic_store_n(&ea->gone, 1, __ATOMIC_RELEASE);
    if (l->lost) __atomic_sub_fetch(&lost_count, 1, __ATOMIC_RELAXED);
    unsigned long an = __atomic_load_n(&l->async_n, __ATOMIC_RELAXED);
    if (an) {
        char kinds[160];
        async_counts(l, kinds, sizeof(kinds));
        VKB_INFO("device %u: %lu asynchronous call(s) answered VK_ERROR_DEVICE_LOST after its loss (%s)", t->id, an, kinds);
    }
    vkb_ll_device_destroy(l->ll); /* a lost answer never confirmed: its record now */
    /* its wrappers stay in t->real until the table goes, which is right after */
    free(l);
}

/* Before a device goes (vkDestroyDevice, its program's end): its loss record's driver query, if one runs, is waited for
 * (bounded: it has its own time limit of 2 s); one that does not come back leaves the device stopped, never destroyed
 * under the query. */
int vkb_lost_settle(vkb_srv_table *t)
{
    lost_dev *l = t && t->is_device && t->id < VKB_MAX_TABLES ? __atomic_load_n(&devs[t->id], __ATOMIC_ACQUIRE) : NULL;
    if (!l || !l->ll || !vkb_ll_busy(l->ll, 5.0)) return vkb_lost_stopped(t);
    VKB_ERR("device %u: its loss record's driver query is still running: the device is left as it is", t->id);
    vkb_lost_stop(t, "its loss record's driver query did not end");
    return 1;
}

/* A GPU wait of VKB_HANG_REC_MS or more (server_wait.c, server_report.c), on the waiting thread: the device's hang record
 * (server_lostlog.c vkb_ll_hang; a lost device has its loss record instead). */
void vkb_lost_hang(VkDevice d, const char *what, uint64_t h, uint64_t v, int by)
{
    env_once();
    lost_dev *l = dev_of(d);
    if (!l || !l->ll || is_lost(l)) return;
    vkb_ll_hang(l->ll, what, h, v, by, l->t->device, l->sem_value);
}

/* ------------------------------------------------------------------ a driver thread's fault after a loss */

static void *watch_main(void *arg)
{
    (void)arg;
    long last = __atomic_load_n(&progress, __ATOMIC_RELAXED);
    int still = 0;
    int ended[PARK_MAX] = {0}, ended_s[PARK_MAX] = {0}; /* programs ended for part 3, and seconds since: the stuck check */
    for (;;) {
        for (int i = 0; i < PARK_MAX; i++) {
            int ep = __atomic_exchange_n(&end_pids[i], 0, __ATOMIC_ACQ_REL);
            if (!ep) continue;
            int d = vkb_srv_end_proc(ep, "its driver event thread faulted (stopped)");
            VKB_ERR("lost devices: pid %d's driver event thread faulted with no device lost: its session ends (%d device(s) stopped, "
                    "its connections closed); the other programs go on", ep, d);
            for (int j = 0; j < PARK_MAX; j++)
                if (!ended[j]) {
                    ended[j] = ep, ended_s[j] = 0;
                    break;
                }
        }
        for (int j = 0; j < PARK_MAX; j++)
            if (ended[j] && ++ended_s[j] > END_STUCK_S) {
                vkb_srv_end_stuck(ended[j], ended_s[j]);
                ended[j] = 0;
            }
        if (!__atomic_load_n(&parked_threads, __ATOMIC_RELAXED)) {
            struct timespec idle = {1, 0};
            nanosleep(&idle, NULL);
            last = __atomic_load_n(&progress, __ATOMIC_RELAXED);
            continue;
        }
        struct timespec ts = {1, 0};
        nanosleep(&ts, NULL);
        long p = __atomic_load_n(&progress, __ATOMIC_RELAXED), f = __atomic_load_n(&in_flight, __ATOMIC_RELAXED);
        if (p != last || f <= 0) {
            last = p;
            still = 0;
            continue;
        }
        int lim = stall_s;
        if (__atomic_load_n(&ev_parked, __ATOMIC_RELAXED) >= __atomic_load_n(&parked_threads, __ATOMIC_RELAXED) && lim > EV_STALL_S)
            lim = EV_STALL_S; /* only event threads stopped with no device lost: a shared one must not freeze everyone 30 s */
        if (++still < lim) continue;
        VKB_ERR("lost devices: %ld call(s) in the driver and none came back for %d s after a driver thread was stopped: the "
                "driver needs that thread after all; it now dies of its fault as it would have", f, lim);
        __atomic_store_n(&park_release, 1, __ATOMIC_RELEASE);
        return NULL;
    }
}

/* From the crash handler (server_main.c on_crash), before anything else. Returns at once unless
 * this is a driver thread's fault after a loss; then only when the watchdog lets it die. */
/* An abort is taken here only as FORTIFY's on a destroyed mutex (bionic's abort message): the driver locking a lock it tore down
 * after the loss (a player log, Mali-G925: "mali-cmar-backe", 1.2 s after its device was lost). Every other abort - Scudo's heap
 * errors, an assertion, none at all - ends the server as before. */
static int destroyed_mutex_abort(void)
{
    char m[700];
    int k = vkb_crashctx_abort_message(m, sizeof(m));
    if (k <= 0 || k >= (int)sizeof(m)) return 0;
    m[k] = 0;
    return strstr(m, "abort message: \"FORTIFY: pthread_mutex_") != NULL && strstr(m, "called on a destroyed mutex") != NULL;
}

/* Crash handler: no device is latched lost; those suspected lately are taken as lost. How many. */
static int suspects_taken(void)
{
    uint64_t now = mono_ns();
    int n = 0;
    for (uint32_t i = 1; i < __atomic_load_n(&devs_top, __ATOMIC_ACQUIRE); i++) {
        lost_dev *x = __atomic_load_n(&devs[i], __ATOMIC_ACQUIRE);
        uint64_t s = x ? __atomic_load_n(&x->suspect_ns, __ATOMIC_ACQUIRE) : 0;
        if (!s || (now > s && now - s > (uint64_t)suspect_park_ms * 1000000ull)) continue;
        if (__atomic_exchange_n(&x->lost, 1, __ATOMIC_ACQ_REL)) continue;
        x->why = "a driver thread faulted after a lost answer nothing had confirmed";
        __atomic_add_fetch(&lost_count, 1, __ATOMIC_RELAXED);
        n++;
    }
    return n;
}

void vkb_lost_fault(int sig, const void *addr, uintptr_t pc, const char *lib, const char *lib_name, uintptr_t lib_off)
{
    if (sig != SIGSEGV && sig != SIGBUS && sig != SIGABRT) return;
    /* with the latch off (VKBRIDGE_LOST_LATCH=0) no wrapper counts the driver calls the watchdog judges by, so a
     * parked thread could never be released: it dies as before */
    if (park_off != 0 || latch_off) return;
    char name[17] = "";
    prctl(PR_GET_NAME, name, 0, 0, 0);
    name[16] = 0;
    if (strncmp(name, "mali-", 5) != 0) return; /* the driver's threads; never one of the server's */
    int fortify = 0;
    if (sig == SIGABRT) { /* raised in libc: the thread's name and bionic's message say whose it is (no driver pc to check) */
        if (!__atomic_load_n(&lost_count, __ATOMIC_RELAXED) || !destroyed_mutex_abort()) return;
        fortify = 1;
    } else {
        int driver = lib && strstr(lib, "mali") != NULL && !strstr(lib, "vkbridge");
        if (!driver && (imi_at > 0 || evimi_at > 0)) driver = lib && !strstr(lib, "vkbridge"); /* host tests: the desktop driver */
        if (!driver) return;
    }
    /* part 3 first for an event thread, lost devices or not (an earlier stop keeps one latched for good); 1: parked, then let go */
    if (ev_fault(sig, addr, pc, lib_name, lib_off, name)) return;
    int suspected = 0;
    if (!__atomic_load_n(&lost_count, __ATOMIC_RELAXED) && !(suspected = suspects_taken())) return;
    if (__atomic_add_fetch(&parked_threads, 1, __ATOMIC_RELAXED) > PARK_MAX) return;
    /* Every device lost at this moment: the thread was one of theirs. */
    char ids[160];
    int n = 0;
    ids[0] = 0;
    for (uint32_t i = 1; i < __atomic_load_n(&devs_top, __ATOMIC_ACQUIRE); i++) {
        lost_dev *x = __atomic_load_n(&devs[i], __ATOMIC_ACQUIRE);
        /* atomic (lock-free, safe in the handler): run_request reads it on other threads (TSan, lost_test) */
        if (!x || !x->lost || __atomic_exchange_n(&x->stopped, 1, __ATOMIC_RELAXED)) continue;
        __atomic_add_fetch(&stopped_count, 1, __ATOMIC_RELAXED);
        if (n < (int)sizeof(ids) - 24) n += snprintf(ids + n, sizeof(ids) - (size_t)n, "%s%u (pid %d)", n ? ", " : "", x->t->id,
                                                     x->t->proc ? x->t->proc->pid : 0);
    }
    char line[640];
    int k = snprintf(line, sizeof(line),
                     "vkbridge-server E driver thread %ld \"%s\" %s (signal %d, address %p, pc %p %s+0x%lx) after device %s %s: "
                     "the thread is stopped and the server goes on; that device is left as it is (never destroyed) and its "
                     "program's further calls are refused\n",
                     (long)syscall(SYS_gettid), name, fortify ? "aborted (FORTIFY: a lock it had destroyed, a destroyed mutex)" : "faulted", sig,
                     addr, (void *)pc, lib_name ? lib_name : "?", (unsigned long)lib_off, n ? ids : "(none left)",
                     suspected ? "answered lost once (nothing had confirmed it)" : "was lost");
    vkb_crash_log_raw(line, k > 0 && k < (int)sizeof(line) ? (size_t)k : sizeof(line) - 1);
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    while (!__atomic_load_n(&park_release, __ATOMIC_ACQUIRE)) {
        struct timespec ts = {1, 0};
        nanosleep(&ts, NULL);
    }
    sigdelset(&all, sig);
    pthread_sigmask(SIG_SETMASK, &all, NULL); /* dies of its own signal next */
}

/* run_request (server_conn.c): a request on a stopped device is refused without reaching the driver. */
int vkb_lost_refuse(const vkb_srv_table *t)
{
    return __atomic_load_n(&stopped_count, __ATOMIC_RELAXED) && t && t->is_device && vkb_lost_stopped(t);
}

/* ------------------------------------------------------------------ asynchronous lost answers */

static const char *const async_kind[4] = {"vkQueueSubmit", "vkQueueSubmit2", "vkEndCommandBuffer", "other"};

static void async_counts(const lost_dev *l, char *out, size_t cap)
{
    int n = 0;
    out[0] = 0;
    for (int i = 0; i < 4; i++) {
        unsigned long k = __atomic_load_n(&l->async_cmd[i], __ATOMIC_RELAXED);
        if (k && n >= 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, "%s%s %lu", n ? ", " : "", async_kind[i], k);
    }
}

/* server_conn.c async_report: an asynchronous call (the client has told the app VK_SUCCESS already) that answered
 * VK_ERROR_DEVICE_LOST, or was refused, on a device taken as lost. a player log (RE Village after its loss): 42867 such
 * lines, one per call, 65% of the server log. Counted instead: the first is said, then one count line at most every
 * ASYNC_SAY_S while they go on, and the total when the device goes (vkb_lost_device_destroy). Returns 0 when the
 * device is not latched lost (the caller logs the call as before). */
int vkb_lost_async(const vkb_srv_table *t, const char *cmd)
{
    lost_dev *l = t && t->id < VKB_MAX_TABLES ? __atomic_load_n(&devs[t->id], __ATOMIC_RELAXED) : NULL;
    if (!l || !is_lost(l)) return 0;
    int kind = !strcmp(cmd, "vkQueueSubmit") ? 0 : !strcmp(cmd, "vkQueueSubmit2") ? 1 : !strcmp(cmd, "vkEndCommandBuffer") ? 2 : 3;
    __atomic_add_fetch(&l->async_cmd[kind], 1, __ATOMIC_RELAXED);
    unsigned long n = __atomic_add_fetch(&l->async_n, 1, __ATOMIC_RELAXED);
    uint64_t now = mono_ns(), was = __atomic_load_n(&l->async_said_ns, __ATOMIC_RELAXED);
    if (n == 1) {
        __atomic_store_n(&l->async_said_ns, now, __ATOMIC_RELAXED);
        __atomic_store_n(&l->async_said, 1, __ATOMIC_RELAXED);
        VKB_ERR("asynchronous %s returned -4 on device %u (pid %d), which is lost: its further asynchronous lost answers are "
                "counted, a line at most every %d s, the total when the device goes", cmd, l->t->id, l->t->proc ? l->t->proc->pid : 0,
                ASYNC_SAY_S);
        return 1;
    }
    if (!was || now - was < (uint64_t)ASYNC_SAY_S * 1000000000ull) return 1;
    if (!__atomic_compare_exchange_n(&l->async_said_ns, &was, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 1;
    unsigned long said = __atomic_exchange_n(&l->async_said, n, __ATOMIC_RELAXED);
    char kinds[160];
    async_counts(l, kinds, sizeof(kinds));
    VKB_WARN("device %u (pid %d) is lost: %lu more asynchronous call(s) answered VK_ERROR_DEVICE_LOST in the last %.0f s (%lu since "
             "the loss: %s)", l->t->id, l->t->proc ? l->t->proc->pid : 0, n - said, (now - was) / 1e9, n, kinds);
    return 1;
}
