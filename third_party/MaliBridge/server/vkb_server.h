/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * MaliBridge - server side (bionic on the device, glibc for host tests).
 *
 * The server owns the real Vulkan objects. Linux programs in the session talk to it through the
 * client ICD (client/) over a Unix socket; every connection is one client thread.
 */
#ifndef VKB_SERVER_H
#define VKB_SERVER_H

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vkb_server_iface.h"
#include "vkb_proto.h"
#include "vkb_log.h"
#include "gen/vkb_server_gen.h"

#define VKB_MAX_TABLES 65536
#define VKB_MAX_PDS 16

/* server_trail.c: a connection's (then its process's) last requests, for the log line at an exit
 * with a device still alive (VKBRIDGE_EXIT_TRAIL=0: off). */
#define VKB_TRAIL_N 32
typedef struct vkb_trail_ent {
    uint64_t ns;      /* when it ran (CLOCK_MONOTONIC_COARSE) */
    int32_t vr;       /* its VkResult, when the command returns one (has_vr) */
    uint16_t cmd;     /* command id */
    uint8_t status;   /* VKB_ST_*: OK unless the server could not run it */
    uint8_t has_vr;
} vkb_trail_ent;
typedef struct vkb_trail {
    vkb_trail_ent e[VKB_TRAIL_N]; /* ring: entry n % VKB_TRAIL_N is the next */
    uint32_t n;                   /* requests noted (a merged trail: entries kept) */
    uint32_t nfail;               /* refused requests (negative VkResult, or not run) */
    vkb_trail_ent fail;           /* the last refused one, when has_fail */
    int has_fail;
} vkb_trail;

/* A client process (all connections that said hello with the same token). */
#define VKB_SEQ_RING 65536

typedef struct vkb_srv_proc {
    uint64_t token;
    int pid;
    int conns;
    char comm[32];                 /* the client's process name (per-program pipeline caches) */
    char pkey[48];                 /* the client's pipeline cache key ("name@key" in the hello), or "" */
    uint64_t xl_dxvk, xl_vkd3d;    /* the translator builds the client hashed ("name@key#x<dxvk>.<vkd3d>", client/conn.c), 0 unknown */
    struct vkb_preset *preset;     /* server_presets.c: the game's preset (by Steam app id), or NULL */
    int hang_arm;                  /* server_hang.c: the fault-armed hang detector for this launch: 0 not looked, 1 on, 2 off */
    struct vkb_srv_proc *next;
    /* Ordering of the process's asynchronous requests (vkb_msg_hdr.seq/barrier). */
    pthread_mutex_t olock;
    pthread_cond_t ocond;
    uint64_t watermark;            /* every async seq <= this has run */
    uint8_t done[VKB_SEQ_RING];    /* seqs above the watermark that have run */
    int conn_closed;               /* a connection ended (a seq may never arrive) */
    int owaiters;                  /* threads in order_wait */
    struct vkb_hitch *hitch;       /* server_hitch.c: what the process's frames spent their time on (VKBRIDGE_HITCH_MS), or NULL */
    uint32_t heap_free_mb;         /* server_presets.c: the default heap cap from the memory free at its first query (MB + 1; 0: not yet; atomic) */
    int dxvk1;                     /* server_instance.c: an instance of it named the engine DXVK 1.x (server_presets.c heap_follow_free; atomic) */
    int start_short;               /* server_presets.c: it started with less memory free than the default heap cap (atomic; the bridge's
                                    * VK_EXT_memory_budget is offered to it: vkb_emu_membudget_for) */
    uint32_t memb_epoch;           /* server_memory.c memb_fill: the low-memory episode whose one low budget it was already told (atomic) */
    /* server_conn.c: the swapchain's own fence waits (VKB_F_PRESENT_WAIT): time waiting for the process's earlier
     * asynchronous requests, time in the handler (the driver's wait), how many (atomics; server_perf.c reads them) */
    uint64_t pw_order_ns, pw_srv_ns, pw_n;
    /* server_conn.c vkb_srv_count_work: the GPU work the process recorded and sent, counted as each request runs
     * (render pass instances begun, buffer-to-image copies, vkCreateBuffer, queue submits; atomics; server_perf.c
     * prints this window's share on the perf line) */
    uint64_t wk_rpass, wk_b2i, wk_bufs, wk_submits, wk_dwrites; /* wk_dwrites: vkUpdateDescriptorSets writeCounts (server_desccount.h) */
    int fast_create;               /* VKBRIDGE_FAST_CREATE as told at its first vkbQueryServer: 0 not yet, 1 off, 2 on (atomic) */
    int hk_slot;                   /* server_heapkind.c: its slot + 1 in the by-kind memory table (0: not yet; atomic) */
    uint64_t hud_last_ns;          /* server_syncfd.c: Steam's performance overlay (mangoapp): when its last frame's acquire was
                                    * signalled (VKBRIDGE_HUD_FPS; atomic) */
    uint64_t hud_frames, hud_paced, hud_paced_ns; /* its acquires, how many waited for the cap, and how long in all (atomics) */
    int left;                      /* server_conn.c: gone, with a device or instance of it left registered (stopped after a driver
                                    * fault, or alive for a sync-fd export in the driver): the record is kept for good, since those
                                    * tables point at it and are never destroyed (atomic) */
    vkb_trail trail;               /* server_trail.c: its closed connections' last requests (procs_lock) */
    uint64_t first_end_ns;         /* server_conn.c: CLOCK_MONOTONIC ns its first connection ended (atomic; 0: none yet): the exit timing lines */
    struct vkb_rts *rts;           /* server_rtsplit.c: where its synchronous requests' time goes (atomic pointer; lazily made) */
    uint64_t last_end_ns;          /* server_conn.c: the same clock, the latest connection end of the process so far (atomic, raised only) */
    /* server_emu_bcn.c, the learned ASTC block (<cache dir>/astc/learned/<app id>): the block its BC layer chose (0: none yet), its app
     * id, the BC textures (MB) on record for the game (the file's, then what this process wrote), the learned choice said (atomics) */
    uint32_t astc_n, astc_rec_mb;
    int astc_said, astc_low; /* astc_low: MemAvailable under 1 GB seen (this start, or the learned file) */
    char astc_id[24];
} vkb_srv_proc;

/* server_rtsplit.c */
int vkb_rts_period(void);
void vkb_rts_note(vkb_srv_proc *p, uint32_t cmd, uint64_t order_ns, uint64_t hand_ns, uint64_t reply_ns, uint64_t ahead);
void vkb_uifps_note(int pid, const char *comm, uint32_t cmd); /* server_uifps.c: the Steam web helper's frame rate for the HUD */
void vkb_rts_free(vkb_srv_proc *p);

/* The last commands of a replayed stream whose ids a connection keeps for other threads to read (conn->replay_ring). */
#define VKB_REPLAY_RING 16

typedef struct vkb_srv_conn {
    int sock;
    vkb_srv_proc *proc;
    /* Receive buffer: messages are parsed out of it in place (srv_recv). */
    uint8_t *rb;
    size_t rcap, rpos, rlen;
    int fdq[2 * VKB_MAX_FDS]; /* descriptors received ahead of their message's turn */
    int fdn;
    vkb_arena arena;
    pthread_t thread;
    uint32_t running;     /* the request it is running, command id + 1 (0: none; atomic, read by order_stall) */
    uint64_t running_ns;  /* since when (CLOCK_MONOTONIC_COARSE); not written with VKBRIDGE_RUNNING_SEQ=1 (vkb_conn_since) */
    /* VKBRIDGE_RUNNING_SEQ=1 (Elden Ring piece 2): the connection's own request count (one plain store per request, no clock read), and
     * the beat thread's stamp of the first beat (200 ms) that saw a request of that count running (server_conn.c running_beat) */
    uint64_t req_seq, stamp_seq, stamp_ns;
    /* VKBRIDGE_RUNNING_SEQ=count or 1: this connection's batches, their entries, entries with the previous entry's table, single
     * requests (written by its own thread, summed by the beat thread's 10 s line) */
    uint64_t n_batches, n_entries, n_same_table, n_single;
    /* vkEndCommandBuffer replays the recorded stream and then calls the driver's own End. Where it is, for the
     * stall lines and the report (other threads read these; relaxed atomics, a stale value is fine): replay_pos 0 =
     * no replay, 1..replay_total = the command being replayed (1-based), replay_total + 1 = the driver's End;
     * replay_ring holds the command ids by position, so a reader can name the last few. */
    uint32_t replay_pos, replay_total;
    uint16_t replay_ring[VKB_REPLAY_RING];
    int tid; /* the thread's kernel id, for the stall probe (/proc/self/task/<tid>) */
    /* What its thread is doing, for order_wait's gap check (atomic): VKB_CONN_IDLE waiting for a message with none
     * begun, VKB_CONN_ORDER in order_wait, VKB_CONN_BUSY anything else (a message partly read, run, answered). */
    uint32_t phase;
    vkb_trail trail;      /* server_trail.c: its last requests (its own thread only) */
} vkb_srv_conn;
enum { VKB_CONN_IDLE, VKB_CONN_ORDER, VKB_CONN_BUSY, VKB_CONN_PARKED };

/* Startup knowledge about each physical device (keyed by deviceUUID). */
typedef struct vkb_pd_knowledge {
    uint8_t uuid[VK_UUID_SIZE];
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    vkb_server_pd_info info;      /* in force: the mode's (vkb_pds_select_mode) */
    vkb_server_pd_info info_mode[2]; /* per VKB_MODE_*: the probe's decisions in each mode */
    int per_mode;                 /* info_mode filled (the probe ran) */
    uint32_t subgroup;            /* its subgroupSize (0: not known); built-in presets can be gated on it (server_presets.c) */
    int no_multiviewport;         /* the driver lacks multiViewport (every Arm Mali): built-in presets can be gated on it ("multiViewport=0") */
    int valid;
} vkb_pd_knowledge;

/* A tracked device memory allocation. */
typedef struct vkb_srv_mem {
    VkDeviceMemory mem;
    VkDeviceSize size;
    uint32_t type;
    uint32_t strategy;
    void *host_ptr;          /* hostptr: server's mapping of the client's memfd */
    size_t host_len;
    void *mapped;            /* server-side vkMapMemory pointer (for flush/invalidate) */
    void *ahb;               /* AHardwareBuffer* (Android) */
    int export_fd1;          /* VKB_EMU_DMABUF_EXPORT: the dma-buf fd + 1 handed out as the export (0: none) */
    int sync_fd1;            /* cached readback: the shared dma-buf + 1, for DMA_BUF_IOCTL_SYNC (0: not cached) */
    struct dab_entry *dab;   /* VKB_EMU_DMABUF_AHB: the AHardwareBuffer pages exported or imported (server_dmabuf_ahb.c) */
    uint8_t stat_cls, stat_ded; /* accounting (server_memory.c): strategy class, dedicated to an image (1) / buffer (2) */
    int stat_pid;
    struct vkb_srv_mem *next;
} vkb_srv_mem;

struct vkb_emu_device;

typedef struct vkb_srv_table {
    uint32_t id;
    int is_device;
    int zink;                                /* instance: its engine is Mesa's Zink (VKB_EMU_BGR10_VTX) */
    int zink_steam;                          /* instance: Zink for Steam's own windows (app steam or steamwebhelper; gs_hide on a Maleoon 910) */
    int vkd3d;                               /* instance: its engine is vkd3d-proton (server_emu_sparse.c) */
    int dxvk;                                /* instance: its engine is DXVK (VKB_EMU_MEM_BUDGET) */
    int vkd3d_share;                         /* instance: vkd3d-proton that shares the CBV storage-buffer set with raw SSBOs
                                                (engineVersion bit VKB_VKD3D_SHARE_MARK; server_ssbo.c) */
    VkPhysicalDevice membudget_pd;           /* instance: the device whose VK_EXT_memory_budget the server answers (server_memory.c) */
    int promote_ui;                          /* instance: gamescope's - Vulkan promotion even where untested (server_promote.c) */
    vkb_srv_proc *proc;
    VkInstance instance;
    VkDevice device;
    VkPhysicalDevice physical;               /* device tables */
    struct vkb_srv_table *parent;            /* device -> instance */
    vkb_dispatch dt;                         /* what handlers call (may hold emulation wrappers) */
    vkb_dispatch real;                       /* the driver's own entry points */
    uint32_t api_version;
    const vkb_pd_knowledge *pd;
    pthread_mutex_t lock;
    vkb_srv_mem *mems[256];                  /* hash by handle */
    struct vkb_emu_device *emu;
    struct vkb_pcache *pcache;               /* server_pcache.c */
    struct vkb_lazypipe *lazypipe;           /* server_lazypipe.c (VKBRIDGE_LAZY_PIPES=1) */
    VkPipelineStageFlags bx_dst;             /* server_bxdst.c: our catch-all barriers' exact destination (0: ALL_COMMANDS) */
    void *bx_census;                         /* server_bxdst.c: VKBRIDGE_BARRIER_CENSUS=1's counts */
    struct vkb_c2a *c2a;                     /* server_c2a.c (VKBRIDGE_NMSENC_FUSE=1) */
    struct vkb_dsmap *dsmap;                 /* server_dsmap.c */
    struct vkb_spvfix *spvfix;               /* server_spvfix.c */
    struct vkb_nulldesc *nulldesc;           /* server_nulldesc.c */
    struct vkb_bvmap *bvmap;                 /* server_bvmap.c */
    struct vkb_bufmap *bufmap;               /* server_bufmap.c */
    struct vkb_errata_dev *errata;           /* server_errata.c */
    uint32_t mem_types_seen;                 /* memory types this device has allocated in (logged once each) */
    struct vkb_report_dev *report;           /* server_report.c */
    struct vkb_async *async;                 /* server_async.c */
    struct vkb_vidyn *vidyn;                 /* server_vidyn.c */
    struct vkb_vpreplay *vpreplay;           /* server_vpreplay.c (GitHub #72, MK-51) */
    struct vkb_recipe *recipe;               /* server_recipe_layer.c (VKBRIDGE_RECIPE) */
    uint64_t engine_fp;                      /* instance: its engine's name + version hashed (the recipe's fingerprint) */
    void *inst_wire;                         /* instance: its create info as the client sent it, wire-encoded (W2 S2: the recipe's .dev) */
    size_t inst_wire_len;
    struct vkb_timeline *timeline;           /* server_timeline.c (VKB_EMU_TIMELINE) */
    struct vkb_semshare *semshare;           /* server_semshare.c: OPAQUE_FD timelines shared within the device */
    vkb_dispatch vmawatch_next;              /* server_vmawatch.c: the calls beneath its refusals */
    struct vkb_dab_dev *dab;                 /* server_dmabuf_ahb.c (VKB_EMU_DMABUF_AHB) */
    PFN_vkGetPhysicalDeviceFeatures2 vidyn_f2; /* instance: the feature query beneath server_vidyn.c's */
    /* instance: the queries beneath the promotion's (server_promote.c): fp16_hide's and the imitations' */
    PFN_vkGetPhysicalDeviceProperties promote_p1;
    PFN_vkGetPhysicalDeviceProperties2 promote_p2;
    PFN_vkGetPhysicalDeviceFeatures2 promote_f2;
    /* instance: the queries beneath gs_hide's (server_errata_gs.c), set only for its processes */
    PFN_vkGetPhysicalDeviceFeatures gs_f1;
    PFN_vkGetPhysicalDeviceFeatures2 gs_f2;
    PFN_vkGetPhysicalDeviceProperties gs_p1;
    PFN_vkGetPhysicalDeviceProperties2 gs_p2;
    /* instance: pv_zink_name (PV-08, server_errata_zink.c) for an instance made under the neutral engine name: the
     * queries beneath its wrappers, which hide again what PowerVR's "mesa zink" profile hid, vertexInputDynamicState aside */
    int zink_renamed;
    PFN_vkGetPhysicalDeviceFeatures zk_f1;
    PFN_vkGetPhysicalDeviceFeatures2 zk_f2;
    PFN_vkEnumerateDeviceExtensionProperties zk_ext;
    /* device: VK_EXT_device_fault for the loss record (server_lostlog.c): 1 enabled, 2 imitated (host tests), 0 not
     * offered (or off), -1 refused at vkCreateDevice (made without it), -2 listed without its deviceFault feature */
    int device_fault;
    /* device: its key in server_memreport.c (VK_EXT_device_memory_report), 0 when the driver does not report (or it is off) */
    uint32_t memreport;
    /* device: pipelineCreationCacheControl on at vkCreateDevice (the app's or turned on by the server where the driver has it):
     * the compile guard may ask for a pipeline-cache hit on the calling thread first (server_guard.c pcc_try) */
    int pcc;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 pvm_f2; /* instance: the image-format query beneath pv_mutable_linear's (server_errata_pvmutable.c) */
    int teardown_faulted; /* instance: a lost device of it faulted in its teardown (server_conn.c device_cleanup): left as it is */
    struct vkb_ssbo_inst *ssbo_inst;         /* instance: VKBRIDGE_SSBO_ALIGN's queries (server_ssbo.c) */
    struct vkb_ssbo_dev *ssbo_dev;           /* device: its bind counts */
    struct vkb_ssbo_offer *ssbo_offer;       /* instance: the Performance Plus offer's record for its process, or NULL */
    struct vkb_ssbo_offer_dev *ssbo_offer_dev; /* device: its texel buffer views counted for the offer */
    /* instance: the queries beneath msaa2_as_4's (server_errata_msaa.c) */
    PFN_vkGetPhysicalDeviceProperties msaa_p1;
    PFN_vkGetPhysicalDeviceProperties2 msaa_p2;
    PFN_vkGetPhysicalDeviceImageFormatProperties msaa_if1;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 msaa_if2;
    PFN_vkGetPhysicalDeviceSparseImageFormatProperties msaa_sp1;
    PFN_vkGetPhysicalDeviceSparseImageFormatProperties2 msaa_sp2;
} vkb_srv_table;

/* server_main.c */
extern PFN_vkGetInstanceProcAddr vkb_gipa;
/* A driver library without a loader (server_icd.c): its vk_icdGetInstanceProcAddr behind the loader's
 * part, or NULL where it has no loader-ICD interface. */
PFN_vkGetInstanceProcAddr vkb_icd_entry(void *lib, const char *lib_name);
extern vkb_dispatch vkb_global_dt;
extern int vkb_verbose;

void vkb_log_summary(void);

/* server_conn.c: the command buffer whose stream this thread is replaying (NULL otherwise), how many
 * of its commands have started, and the names of the last VKB_REPLAY_RING of them (for the crash
 * line). */
extern __thread VkCommandBuffer vkb_srv_replay_cb;
extern __thread uint32_t vkb_srv_replay_n;
extern __thread const char *vkb_srv_replay_ring[VKB_REPLAY_RING];
/* What the call this thread is making was asked to do, for the crash line (empty: nothing noted).
 * Cleared at each request. vkb_srv_note_pipeline_layout fills it before a pipeline layout reaches
 * the driver (a G710 r32p1 driver crashed inside vkCreatePipelineLayout with nothing more to go on). */
/* vkb_srv_crash_detail: vkb_crashctx.h (one thread-local struct) */
void vkb_srv_note_pipeline_layout(const VkPipelineLayoutCreateInfo *ci);
/* server_crashctx.c: records of the images, memory and graphics pipelines made last, and the crash
 * line's account of the dying call (cmd: its name) from the notes in common/vkb_crashctx.h. The
 * describe functions only read memory and format (the crash handler's). */
void vkb_crashctx_memory(VkDeviceMemory mem, uint64_t size, uint32_t type, uint64_t dedicated_image, const char *path);
int vkb_crashctx_describe(char *buf, size_t cap, const char *cmd);
int vkb_crashctx_where(char *buf, size_t cap, const void *addr); /* the faulting thread's name and what the address is in */
int vkb_crashctx_abort_message(char *buf, size_t cap); /* on SIGABRT: bionic's "abort message" mapping, quoted */
/* server_lost.c: a lost device stays one program's problem (a player log) */
void vkb_lost_device_init(vkb_srv_table *t);    /* beneath every layer: the latch (and its host imitation) */
void vkb_lost_device_destroy(vkb_srv_table *t);
void vkb_lost_mark(vkb_srv_table *t, const char *why); /* the bridge takes the device as lost (a contained bind fault) */
int vkb_lost_is(const vkb_srv_table *t);
/* server_conn.c: what a device's program left in it (destroy_left), then the driver's vkDestroyDevice; on a lost device
 * under the crash guard (1: it faulted, contained; the device and its instance are left) */
int vkb_srv_device_teardown(vkb_srv_table *t, int lost, int destroy_left);
int vkb_srv_instance_orphans(vkb_srv_table *inst); /* server_conn.c: an instance's devices left alive, cleaned up before it (0: one is kept) */
void vkb_srv_instance_release_stopped(vkb_srv_table *inst); /* server_conn.c: its stopped devices' contained-fault charge given back */
int vkb_lost_stopped(const vkb_srv_table *t);   /* a device (or an instance with one) never to be touched again */
int vkb_lost_refuse(const vkb_srv_table *t);    /* run_request: refuse the request */
void vkb_lost_stop(vkb_srv_table *t, const char *why); /* taken as lost and stopped: refused, never destroyed */
int vkb_lost_settle(vkb_srv_table *t);          /* before a device goes: its loss record's driver query done (0), or stuck: stopped (1) */
/* A GPU wait of VKB_HANG_REC_MS or more (server_wait.c, server_report.c): the loss record's lines as a "hang record", once per
 * device per hang episode (server_lostlog.c vkb_ll_hang). what: the wait, said; h/v: what it waited for (by 1: a fence, 2: a
 * timeline semaphore to v, 0: none, an idle wait). On the waiting thread; the lines on a thread of their own. */
#define VKB_HANG_REC_MS 5000
uint64_t vkb_lost_fault_last_ns(const vkb_srv_table *t, uint32_t *bursts); /* the device's last driver fault line (0: none) */
int vkb_ll_sem_timeline(uint64_t h); /* server_lostlog.c: made as a timeline (0: binary, or not known) */
void vkb_lost_hang(VkDevice d, const char *what, uint64_t h, uint64_t v, int by);
/* server_lostlog.c: what a lost device was given (the loss record) */
int vkb_ll_wanted(void);    /* not off (VKBRIDGE_LOST_REPORT=0) */
int vkb_ll_test_mode(void); /* VKBRIDGE_TEST_DEVICE_FAULT: 0 none, 1 va, 2 crash, 3 hang, 4 refuse */
int vkb_ll_cb_last(VkCommandBuffer cb, uint32_t *cmds, uint32_t *bytes, uint32_t *draws, uint32_t *disp, double *age_s);
void vkb_ll_cb_recorded(VkCommandBuffer cb, uint32_t cmds, size_t bytes, uint32_t draws, uint32_t disp, uint32_t copies,
                        const uint64_t *pipes, uint32_t npipes); /* server_conn.c: a client's stream ended */
void vkb_ll_pipeline(VkPipeline p, const uint64_t *h, const uint32_t *stg, uint32_t nh, int compute, int writes); /* server_guard.c */
int stages_write(const uint64_t *h, uint32_t nh); /* server_guard.c: 1 a stage writes buffer/image memory, 0 none, -1 not known */
int vkb_lost_async(const vkb_srv_table *t, const char *cmd); /* server_conn.c: an asynchronous call's lost answer on a lost device, counted (1) */
typedef struct vkb_srv_stuck_req {
    int pid;
    char comm[32];
    const char *cmd;
    double secs;
    char probe[300];
} vkb_srv_stuck_req;
int vkb_srv_stuck(double min_s, vkb_srv_stuck_req *out, int max); /* server_conn.c: requests stuck that wait by no design */
int vkb_srv_end_proc(int pid, const char *why);                   /* server_conn.c: a program's session ended, the driver untouched */
int vkb_srv_end_stuck(int pid, double after_s); /* server_conn.c: an ended program's threads still in the driver: named, its memory given back */
void vkb_lost_fault(int sig, const void *addr, uintptr_t pc, const char *lib, const char *lib_name, uintptr_t lib_off);
/* server_lost.c: the driver's event threads ("mali-event-hand") each device's vkCreateDevice started (server_instance.c, around
 * the driver's call): a fault on one with no device lost ends only that device's program (vkb_lost_fault). */
typedef struct vkb_evsnap {
    int on;            /* listed (Arm's driver, or the host imitation): the window's lock is held between begin and end */
    int unlocked;      /* the lock was not got in 2 s: the driver's call ran outside the window (counted, so the holder notes nothing) */
    unsigned gen0;     /* creates that missed the lock, at the window's start */
    int n_before, before[128];
    int n_now, now[128]; /* every event thread at the window's end: each must be in the map or new (else the map is not trusted) */
    int n_new, fresh[8];
    void *imi;         /* host imitation: the imitated event thread started in the window */
} vkb_evsnap;
void vkb_lost_evmap_begin(vkb_evsnap *s, int arm, const vkb_srv_proc *p);
void vkb_lost_evmap_end(vkb_evsnap *s, PFN_vkGetPhysicalDeviceQueueFamilyProperties query, VkPhysicalDevice pd);
void vkb_lost_evmap_assign(vkb_srv_table *t, vkb_evsnap *s); /* t registered: its threads noted (t NULL: the create failed) */
void vkb_crash_log_raw(const char *line, size_t n); /* server_main.c: a line from the crash handler */
int vkb_crash_frames(char *out, size_t cap, void *ucontext); /* server_crashsym.c: "crash-frame #NN pc ... (BuildId: ...)" lines */
int vkb_crash_abort_caller(void *ucontext, char *name, size_t cap); /* server_crashsym.c: the module that called abort() */
void vkb_crashctx_test_init(vkb_srv_table *t); /* VKBRIDGE_TEST_CRASH_CMD (host tests) */
/* server_conn.c, for the crash line: the client this thread serves (NULL: none), and the calls
 * other connection threads are inside of ("" if none). */
const vkb_srv_proc *vkb_srv_crash_client(void);
int vkb_srv_crash_others(char *buf, size_t cap);
/* A call in the driver at a contained fault, copied inside the signal handler (server_guard.c, GAP1-SNAP): a request of a
 * connection thread (cmd = command id + 1) or a guarded compile on any other thread (cmd 0: the server's background workers). */
typedef struct vkb_crash_call {
    int tid, pid;           /* pid: the request's program (0 for a compile) */
    uint32_t cmd;           /* command id + 1; 0: a compile */
    uint32_t device;        /* a compile's device (table id) */
    uint64_t since_ns;      /* when it began: a request on CLOCK_MONOTONIC_COARSE (conn->running_ns), a compile on CLOCK_MONOTONIC */
    const char *call, *ctx; /* a compile: its call, and what its thread was running (vkb_srv_current_cmd), or NULL; static strings */
    char comm[32];          /* a request's program */
    unsigned char torn;     /* its marker changed while it was copied (the call ended or a new one began meanwhile) */
} vkb_crash_call;
/* server_conn.c: the connection threads' requests running now, other than thread `self`'s, into out[max] (*more: those past max).
 * Async-signal-safe: atomic loads and plain copies, no lock. */
int vkb_srv_crash_snap(vkb_crash_call *out, int max, int self, int *more);

/* server_guard.c */
void vkb_guard_device_init(vkb_srv_table *t);
void vkb_guard_device_destroy(vkb_srv_table *t);
void vkb_guard_device_release(const vkb_srv_table *t, const char *why); /* its contained faults' charge given back, once */
/* first in a device's teardown: its compiles still in the driver past their callers end or stop first (server_guard.c);
 * wait_all 0 (a program waits for the reply): bounded, 1 = the device is to be left alive; 1 (its process is gone): until they end */
int vkb_guard_device_settle(vkb_srv_table *t, int wait_all);
void vkb_guard_code_stats(uint64_t *bytes, uint64_t *modules); /* module code the compile guard keeps for fallbacks and dumps */
/* server_codestore.c: one copy of each distinct shader module code, counted references (content-addressed: hash, size,
 * then every byte compared). VKBRIDGE_SHARED_CODE=0: a copy per reference (the old memory use). */
typedef struct vkb_code vkb_code;
vkb_code *vkb_code_put(const uint32_t *code, size_t size); /* a reference to the entry with this content (NULL: out of memory) */
vkb_code *vkb_code_ref(vkb_code *c);                       /* one more reference; returns c */
void vkb_code_unref(vkb_code *c);                          /* the entry goes with its last reference */
const uint32_t *vkb_code_words(const vkb_code *c);
size_t vkb_code_size(const vkb_code *c);
int vkb_code_shared(void);
void vkb_code_stats(uint64_t *held, uint64_t *unique, uint64_t *refs); /* bytes of every entry, of the distinct code, references */
/* server_codefile.c: the deferred creates' shader code in a file beside the program's .vkpc (VKBRIDGE_LAZY_CODEFILE=1) */
typedef struct vkb_codefile vkb_codefile;
vkb_codefile *vkb_codefile_open(const char *vkpc_path);                     /* <name>.code, shared by the process's devices; NULL: none */
void vkb_codefile_close(vkb_codefile *f);                                   /* synced; closed with its last user */
uint64_t vkb_codefile_put(vkb_codefile *f, const uint32_t *code, size_t size); /* its record (found or appended), 0: keep it in RAM */
int vkb_codefile_read(vkb_codefile *f, uint64_t rec, uint32_t *buf, size_t size); /* 0, or -1: the record did not check (marked bad) */
void vkb_codefile_sync(vkb_codefile *f);                                    /* appended records made durable */
void vkb_codefile_line(vkb_codefile *f, unsigned dev, const char *when);
/* server_spvmemo.c: the shader code memo - answers the layers work out from a module's code, kept per distinct code (found by a
 * hash, then every byte compared). A layer beneath it gets the entry's own copy of the code for the call; vkb_spv_memo_at(code, size)
 * is that entry when `code` is such a copy pinned for the running call on this thread (a pointer compare), else NULL. */
typedef struct vkb_spv_memo vkb_spv_memo;
enum { VKB_SM_CLIP, VKB_SM_BW_FIX, VKB_SM_BW_IMI, VKB_SM_COUNT };
void vkb_spvmemo_device_init(vkb_srv_table *t);
void vkb_spvmemo_device_destroy(vkb_srv_table *t);
int vkb_spvmemo_on(void);             /* the running request's device has the memo on (VKBRIDGE_SPV_MEMO not 0) */
void vkb_spvmemo_note_prescan(void);  /* counts a clip header pre-scan (the count line; 0 with the memo off) */
vkb_spv_memo *vkb_spv_memo_at(const void *code, size_t size);
vkb_code *vkb_spv_memo_blob(const void *code, size_t size);      /* a reference to the code store entry of a pinned copy, or NULL */
int vkb_spv_memo_fnv(const void *code, size_t size, uint64_t *v); /* 1: the code's FNV-1a is known (a pinned copy) */
void vkb_spv_memo_fnv_put(const void *code, size_t size, uint64_t v);
/* slot's answer under param (len bytes, <= 64) into val: 1 when kept; an answer with new code gives its words in *code / *size
 * (pinned for the call) */
int vkb_spv_memo_get(vkb_spv_memo *m, unsigned slot, uint64_t param, void *val, size_t len, const uint32_t **code, size_t *size);
/* keeps the answer; with new code (code/size), its own entry is made: its pinned copy returned (NULL: keep using your own) */
const uint32_t *vkb_spv_memo_set(vkb_spv_memo *m, unsigned slot, uint64_t param, const void *val, size_t len, const uint32_t *code,
                                 size_t size);
/* server_lazymod.c: the driver's shader modules made only while a pipeline is made (the bottom of the device's dispatch) */
void vkb_lazy_device_init(vkb_srv_table *t, const VkDeviceCreateInfo *ci);
void vkb_lazy_device_destroy(vkb_srv_table *t, int by_cleanup);
uint64_t vkb_lazy_modules_live(void);
int vkb_guard_mem_faults(const vkb_srv_table *t); /* memory faults contained on this device so far */
void vkb_guard_fault(int sig, void *addr, int code, uintptr_t pc, void *uc); /* crash handler: jumps back into a guarded driver call, if any */
/* crash handler, an uncontained fault: the pipeline compiles in flight become crash suspects for the next start (stuck-pipelines x=1) */
void vkb_guard_crash_suspects(int sig, const char *lib, int in_call, int drv_abort);
/* crash handler: the driver's own "mali-compiler" thread faulted: stopped where it is (returns when that does not apply, or when let go to die) */
void vkb_guard_compiler_park(int sig, const void *addr, uintptr_t pc, const char *lib, const char *lib_name, uintptr_t lib_off, int drv_abort);
int vkb_guard_driver_abort_may(void); /* crash handler, before the stack walk: an abort here could be the driver's */
int vkb_guard_driver_abort(const char *caller); /* crash handler: 1 when abort()'s caller is the GPU driver and that is handled as its fault */
void vkb_guard_abort_fault(int sig, void *addr, int code, uintptr_t pc, void *uc); /* crash handler: a driver abort inside a compile: as vkb_guard_fault */
/* fn(arg) armed like a driver compile (the startup probe): a fault in it, or a run past limit_s
 * (0: VKBRIDGE_COMPILE_TIMEOUT_S, < 0: none), jumps back; *sig: the fault's signal. */
enum { VKB_GUARD_DONE = 0, VKB_GUARD_CRASHED = 1, VKB_GUARD_TIMED_OUT = 2 };
int vkb_guard_run(const char *what, double limit_s, void (*fn)(void *), void *arg, int *sig);
int vkb_guard_armable(void); /* containment on and not used up */
void vkb_guard_watch_start(void); /* the compile watchdog's thread, started now if not yet (the switches read again) */
/* a fault or a time-out vkb_guard_run contained in a driver call of device dev: counted, and the memory fault
 * watchdog started (a call that then blocks on a lock the driver held ends its program) */
void vkb_guard_contained_elsewhere(const char *call, uint32_t dev);
/* One guard around every driver call a connection thread makes for its client (server_conn.c conn_main):
 * loop(arg) runs with a base arm; a fault outside any specific arm (compile, memory, End) jumps back and
 * vkb_guard_serve returns 1 with *f filled (loop is then called again by the caller after its recovery);
 * 0 when loop returned. Without containment (VKBRIDGE_NO_CRASH_GUARD=1, VKBRIDGE_REQ_GUARD=0) loop runs
 * unarmed. Armed once per thread: no work per request. */
typedef struct vkb_guard_caught {
    int sig, code;
    void *addr;
    uintptr_t pc;
    unsigned snap; /* server_guard.c: the calls in flight at the fault, copied in the handler (0: none) */
    uintptr_t ra[6]; /* the return addresses above the fault (frame records), newest first */
    int nra;
    uint64_t t_mono, t_wall; /* server_guard.c: CLOCK_MONOTONIC / CLOCK_REALTIME ns read in the handler, at the signal (0: unknown) */
} vkb_guard_caught;
int vkb_guard_serve(void (*loop)(void *), void *arg, vkb_guard_caught *f);
/* After vkb_guard_serve caught a fault in a client's request: the CONTAINED line (call: the request or the
 * replayed command; where: its place in a replay, or NULL), the fault's detail, the device t stopped (taken
 * as lost, refused, never destroyed; t NULL or not a device: nothing stopped), the stall watchdog started.
 * Returns the number contained in the process. */
int vkb_guard_request_contained(vkb_srv_table *t, const char *call, const char *where, const vkb_guard_caught *f);
/* server_conn.c, the exit timing (EXITDIAG, Mali-G925 r49p1: a contained vkQueueSubmit2 fault in the game ~1 s after the player
 * quit, while explorer.exe left and its device was cleaned up within 0-56 ms of the fault line; the order was not known: the
 * account prints 30-95 ms after the signal). After a CONTAINED line and its account: one line with the signal's own time and the other
 * programs' exits near it (connection ended / left / cleanup start..end, ms from the signal); the exits that end after it get
 * a line of their own (vkb_proc_cleanup's caller). mono_ns/wall_ns: the handler's stamps (0: not known, nothing said). */
void vkb_exit_times_at_fault(uint64_t mono_ns, uint64_t wall_ns, uint32_t dev, int pid, const char *comm);
const uint32_t *vkb_guard_lut_standin(size_t *size); /* the compile watchdog's UE4 LUT stand-in */
int vkb_guard_stuck_applied(void); /* -1: no stuck-pipelines file read; else pipelines given their fallback at once (session card) */
/* The compile watchdog's interrupt in a mode (VKBRIDGE_COMPILE_TIMEOUT_S wins); why: its source */
double vkb_guard_timeout_s(int mode, const char **why);
double vkb_guard_limit_s(VkDevice device);           /* a device's compile limit in s, 0 = none (server_async.c late mode) */
void vkb_guard_set_thread_own(int on);                /* this thread's compute compiles are the server's own (BC converters): no stuck list, no fallback */
int vkb_guard_device_dying(VkDevice device);          /* 1: the device is being destroyed: its compiles fail from now on */
int vkb_guard_cut_take(void);                         /* 1: a compile on this thread was cut at its limit since the last call */
double vkb_guard_thread_late_cap(void);               /* what that is on this thread now (0: none) */
void vkb_guard_set_thread_late_cap(double s);         /* this thread's compiles get s as their limit (late compile workers) */

/* server_probe.c: the startup capability probe (device profile in the cache directory). Runtime
 * flags its results set: */
#define VKB_PROBE_FLAG_LUT_NOW 0x1u     /* UE4 LUT pipelines get their stand-in at once (compiler spin) */
#define VKB_PROBE_FLAG_GS_FOLD 0x2u     /* layer-only geometry stages folded into the vertex shader */
#define VKB_PROBE_FLAG_SPIRV_FIX 0x4u   /* server_spvfix.c on whatever the vendor */
#define VKB_PROBE_FLAG_TX_ETC2 0x8u     /* BC transcoders that did not build: those formats decoded */
#define VKB_PROBE_FLAG_TX_EAC 0x10u
#define VKB_PROBE_FLAG_TX_ASTC 0x20u     /* BC2 / BC3 -> ASTC */
#define VKB_PROBE_FLAG_TX_ASTC_HDR 0x40u
#define VKB_PROBE_FLAG_TX_BC7 0x10000u   /* BC7 -> ASTC: its own (the biggest; BC2 and BC3 build where it does not). Was 0x8000, MK_FP16's bit: a died bc_transcoders read as MK-20 */
#define VKB_PROBE_FLAG_TX_ALL 0x10078u
/* BC converter variants the probe found wrong on this driver (bc_variants: did not build, hung, or a byte differed from
 * the old variant's output): one dispatch a run (REGION_TABLE) off, the palette search off for BC1 -> ETC2 / BC4 / BC5 -> EAC */
#define VKB_PROBE_FLAG_BC_TAB 0x40000u
#define VKB_PROBE_FLAG_BC_PAL_ETC2 0x80000u
#define VKB_PROBE_FLAG_BC_PAL_EAC 0x100000u
/* ... and VKBRIDGE_BC_FAST's BC1 -> ETC2 palette variants (the palette ones stay) */
#define VKB_PROBE_FLAG_BC_FAST_ETC2 0x400000u
/* ... and its BC7 -> ASTC variants (today's stay). 0x400000 and 0x1000000 stay the BC fast ones (test49p's bits); the PowerVR
 * line had them too (PV_NAMES, PV_V3D_ARRAY1) and moved in test50 (PV_NAMES 0x40000000, PV_V3D_ARRAY1 bit 32: 33 flags, so 64 bits) */
#define VKB_PROBE_FLAG_BC_FAST_ASTC 0x1000000u
#define VKB_PROBE_FLAG_BC_ALL 0x15c0000u
#define VKB_PROBE_FLAG_WAIT_LOST 0x20000u /* waits: a timeline wait that timed out answered VK_ERROR_DEVICE_LOST, the device
                                           * fine after (Arm job-manager drivers); server_wait.c checks such answers */
/* The MK probes (one per Mali driver erratum it can tell): the bug's own pattern was seen. Their
 * results reach the errata decisions (server_errata.c) through vkb_errata_set_probe_source. */
#define VKB_PROBE_FLAG_MK_WAIT 0x80u        /* wait_eintr: a wait failed or ended early after a signal (MK-01) */
#define VKB_PROBE_FLAG_MK_FLIP 0x100u       /* viewport_flip: a negative-height viewport drawn upside down (MK-02) */
#define VKB_PROBE_FLAG_MK_BITWISE 0x200u    /* bitwise_vec: wrong lanes from swizzle-fed vector bitwise ops (MK-03) */
#define VKB_PROBE_FLAG_MK_DYN 0x400u        /* dyn_state: dynamic state lost or stale across a pipeline bind (MK-04) */
#define VKB_PROBE_FLAG_MK_VB 0x800u         /* vb_strides: multi-binding strides applied by array index (MK-05) */
#define VKB_PROBE_FLAG_MK_VB_SINGLE 0x1000u /* vb_strides: single-binding calls wrong too - the split cannot fix it (option B) */
#define VKB_PROBE_FLAG_MK_CHURN 0x2000u     /* rendering_churn: a re-made view rendered with stale state (MK-06) */
#define VKB_PROBE_FLAG_MK_VIEW3D 0x4000u    /* view3d_layers: a 3D image's REMAINING slices view wrong (MK-07) */
#define VKB_PROBE_FLAG_MK_FP16 0x8000u      /* fp16_math: 16-bit float arithmetic gave wrong results (MK-20) */
#define VKB_PROBE_FLAG_MK_ALL 0xff80u
/* The PowerVR probes (PV-nn: Imagination's driver), used like the MK ones. 0x200000 is the first bit free on this line
 * (0x40000-0x100000 are the BC variants' here; feat/powervr-bridge used 0x80000 for PV-02) */
#define VKB_PROBE_FLAG_PV_MUTABLE 0x200000u /* pv_mutable_linear: a mutable-format LINEAR dma-buf image query refused though the image works (PV-02) */
/* PV-01: 0x40000000, the last 32-bit bit free (test50: 0x400000, PVR-ALL's pick, is VKBRIDGE_BC_FAST's BC1 -> ETC2 verdict on the
 * PERF line; feat/powervr-bridge had PV-01 at 0x40000, the BC table's bit on this line) */
#define VKB_PROBE_FLAG_PV_NAMES 0x40000000u /* pv_names: an input reads zero beside an output of the same OpName (PV-01) */
#define VKB_PROBE_FLAG_PV_BGRA_STORE 0x800000u /* pv_bgra_store: storage writes to a B8G8R8A8 image land in R8G8B8A8 byte order (PV-07) */
#define VKB_PROBE_FLAG_PV_ALL 0x40a00000u
/* view3d_layers on PowerVR (PV-04): the base layer of a 3D image's 2D-array view ignored with explicit counts too (the pattern),
 * and which forms of the fix the same run proved on the driver (the others are only set beside it). feat/powervr-bridge had the
 * pattern at 0x800000, pv_bgra_store's bit on this line; it is 0x8000000 here (PV-03's _STORAGE_READ bit there, not on this line) */
#define VKB_PROBE_FLAG_PV_VIEW3D 0x8000000u        /* the pattern: view_counts cannot fix it */
#define VKB_PROBE_FLAG_PV_V3D_ARRAY1 0x100000000ull /* a one-slice 2D-array view keeps its base layer (views of one slice need no fix) */
#define VKB_PROBE_FLAG_PV_V3D_2D1 0x2000000u       /* a 2D view of a slice keeps its base layer (a one-slice view is rendered through one) */
#define VKB_PROBE_FLAG_PV_V3D_COPY 0x4000000u      /* rendering through a 2D-array image of the bridge's own, copied in and out, is right */
#define VKB_PROBE_FLAG_PV_V3D_FB 0x10000000u       /* a feedback loop in a 3D image's multi-slice 2D-array view reads wrong where the same loop in a plain 2D-array
                                                    * image is right (sub-case 5 and 7; PowerVR CXTP 25.3): the second pattern of pv_view3d_base */
#define VKB_PROBE_FLAG_PV_V3D_FBCOPY 0x20000000u   /* ... and the loop through the copy form (a 2D-array image of the bridge's own, the pass split at the
                                                    * barrier) is right (sub-case 6) */
#define VKB_PROBE_FLAG_PV_V3D_ALL 0x13e000000ull
#define VKB_PROBE_FLAG_PV_FBLOOP 0x80000000u       /* view3d_layers sub-case 8 (pv_fbloop_split, PV-06; PowerVR CXTP 25.3, Pixel 11): a feedback loop in a plain
                                                    * 2D-array image reads wrong (sub-case 7) and the same loop with the pass ended at the barrier and begun again
                                                    * with LOAD, no copy, is right */
#define VKB_PROBE_FLAG_FMT4444 0x200000000ull /* fmt4444: an A4R4G4B4 texture samples wrong where the same 16 bits in a B4G4R4A4 image
                                              * with the channel swizzle read right (the fix's form proven on the driver) */
#define VKB_PROBE_FLAG_MK_VPINDEX 0x400000000ull /* viewport_flip two_viewports: both instances (ViewportIndex 0 and 1 from the vertex
                                                 * shader) drawn in viewport 0 - the index ignored (vs_vpindex, MK-50, issue #72) */
int vkb_probe_flag(uint64_t f);
/* The bc_variants probe on this server's GPU: 1 it ran (VKB_PROBE_FLAG_BC_* say what it turned off), 0 not yet (left to
 * the background part, or no profile yet), -1 it will not run in this process (the probe off, could not set up, skipped).
 * Lock-free: read on BC image creation. */
int vkb_probe_bc_variants(void);
/* BC fast converters on only on measured GPUs (G720, G925); the bc_variants probe checks their variants only then (or with VKBRIDGE_BC_FAST set); the rest of it is test47's */
void vkb_log_subgroups(const char *name, uint32_t width, const VkPhysicalDeviceSubgroupProperties *sgp,
                       const VkPhysicalDeviceSubgroupSizeControlProperties *sgc, const VkPhysicalDeviceVulkan13Features *f13);
/* the BC conversions measured GPU ns and texels so far (server_emu_bcn.c); the perf line window takes the difference */
void vkb_emu_bcn_totals(uint64_t *gpu_ns, uint64_t *texels);
int vkb_bc_gpu_measured(const char *name);
int vkb_bc_gpu_wide(const char *name);
int vkb_bc_gpu_listed(const char *name);
int vkb_probe_bc_fast_unchecked(void);
int vkb_bc_fast_gate(const char *deviceName, int *explicit_env);
/* The ssbo_align probe (VKBRIDGE_SSBO_ALIGN, server_ssbo.c): 1 it passed, -1 it did not (failed, crashed, hung, died,
 * could not set up), 0 no result (not run yet, skipped, the probe off). *failed: its failed cases (VKB_SSBO_CASE_*);
 * detail: "<status>: <what it saw>". */
#define VKB_SSBO_DETAIL 480
/* vkd3d-proton builds whose raw SRV/UAV storage buffers share the CBV storage-buffer set (mb_ssbo_share) set this bit of
 * engineVersion (a patch number no release reaches); the bridge clears it before the driver sees the instance */
#define VKB_VKD3D_SHARE_MARK 0x800u
#define VKB_SSBO_CASE_CONTROL 1u /* offsets the driver allows */
#define VKB_SSBO_CASE_SET16 2u   /* 16, 32, 48 past a 256-byte boundary through a descriptor set write */
#define VKB_SSBO_CASE_DYN16 4u   /* ... through dynamic offsets */
#define VKB_SSBO_CASE_PUSH16 8u  /* ... through a push descriptor */
#define VKB_SSBO_CASE_TMPL16 16u /* ... through an update template */
#define VKB_SSBO_CASE_OOB16 32u  /* reads past the range at 16 and 48 give 0 (robustBufferAccess2) */
#define VKB_SSBO_CASE_SET4 64u   /* 4, 8, 12 through a descriptor set write (only for VKBRIDGE_SSBO_ALIGN below 16) */
int vkb_probe_ssbo_align(uint32_t *failed, char *detail, size_t cap);
void vkb_probe_device(vkb_pd_knowledge *k, VkInstance inst, const vkb_dispatch *idt, VkPhysicalDevice pd);
void vkb_probe_start_background(void); /* what did not fit the start's budget */
/* How many probe devices the start's probes abandoned in this process (a fault or a hang inside the driver: never destroyed,
 * the driver may hold a lock or a half-made object of theirs). The first start after every bridge update probes again (the
 * profile's key holds the build), and on the G720 tablet (G720 r44p1) view3d_layers faults there each time; that first start's
 * Overwatch range load hung the GPU (t127, OWINSTALLHANG 11-30). With any, the separate server starts itself again before it
 * listens (vkb_probe_restart_hook; VKBRIDGE_PROBE_REEXEC=0 keeps the old way); the run continues from the profile. */
int vkb_probe_abandoned_at_start(void);
extern int (*vkb_probe_restart_hook)(int abandoned);
void vkb_probe_write_md(FILE *f);
void vkb_probe_write_json(FILE *f);
int vkb_probe_issues(void (*cb)(void *arg, const char *line), void *arg);
/* What a GPU's probe results decide in a mode (VKB_MODE_*), re-run on the raw results as recorded
 * (switching mode never re-probes): the emulation mask (from what the GPU had before the probe)
 * and the runtime flags. 0 when the GPU has no profile. For feat/safe-mode's per-mode masks. */
int vkb_probe_decide_mode(const uint8_t uuid[VK_UUID_SIZE], int mode, uint32_t *emu, uint64_t *flags);
/* How the process ends, for a probe in flight (async-signal-safe): a stop (SIGTERM, the app gone)
 * leaves it to be run again, a crash outside the probe's guard makes it died. */
void vkb_probe_mark_end(int sig, int crashed);
void vkb_probe_crash_marks(int all); /* 1: every fatal signal but SIGKILL reaches vkb_probe_mark_end */
void vkb_probe_client_work(void); /* a client connected or compiled (the bc_variants quiet wait) */
void vkb_probe_clients_gone(int gone); /* 1: the last client process left (a kill now is the session's end) */

/* server_report.c: the session report (<log dir>/malibridge-report.md and .json) */
void vkb_report_session(const char *log_path); /* a session starts (its server log's path; NULL: none) */
int vkb_report_dir(char *out, size_t cap);      /* the session folder (the report's): 1 when known */
void vkb_report_log(int level, const char *fmt, const char *msg); /* every log line */
void vkb_report_hello(vkb_srv_proc *p);
void vkb_report_gone(vkb_srv_proc *p);
void vkb_report_instance(vkb_srv_table *t, const VkInstanceCreateInfo *ci);
void vkb_report_device(vkb_srv_table *inst, const VkDeviceCreateInfo *ci, VkResult r, const char *dropped_features,
                       const char *not_passed_exts);
void vkb_report_device_init(vkb_srv_table *t); /* device-lost watch on submissions and waits */
void vkb_report_device_destroy(vkb_srv_table *t);
void vkb_report_lost_cause(int pid, const char *line); /* the loss record's line (server_lostlog.c): the first per process */
void vkb_report_features(const VkPhysicalDeviceFeatures *want, const VkPhysicalDeviceFeatures *have, char *out, size_t cap);
const char *vkb_srv_env_list(char *out, size_t cap); /* <cache dir>/env as applied (server_pcache.c) */
const char *vkb_srv_env_list_from(char *out, size_t cap, int app); /* only the app's passthrough lines (1) or the others (0) */
void vkb_report_compile(vkb_srv_table *t, int compute, uint32_t n, double ms, VkResult r, const char *slow_stages);
/* Pipelines the driver built with creation feedback, and how many of them it found in the pipeline cache (server_guard.c). */
void vkb_report_cache_hits(vkb_srv_table *t, uint64_t built, uint64_t hits);
int vkb_report_frames(uint64_t *presents, double *t_last); /* busiest live process's presents (frames line) */
/* server_heapkind.c: memory by kind of object (memkind:/memtop: lines). vkb_hk_cmd[cmd]: 0, or the command's kind
 * (bits 0-4) | 0x40 destroy/free | 0x80 measured; run_request brackets such a handler with begin/end. */
extern uint8_t vkb_hk_cmd[];
long vkb_hk_begin(uint8_t hk);
void vkb_hk_end(uint8_t hk, vkb_srv_proc *p, long before_kb, int refused); /* refused: the create answered an error (no object) */
extern __thread char vkb_hk_detail[200]; /* server_heapkind.c: what the running call made, for its "bigcall:" line */
void vkb_hk_proc_gone(vkb_srv_proc *p); /* a client ended: its leftovers leave the memkind counts, its slot is freed */
long vkb_hk_anon_kb(void);
/* server_memory.c: the process's memory map, for the growth, cut and crash lines (a runaway pre-cache compile on the G925 ended in
 * Scudo's 'internal map failure' with RAM free: a per-process limit, the map count or the address space). Plain open/read/close
 * (also from the crash handler). Writes "VMAs N of max M, VmSize X MB" (an unreadable part as '?'); returns its length. */
int vkb_mem_map_text(char *buf, size_t cap);
long vkb_hk_gpu_kb(void); /* server_heapkind.c: the driver's own GPU pages (statm shared less the apps' booked allocations), KB; -1 */
void vkb_hk_init(void);    /* server_heapkind.c: once, after <cache dir>/env is loaded (VKBRIDGE_HEAPKIND) */
/* server_memory.c: what the server's memory did while a device went (a player log): begin before its teardown, say after
 * ("device N gone (why): the server's heap -X MB, memory -Y MB"); a device's test hold (VKBRIDGE_TEST_DEVICE_HOLD_MB) */
typedef struct { long long heap_b; long anon_kb; double t0; } vkb_mem_end;
/* server_memory.c: where the 'mem-live' file goes (the socket's directory); set once, before the memory thread starts */
void vkb_mem_live_dir(const char *socket_path);
/* the folder of the server's socket (mem-live, display-hz, perf-cap live there); "" before vkb_mem_live_dir */
const char *vkb_mem_live_dir_get(void);
void vkb_mem_end_begin(vkb_mem_end *e);
void vkb_mem_end_say(const vkb_mem_end *e, uint32_t id, const char *why);
void vkb_mem_device_test_hold(uint32_t id, int on);
int vkb_hk_kind_line(char *buf, size_t cap, int force);
int vkb_hk_top_line(char *buf, size_t cap, int low_entered);
int vkb_hk_clients(int *pids, char (*comms)[32], int64_t *bytes, int64_t *pipes, int max); /* connected clients' names, server bytes, pipelines */
void vkb_hk_tick(int low_entered, int lines); /* the mem: thread, every 5 s: memkind/memtop lines when due */
int vkb_hk_self_oom(char *buf, size_t cap); /* server_heapkind.c: the server's own "oom_score/adj" for the mem: line */
double vkb_srv_running_longest(int pid, const char **name, char *detail, size_t cap); /* server_conn.c: the process's longest running request (s, 0: none); detail (may be NULL): where inside it (the replayed command, the thread's state) or "" */

/* server_async.c: graphics pipelines compiled in the background (VKBRIDGE_ASYNC_COMPILE) */
void vkb_async_device_init(vkb_srv_table *t);
void vkb_async_device_destroy(vkb_srv_table *t); /* first: its workers call every layer beneath */
void vkb_async_device_left_alive(vkb_srv_table *t); /* its compile summary when the device stays alive (server_guard.c) */

/* server_promote.c: Vulkan 1.2 / 1.3 offered on a driver below them, from its extensions
 * (VKBRIDGE_PROMOTE_API; VKBRIDGE_FAKE_API=1.x takes the host driver as that version) */
void vkb_promote_decide(const vkb_dispatch *idt, VkPhysicalDevice pd); /* the self-test, per GPU */
void vkb_promote_instance_install(vkb_srv_table *t);
void vkb_promote_fake_instance_init(vkb_srv_table *t); /* host tests: VKBRIDGE_FAKE_ANDROID_QUEUE=protfeat, beneath every layer */
/* vkCreateDevice: core feature structures the driver lacks turned into the extensions', those
 * extensions enabled; returns the extension list (*n updated; may be a new array in a) */
const char **vkb_promote_device_create_info(vkb_srv_table *inst, VkPhysicalDevice pd, VkDeviceCreateInfo *ci, const char **exts,
                                            uint32_t *n, vkb_arena *a);
PFN_vkGetDeviceProcAddr vkb_promote_gdpa(PFN_vkGetDeviceProcAddr real); /* VKBRIDGE_FAKE_API: core names a 1.1 driver lacks */
uint32_t vkb_promote_fake_api(void); /* VKBRIDGE_FAKE_API (host tests) as a version, 0: off */
void vkb_promote_device_cmds(vkb_srv_table *t, const VkDeviceCreateInfo *ci); /* after the load: commands the device lacks left out (Huawei) */
void vkb_promote_device_queues(vkb_srv_table *t, const VkDeviceCreateInfo *ci); /* after the cmds: a queue the device was not made with never reaches the loader (Huawei) */
void vkb_promote_device_init(vkb_srv_table *t);    /* before t->dt is made: SPIR-V lowered beneath every layer */
void vkb_promote_device_destroy(vkb_srv_table *t);
/* server_children.c: the driver's pools, pipelines, modules, layouts, caches and query pools per
 * device; destroy_left (a process gone without destroying its device): what is left is destroyed */
void vkb_children_device_init(vkb_srv_table *t);
void vkb_children_device_destroy(vkb_srv_table *t, int destroy_left);
long vkb_children_cmdpools(VkDevice d); /* the command pools alive on device d (-1: not noted) */
uint64_t vkb_children_modules_live(void); /* the driver's shader modules alive on every device (the memory line) */
void vkb_children_fake_init(vkb_srv_table *t); /* host tests: VKBRIDGE_FAKE_MISSING=pvrdestroy */
/* server_cmdtrim.c: idle command pools trimmed while memory is tight (VKBRIDGE_CMDPOOL_TRIM) */
void vkb_cmdtrim_device_init(vkb_srv_table *t);
void vkb_cmdtrim_device_destroy(vkb_srv_table *t); /* from vkb_children_device_destroy, before the pools go */
unsigned vkb_cmdtrim_tick(int tight);               /* the memory thread, every 5 s */
long vkb_cmdtrim_pools(void);
/* server_cbreuse.c: how the client re-submits its recordings (VKBRIDGE_CBREUSE=1, log only, off by default) */
void vkb_cbreuse_device_init(vkb_srv_table *t);
void vkb_cbreuse_device_destroy(vkb_srv_table *t); /* from vkb_children_device_destroy, before the pools go */
/* The version offered and the driver's for a GPU, and what the next version lacks; 0: not known */
int vkb_promote_describe(const uint8_t uuid[VK_UUID_SIZE], uint32_t *offered, uint32_t *drv, const char **missing);
void vkb_promote_write_apps_file(void);           /* <cache dir>/apps-vulkan, after the self-test */

/* server_spvfix.c */
void vkb_spvfix_device_init(vkb_srv_table *t);
void vkb_spvfix_device_destroy(vkb_srv_table *t);
/* server_wlsauto.c: the shared-memory guard learned from a game's own GPU faults (VKBRIDGE_WLS_AUTO=1; off by default) */
extern int vkb_wlsauto_on;                                                       /* fault addresses are looked for */
int vkb_wlsauto_device(vkb_srv_table *t, const VkPhysicalDeviceProperties *p);  /* 1: this process has learned it */
void vkb_wlsauto_fault(const int *pids, int n, uint64_t va, uint32_t status);   /* the game processes a fault line may be of */
void vkb_wlsauto_frames(int pid);                                                /* a perf window of pid with frames */
/* host tests: VKBRIDGE_FAKE_MISSING=ycbcrcompute, beneath every layer (before the crash guard) */
void vkb_spvfix_fake_init(vkb_srv_table *t);
/* a compute pipeline the driver refused: the first is logged with its layout's YCbCr samplers */
void vkb_spvfix_compute_failed(vkb_srv_table *t, uint32_t n, const VkComputePipelineCreateInfo *ci, VkResult r);

/* server_pools.c */
void vkb_pools_device_init(vkb_srv_table *t);
void vkb_pools_device_destroy(vkb_srv_table *t);
uint64_t vkb_pools_overflow_live(void); /* overflow descriptor pools alive, every device */

/* server_trace.c */
void vkb_trace_device_init(vkb_srv_table *t);
int vkb_nocomp_wanted(void); /* VKBRIDGE_NO_COMPRESSION (experiment) */
void vkb_nocomp_device_init(vkb_srv_table *t, int enabled);
void vkb_quirks_device_init(vkb_srv_table *t); /* server_quirks.c */

/* server_errata.c: driver errata, fixed just above the driver */
enum {
    VKB_ERRATUM_WAIT_RETRY,      /* MK-01 waits fail with -3 after a signal */
    VKB_ERRATUM_VIEWPORT_FLIP,   /* MK-02 negative viewport height ignored */
    VKB_ERRATUM_BITWISE_SCALAR,  /* MK-03 integer vector bitwise op on a swizzle miscompiled */
    VKB_ERRATUM_DYN_REEMIT,      /* MK-04 dynamic state lost across pipeline binds */
    VKB_ERRATUM_VB_SPLIT,        /* MK-05 vkCmdBindVertexBuffers2 strides by array index */
    VKB_ERRATUM_VIEW_QUARANTINE, /* MK-06 vkCmdBeginRendering reuses stale view state */
    VKB_ERRATUM_VIEW_COUNTS,     /* MK-07 3D image as 2D array with VK_REMAINING_ARRAY_LAYERS */
    VKB_ERRATUM_CLAMP_ZERO,      /* MK-32 min/max/clamp with a zero limit on a constant-selected value */
    VKB_ERRATUM_CULL_NONTRI,     /* MK-16 vkCmdSetCullMode culls points and lines */
    VKB_ERRATUM_DEDICATED_IMPORT, /* MK-39 a dedicated-allocation struct on an import fails or crashes */
    VKB_ERRATUM_FP16_HIDE,       /* MK-20 16-bit float arithmetic wrong (Mali-G715 r54) */
    VKB_ERRATUM_STENCIL_LAYOUT,  /* MK-11 a separate stencil layout in a render pass ignored */
    VKB_ERRATUM_VB_BAKE,         /* MK-05 option B: dynamic strides wrong in single-binding calls too */
    VKB_ERRATUM_GS_HIDE,         /* issue #11: r38p1 beta segfaults compiling Zink's geometry shaders */
    VKB_ERRATUM_SPLIT_VARYING,   /* MK-47 a fragment input at a Component > 0 of a whole-vector output reads wrong */
    VKB_ERRATUM_IMPORT_SERIAL,   /* MK-48 r44: an import beside another device's memory calls faults in the driver */
    VKB_ERRATUM_PV_MUTABLE_LINEAR, /* PV-02 PowerVR: the query for a mutable-format LINEAR dma-buf image says no, the image works */
    VKB_ERRATUM_PV_BGRA_STORE,   /* PV-07 PowerVR: storage writes to a B8G8R8A8 image land in R8G8B8A8 byte order */
    VKB_ERRATUM_PV_NAMES,        /* PV-01 PowerVR: a vertex input reads zero beside an output of its OpName */
    VKB_ERRATUM_PV_VIEW3D_BASE,  /* PV-04 PowerVR: a 3D image's 2D-array view renders from slice 0 whatever its base layer (explicit counts too) */
    VKB_ERRATUM_PV_FBLOOP_SPLIT, /* PV-06 PowerVR: an in-pass feedback loop (ATTACHMENT_FEEDBACK_LOOP_OPTIMAL, a barrier inside the pass) reads wrong; the pass is split at the barrier */
    VKB_ERRATUM_PV_ZINK_NAME,    /* PV-08: PowerVR's driver hides features from the engine name "mesa zink" */
    VKB_ERRATUM_FRAGDEPTH_NODEPTH, /* MK-49 G925 r49p1: a fragment shader writing FragDepth into a rendering with no depth attachment never finishes */
    VKB_ERRATUM_FMT4444,         /* A4R4G4B4 textures sample wrong (the probe's pattern): held as B4G4R4A4, views swizzled back */
    VKB_ERRATUM_VS_VPINDEX,      /* MK-50 Mali-G615 r44p1: a ViewportIndex written by the vertex shader ignored (issue #72) */
    VKB_ERRATUM_VP_REPLAY,       /* MK-51 the same driver: such draws replayed once per viewport (server_vpreplay.c), MK-50's hide steps aside */
    VKB_ERRATUM_DTEST_NEVER,     /* MK-52 Mali: a depth test off with compare op NEVER still discards every fragment (reported in DroidDeck PR #3102) */
    VKB_ERRATUM_UNWRITTEN_RT,    /* MK-53 Mali-G925: colour attachments a fragment shader has no output for (write mask on) read 0 after the pass (RE3 DX12 black) */
    VKB_ERRATUM_AHB_TWIN,        /* PR #35: r32p1 has no requirements or layout for an unbound AHardwareBuffer image */
    VKB_ERRATUM_MSAA2_AS_4,      /* PR #35: 1x/4x MSAA only; 2x asked anyway (DXVK's D3D9) is made 4x */
    VKB_ERRATUM_EXAMPLE,         /* a no-op, the pattern of a fix */
    VKB_ERRATA_COUNT
};
enum { VKB_ERRATA_PROBE_NOT_RUN, VKB_ERRATA_PROBE_PASS, VKB_ERRATA_PROBE_FAIL };
void vkb_errata_device_init(vkb_srv_table *t);
void vkb_errata_device_destroy(vkb_srv_table *t);
int vkb_errata_on(const vkb_srv_table *t, int id); /* VKB_ERRATUM_* decided on for this device */
const char *vkb_errata_name(int id);
void vkb_errata_set_probe_source(int (*fn)(const char *probe)); /* the probe's record: VKB_ERRATA_PROBE_* */
/* server_mode.c: the mode, safe (the default) or performance - VKBRIDGE_MODE in <cache dir>/env,
 * then in the environment, then <cache dir>/mode (Setup), then the default */
enum { VKB_MODE_SAFE, VKB_MODE_PERFORMANCE };
enum { VKB_MODE_SRC_DEFAULT, VKB_MODE_SRC_FILE, VKB_MODE_SRC_ENV, VKB_MODE_SRC_CACHE_ENV, VKB_MODE_SRC_PRESET_FILE, VKB_MODE_SRC_PRESET_BUILTIN };
int vkb_mode(void);         /* as last read (the first call reads it) */
int vkb_mode_refresh(void); /* read again (each vkbQueryServer and vkCreateDevice); logs a change */
int vkb_mode_source(void);  /* VKB_MODE_SRC_* */
const char *vkb_mode_name(int mode);
const char *vkb_mode_source_name(void); /* "Setup", "the default", ... */
const char *vkb_mode_summary(int mode);
/* Each MK erratum's decision in both modes ([VKB_MODE_*]) for a GPU and driver, with the reason,
 * as vkCreateDevice would make it now (the session report); returns the rows filled */
typedef struct vkb_errata_row {
    int id;
    const char *name, *mk, *probe;
    int probe_gates, probe_result, has_fix;
    int on[2];
    char why[2][320];
} vkb_errata_row;
int vkb_errata_explain(const VkPhysicalDeviceProperties *props, const char *driver_info, vkb_errata_row rows[VKB_ERRATA_COUNT]);
/* The startup probe of erratum id on its probe device: when VKBRIDGE_ERRATA_IMITATE names it (host
 * builds), its imitation goes beneath *d, which the probe then calls - the probe sees the bug an
 * affected driver has. Returns what vkb_errata_probe_end takes (NULL: nothing imitated). */
void *vkb_errata_probe_begin(int id, vkb_dispatch *d, VkDevice dev, VkPhysicalDevice pd, uint32_t api);
int vkb_wait_fake_lost(void); /* server_wait.c: VKBRIDGE_WAIT_FAKE_LOST (the imitation of VKB_PROBE_FLAG_WAIT_LOST's bug) */
void vkb_errata_probe_end(void *h);
/* FNV-1a of a module's SPIR-V as the app made it: a module an erratum rewrote is named by the
 * code it was rewritten from (server_errata_bitwise.c); what layers beneath the errata hash with */
uint64_t vkb_spv_app_hash(const uint32_t *code, size_t size);
/* Plain FNV-1a of the bytes (no mapping back): the name of exactly this code */
uint64_t vkb_spv_code_hash(const uint32_t *code, size_t size);
int vkb_errata_parse_version(const char *s, uint32_t *r, uint32_t *p, int *beta); /* r<major>p<minor> in s */
const char *vkb_errata_hidden_ext(const vkb_srv_table *inst, VkPhysicalDevice pd); /* an erratum's hidden device extension */
int vkb_errata_imitated(int id); /* host builds: VKBRIDGE_ERRATA_IMITATE names erratum id */
/* msaa2_as_4 (PR #35, server_errata_msaa.c): 1 when this physical device's clients are offered 2x
 * MSAA made as 4x (inst: its instance's table) - the erratum's decision; the instance's queries */
int vkb_errata_msaa2_on(const vkb_srv_table *inst, VkPhysicalDevice pd, char *why, size_t cap);
void vkb_errata_msaa_instance_install(vkb_srv_table *inst);

/* server_vidyn.c: VK_EXT_vertex_input_dynamic_state for Zink. The mode on a physical device: off
 * (the client sees the driver's, or nothing), native (the driver's) or emulated (the server's). */
enum { VKB_VIDYN_OFF = 0, VKB_VIDYN_NATIVE = 1, VKB_VIDYN_EMULATED = 2 };
int vkb_vidyn_mode(const vkb_srv_table *inst, VkPhysicalDevice pd);
int vkb_vidyn_variants(const vkb_srv_table *inst, VkPhysicalDevice pd); /* the layer makes pipeline variants there */
/* Extended dynamic state 1 and 2 for Zink where the driver has no usable ones (Mali Vulkan 1.1
 * drivers; the A1 fix's): 1 when the server offers its own, made static in the vertex input's
 * pipeline variants (server_vidyn.c). vkb_vidyn_device_create_info's result has VKB_VIDYN_EDS then. */
int vkb_eds_mode(const vkb_srv_table *inst, VkPhysicalDevice pd);
#define VKB_VIDYN_EDS 4
void vkb_vidyn_instance_install(vkb_srv_table *t);
/* vkCreateDevice: the extension and its feature off the driver's request where emulated; returns
 * the layer's mode for the device (0: no layer) */
int vkb_vidyn_device_create_info(vkb_srv_table *inst, VkPhysicalDevice pd, uint32_t emu, VkDeviceCreateInfo *ci, const char **exts,
                                 uint32_t *n);
void vkb_vidyn_device_init(vkb_srv_table *t, int mode);
void vkb_vidyn_device_destroy(vkb_srv_table *t);
/* vpreplay (GitHub #72, MK-51, server_vpreplay.c): a vertex shader's ViewportIndex with several viewports drawn once per
 * viewport where multiViewport is emulated (P2) or the erratum vp_replay is on (P1); installed over vidyn, beneath async */
void vkb_vpreplay_device_init(vkb_srv_table *t);
void vkb_vpreplay_device_destroy(vkb_srv_table *t);
/* server_recipe_layer.c: pipeline recipes, VKBRIDGE_RECIPE=1 record + replay, 2 record only, 0/unset off. init between
 * vpreplay and async; stop before the guard settles a device's compiles (joins the replay thread, writes the file);
 * destroy after the async layer's (frees). vkb_bg_compile: this thread compiles ahead for the recipe (the guard counts no
 * strike for its crashes and retries nothing, the hitch lines leave it out, the pipeline cache counts it apart);
 * vkb_bg_crashed: the guard contained a crash of such a compile. */
void vkb_recipe_device_init(vkb_srv_table *t, const void *dev_wire, size_t dev_len);
/* W2 S2 (server_warm.c): the warm replay's end. 1 when the device's replay has ended (summary: "made A, already cached B, failed C"
 * ; why: why it stopped, NULL when it ran to its end), 0 while it runs, -1 when the device has no replay (why in summary) */
int vkb_recipe_replay_result(vkb_srv_table *t, char *summary, size_t cap, const char **why);
/* server_warm.c: '<cache dir>/warm' (one game key a line) starts a warm replay of that game's recipe with no game running; any other
 * client's hello stops it */
void vkb_warm_start(const char *sock_path);
void vkb_warm_client_hello(const char *pkey);
int vkb_warm_stopping(void);
int vkb_warm_handing_over(void);                    /* the stop is the game's own cache opening */
void vkb_warm_handover(const char *key, unsigned dev_id, uint64_t dfp); /* the game's cache open waits for the warm file */
int vkb_warm_take_cut(const char *key, uint64_t fp, unsigned dev_id);   /* 1: a warm for (key, fp) stopped mid-way by hand-over, pending: this device finishes it */
void vkb_warm_cut_hold(const char *key, uint64_t fp, unsigned dev_id);  /* a partial warm taken in from a file: held pending the same way */
int vkb_warm_cut_end(const char *key, uint64_t fp, unsigned dev_id, int finished); /* the holder ends; 1: not finished, stays pending */
void vkb_warm_note_fp(const char *dir, const char *key, uint64_t fp);                     /* the warm device's recipe fp -> <dir>/<key>.warm.fp */
int vkb_warm_fp_ok(const char *dir, const char *key, uint64_t fp, uint64_t *want);       /* 1 this device may take the warm file (no fp file, or the same fp) */
unsigned vkb_recipe_key_live(const char *dir, const char *key);                            /* key's game device alive (its id) */
int vkb_warm_launch(void);                                                                  /* the warm request came from the launch tap */
int vkb_warm_running_key(const char *key);                                                 /* the warm replay of key runs */
void vkb_warm_set_only(int on);   /* --warm-only: warm the request, save, exit when nothing is left */
int vkb_warm_app_stop(void);       /* the stop is the app's SIGUSR1 */
void vkb_warm_signal_stop(void);   /* SIGUSR1 (async-signal-safe): stop the warm cleanly, then exit (warm-only) */
uint64_t vkb_recipe_dev_fp(vkb_srv_table *t);                                            /* a device's recipe fingerprint (server_recipe_layer.c) */
void vkb_recipe_device_start(vkb_srv_table *t); /* the replay thread, once every layer of the device is installed */
void vkb_recipe_perf_window(int pid, uint64_t frames, uint64_t rpasses, double secs); /* a perf window (server_perf.c): phase 2 stops when the game plays */
void vkb_recipe_device_stop(vkb_srv_table *t);
void vkb_recipe_warm_list_write(void); /* after a warm replay's device went: what its files hold, for the next warm (server_warm.c) */
const char *vkb_pcache_warm_base(vkb_srv_table *t);
uint64_t vkb_pcache_warm_files_hash(const char *base);
int vkb_pcache_warm_all_saved(void);
int vkb_pcache_warm_game_file(const char *base, char *out, size_t cap);
uint64_t vkb_pcache_took_warm(vkb_srv_table *t, char *base, size_t cap);
void vkb_recipe_device_destroy(vkb_srv_table *t);
extern __thread int vkb_bg_compile;
extern __thread int vkb_bg_crashed;
/* fp16_hide (MK-20, server_errata_fp16.c): 1 when 16-bit float arithmetic and storage are hidden
 * from the clients of this physical device (inst: its instance's table) - the erratum's decision
 * as vkCreateDevice makes it, VKBRIDGE_NO_FP16 included; why (may be NULL) gets the reason */
int vkb_errata_fp16_hidden(const vkb_srv_table *inst, VkPhysicalDevice pd, char *why, size_t cap);
/* vs_vpindex (MK-50, server_errata_vpindex.c): shaderOutputViewportIndex hidden where the vertex shader's index is ignored */
int vkb_errata_vpindex_hidden(const vkb_srv_table *inst, VkPhysicalDevice pd, char *why, size_t cap);
void vkb_errata_vpindex_instance_install(vkb_srv_table *inst);
void vkb_errata_vpindex_device_create_info(vkb_srv_table *inst, VkPhysicalDevice pd, VkDeviceCreateInfo *ci);
void vkb_errata_fp16_instance_install(vkb_srv_table *inst); /* the feature and property queries */
void vkb_errata_fp16_device_create_info(vkb_srv_table *inst, VkPhysicalDevice pd, VkDeviceCreateInfo *ci); /* strips what an app enables anyway */
/* gs_hide (issue #11, server_errata_gs.c): 1 when geometry shaders are hidden from this process on
 * this physical device - the erratum's decision for the driver (VKBRIDGE_ERRATA=+/-gs_hide
 * included) and the process one of VKBRIDGE_GS_HIDE_PROCS; why (may be NULL) gets the reason */
int vkb_errata_gs_hidden(const vkb_srv_table *inst, VkPhysicalDevice pd, char *why, size_t cap);
int vkb_errata_gs_driver(const vkb_srv_table *inst, VkPhysicalDevice pd, char *why, size_t cap); /* the driver half alone */
int vkb_errata_gs_maleoon(const vkb_srv_table *inst, VkPhysicalDevice pd, char *why, size_t cap); /* Huawei's Maleoon 910, for zink_steam instances */
int vkb_errata_gs_process(const vkb_srv_proc *p);    /* the process half alone: its name is in the list */
void vkb_errata_gs_instance_install(vkb_srv_table *inst); /* over every other query wrapper: last */
void vkb_errata_gs_device_create_info(vkb_srv_table *inst, VkPhysicalDevice pd, VkDeviceCreateInfo *ci);
/* pv_mutable_linear (PV-02, server_errata_pvmutable.c): the erratum's decision for this physical device
 * (the probe, VKBRIDGE_ERRATA=+/-pv_mutable_linear); the pattern of query it answers; the image-format
 * query's wrapper (instance); 1 when VKBRIDGE_ERRATA_IMITATE names erratum id (host builds) */
int vkb_errata_pvmutable_driver(const vkb_srv_table *inst, VkPhysicalDevice pd, char *why, size_t cap);
int vkb_errata_pvmutable_pattern(const VkPhysicalDeviceImageFormatInfo2 *info);
int vkb_errata_pvmutable_probe_refuses(const VkPhysicalDeviceImageFormatInfo2 *info);
void vkb_errata_pvmutable_instance_install(vkb_srv_table *inst);
int vkb_errata_imitating(int id);
/* pv_bgra_store (PV-07, server_errata_pvbgra.c): the top of a device's table (after vkb_mem_export_install): memory of an
 * image made R8G8B8A8 for a B8G8R8A8 client registered at export for the compositor; an image's format as the driver
 * holds it (the dma-buf-over-AHB record) */
void vkb_errata_pvbgra_export_install(vkb_srv_table *t);
VkFormat vkb_errata_pvbgra_format(vkb_srv_table *t, VkImage image, VkFormat f);
/* pv_zink_name (PV-08, server_errata_zink.c): the self-test's profile probe per physical device; the
 * probe's record (VKB_ERRATA_PROBE_*); vkCreateInstance's engine name for a client (NULL: as it is) */
void vkb_zink_profile_probe(const uint8_t uuid[VK_UUID_SIZE], uint32_t vendor, uint32_t driver_id, uint32_t api);
int vkb_zink_profile_result(void);
const char *vkb_errata_zink_engine(const char *engine, char *why, size_t cap);
int vkb_errata_zink_name_on(char *why, size_t cap); /* server_errata.c: the erratum's decision for an instance */
void vkb_errata_zink_instance_install(vkb_srv_table *inst); /* a renamed instance: the profile kept but for vertexInputDynamicState */
/* server_guard.c: set while the compile guard's flagged try (a pipeline-cache hit on the calling thread) is in the driver call:
 * layers beneath that would build a pipeline of their own on a hit answer VK_PIPELINE_COMPILE_REQUIRED instead, so the create goes
 * to a compile runner as before */
extern __thread int vkb_pcc_try;
int vkb_hang_wanted(void); /* VKBRIDGE_HANG_DETECT: vkCreateDevice also enables VK_EXT_device_fault */
void vkb_hang_device_init(vkb_srv_table *t);
void vkb_hang_arm_next(vkb_srv_table *t, const char *what); /* server_lostlog.c: a loss with a GPU fault address */
void vkb_hang_arm_hung(vkb_srv_table *t, const char *what); /* server_wait.c: a GPU wait given up with the device not lost */
void vkb_hang_fault_addr(vkb_srv_table *t, VkDeviceAddress a); /* server_lostlog.c: the driver's fault address, looked up */
void vkb_qlock_device_init(vkb_srv_table *t); /* server_qlock.c: per-queue locks, beneath every layer */
void vkb_qlock_device_destroy(vkb_srv_table *t);
/* server_pvsusp.c (errata pv_suspend, PowerVR): suspended/resumed dynamic renderings reach the driver as whole passes */
void vkb_pvsusp_device_init(vkb_srv_table *t);
int vkb_pvsusp_report(uint64_t *parts); /* report row: 1 on (parts so far), 0 off on a Mali, -1 never installed */
void vkb_pvsusp_device_destroy(vkb_srv_table *t);
/* server_noattach.c: renderings with no attachments reach the driver at the size their draws use (VKBRIDGE_NOATTACH_CLAMP=0 off) */
void vkb_mtkleak_after_create(vkb_srv_table *inst, VkPhysicalDevice pd, VkDevice dev); /* server_mtkleak.c: MediaTek leak tracker reset */
void vkb_mtkleak_device_init(vkb_srv_table *t);   /* server_mtkleak.c: host imitation of its fault (VKBRIDGE_TEST_MTKLEAK=imitate) */
void vkb_mtkleak_device_gone(VkDevice d);
unsigned long vkb_mtkleak_imitated_faults(void);
void vkb_fsrstrip_device_init(vkb_srv_table *t);   /* server_fsrstrip.c: null-view shading-rate structs (vkd3d on G925/G720) */
void vkb_fsrstrip_device_destroy(vkb_srv_table *t);
void vkb_storecensus_device_init(vkb_srv_table *t);   /* server_storecensus.c: VKBRIDGE_STORE_CENSUS=1 counts dead attachment stores, log only */
void vkb_storecensus_device_destroy(vkb_srv_table *t);
void vkb_barrierpin_device_init(vkb_srv_table *t);    /* server_barrierpin.c: the barrier store for Arm's deferred barriers */
void vkb_barrierpin_device_destroy(vkb_srv_table *t);
void vkb_layersplit_device_init(vkb_srv_table *t);    /* server_layersplit.c: barriers over 16 changed layers cut for Arm's driver */
void vkb_layersplit_device_destroy(vkb_srv_table *t);
void vkb_pooltrim_device_init(vkb_srv_table *t);      /* server_pooltrim.c: vkTrimCommandPool when a pool's recorded size falls back */
void vkb_pooltrim_cb_recorded(VkCommandBuffer cb, size_t bytes); /* a replayed vkEndCommandBuffer of that many stream bytes */
int vkb_pooltrim_on(const vkb_srv_table *t);          /* the trims on for the device (scratch descriptor pools too) */
/* server_barrierpin.c, the barrier store: the replay decodes vkCmdPipelineBarrier2 / vkCmdSetEvent2 / vkCmdWaitEvents2 of a command
 * buffer Arm's driver defers them in (begun with SIMULTANEOUS_USE) into storage that command buffer owns until its next recording,
 * its free, its pool's destroy or the device's end. mode per device: 0 off, 1 SIMULTANEOUS_USE command buffers, 2 every one. */
extern uint8_t vkb_bstore_mode[VKB_MAX_TABLES];
/* SRVCALL (server_srvcall.c): the cheaper per-command paths on this device (VKBRIDGE_SRVCALL=0: off), set at vkCreateDevice */
extern uint8_t vkb_srvcall_dev[VKB_MAX_TABLES];
void vkb_srvcall_device_init(vkb_srv_table *t);
static inline int vkb_srvcall_on(const vkb_srv_table *t)
{
    return t && t->id < VKB_MAX_TABLES && __atomic_load_n(&vkb_srvcall_dev[t->id], __ATOMIC_RELAXED);
}
extern __thread VkCommandBuffer vkb_bstore_cb; /* the replaying command buffer when it wants its own storage (its begin), else 0 */
extern __thread vkb_arena *vkb_bstore_arena;   /* its storage, once taken in this recording */
/* the replay's vkBeginCommandBuffer (its stream entry p, n bytes): sets vkb_bstore_cb when the command buffer wants the store */
void vkb_bstore_begin(vkb_srv_table *t, VkCommandBuffer cb, const void *p, size_t n);
vkb_arena *vkb_bstore_take(void); /* the replaying command buffer's storage, rewound at its first take in a recording; NULL: none */
/* n zeroed bytes owned by the replay of cb until its next recording (a layer's own barrier arrays); NULL: not wanted, use your own */
void *vkb_bstore_replay_alloc(VkCommandBuffer cb, size_t n);
uint64_t vkb_fsrstrip_stripped(uint32_t id); /* null-view shading-rate structs left out so far on device id */
void vkb_noattach_device_init(vkb_srv_table *t);
void vkb_noattach_device_destroy(vkb_srv_table *t);
/* server_cubefold.c: single-pass cube-map geometry shaders drawn as multiview, without the geometry stage (VKBRIDGE_CUBE_FOLD=0: off) */
extern int vkb_cubefold_live[VKB_MAX_TABLES]; /* a device has folded pipelines: its command streams are planned (vkb_cubefold_scan) */
int vkb_cubefold_wanted(void);
void vkb_cubefold_device_init(vkb_srv_table *t, int multiview_on); /* outermost */
void vkb_cubefold_device_destroy(vkb_srv_table *t);
/* server_layer8.c: renderings of more than 8 layers with Layer-writing draws drawn as 8-layer parts (Arm's driver drops layers 8+; VKBRIDGE_LAYER8=1) */
extern __thread int vkb_layer8_chunk;        /* the part being replayed (server_conn.c), -1: none */
extern int vkb_layer8_live[VKB_MAX_TABLES];
void vkb_layer8_device_init(vkb_srv_table *t); /* outermost */
void vkb_layer8_device_destroy(vkb_srv_table *t);
int vkb_layer8_plan(vkb_srv_table *t, VkCommandBuffer cb, const uint8_t *s, size_t len, size_t at, struct vkb_arena *arena, size_t *end);
int vkb_layer8_state_cmd(uint32_t id);
struct vkb_arena;
void vkb_cubefold_scan(vkb_srv_table *t, VkCommandBuffer cb, const uint8_t *stream, size_t len, struct vkb_arena *arena);
int vkb_noattach_report(uint64_t *clamped, uint64_t *restarts); /* report row: 1 installed/clamped, -1 never */
/* server_relaxed.c: VKBRIDGE_STRIP_RELAXED=1 drops RelaxedPrecision decorations from every module (off by default) */
void vkb_relaxed_device_init(vkb_srv_table *t);
void vkb_relaxed_device_destroy(vkb_srv_table *t);
void vkb_perf_gpu_read(int *busy, double *mhz); /* server_perf.c: sysfs GPU busy % and MHz, -1 = not readable */
/* server_pvdepth.c (errata pv_depth_nearest, PowerVR): depth comparison samplers NEAREST where depth formats lack linear filtering */
void vkb_pvdepth_device_init(vkb_srv_table *t);
void vkb_pvdepth_device_destroy(vkb_srv_table *t); /* one summary line: comparison samplers made NEAREST */
void vkb_hang_device_destroy(vkb_srv_table *t);

/* server_afbc.c: the never-UAV audit (log only, VKBRIDGE_UAV_AUDIT=0 off) and AFBC recovery (VKBRIDGE_AFBC_RECOVER, test switch) */
int vkb_afbc_recover_wanted(void);
void vkb_afbc_device_init(vkb_srv_table *t);
void vkb_afbc_device_destroy(vkb_srv_table *t);
int vkb_texcompress_wanted(void);
/* texture working-set census (server_texcensus.c): off unless VKBRIDGE_TEXCENSUS=1 */
void vkb_texcensus_device_init(vkb_srv_table *t);
/* server_texlazy.c: TEXLAZY (VKBRIDGE_TEXLAZY, off by default): sampled-only textures get their GPU memory at their first use */
void vkb_texlazy_device_init(vkb_srv_table *t);
void vkb_texlazy_device_destroy(vkb_srv_table *t);
extern int vkb_texlazy_used; /* some device has it on */
int vkb_texlazy_mem_free(vkb_srv_table *t, VkDeviceMemory mem); /* 1: stand-in memory (its real part freed); never hand it to the driver */
const vkb_dispatch *vkb_texlazy_below(vkb_srv_table *t);
#define VKB_TEXLAZY_FAKE_MEM(m) (__atomic_load_n(&vkb_texlazy_used, __ATOMIC_RELAXED) && ((uint64_t)(uintptr_t)(m) >> 48) == 0x7ea1ull)
void vkb_texcompress_device_init(vkb_srv_table *t);
int vkb_halftex_wanted(void);                   /* server_halftex.c: VKBRIDGE_HALFTEX (automatic under 9 GB) */
void vkb_halftex_device_init(vkb_srv_table *t);
void vkb_halftex_device_destroy(vkb_srv_table *t);
void vkb_texcompress_device_destroy(vkb_srv_table *t);
int vkb_texcompress_summary(char *out, size_t cap);
/* server_gpuprof.c */
int vkb_gprof_wanted(void); /* VKBRIDGE_GPU_PROF */
/* The self-arming profile (server_gpuprof.c auto; VKBRIDGE_GPU_PROF_AUTO=0 off): server_perf.c's finished windows (verdict NULL: no
 * frames), and first in a device's destroy */
void vkb_gprof_auto_window(int pid, const char *comm, const char *verdict, int busy, double fps);
void vkb_gprof_auto_device_end(vkb_srv_table *t);
void vkb_gprof_device_init(vkb_srv_table *t);
void vkb_gprof_device_destroy(vkb_srv_table *t);
/* server_hwcnt.c: Mali hardware counters (VKBRIDGE_GPU_PROF=counters): a summary every 5 s */
void vkb_hwcnt_start(void);
void vkb_hwcnt_start_light(void); /* VKBRIDGE_GPU_BUSY: front end alone, a sample a second (server_limit.c totals) */
void vkb_trace_device_destroy(vkb_srv_table *t);
/* server_pldedup.c: pipeline layouts made the same way share one driver layout (PowerVR; VKBRIDGE_PL_SHARE) */
void vkb_pldedup_device_init(vkb_srv_table *t);
void vkb_pldedup_device_destroy(vkb_srv_table *t);

/* server_nulldesc.c */
void vkb_nulldesc_device_init(vkb_srv_table *t);
/* server_descrec.c: what a template update handed the driver, for the crash line (PowerVR web helper faults) */
void vkb_viewguard_device_init(vkb_srv_table *t);
void vkb_viewguard_device_destroy(vkb_srv_table *t);
void vkb_descrec_device_init(vkb_srv_table *t);
void vkb_descrec_device_destroy(vkb_srv_table *t);
int vkb_descrec_describe(char *buf, size_t cap);
int vkb_descrec_nulls_line(uint32_t id, char *buf, size_t cap); /* the hang record's count of nulls the driver got itself */
/* server_qcopy.c: PowerVR, a replayed vkCmdCopyQueryPoolResults checked against its pool and buffer (web helper faults) */
void vkb_qcopy_device_init(vkb_srv_table *t);
int vkb_qcopy_describe(char *buf, size_t cap);
void vkb_rprec_device_init(vkb_srv_table *t);
int vkb_rprec_describe(char *buf, size_t cap);
/* server_children.c: what the driver made a query pool (kind 0) or buffer (kind 1) with, for server_qcopy.c */
int vkb_children_lookup(VkDevice dev, int kind, uint64_t h, uint64_t *val);
int vkb_children_pvr(VkDevice dev);
void vkb_nulldesc_device_destroy(vkb_srv_table *t);

/* server_ssbo.c: VKBRIDGE_SSBO_ALIGN, a lower minStorageBufferOffsetAlignment where the probe ssbo_align passed */
void vkb_ssbo_seam_install(vkb_srv_table *t);     /* the test seam VKBRIDGE_TEST_SSBO_DRIVER_ALIGN, beneath every layer */
void vkb_ssbo_instance_install(vkb_srv_table *t); /* over every layer's property queries */
void vkb_ssbo_instance_destroy(vkb_srv_table *t);
void vkb_ssbo_device_init(vkb_srv_table *t);
void vkb_ssbo_device_destroy(vkb_srv_table *t);
/* server_perf.c: a finished perf window of a presenting process (verdict NULL: no frames), for the Performance Plus offer */
void vkb_ssbo_window(int pid, const char *verdict, int busy);
extern int vkb_ssbo_learn_on;                                   /* a process runs on a learned Performance Plus */
void vkb_launch_id(int pid, char *out, size_t cap);              /* which launch of a game a process belongs to */
void vkb_ssbo_shown(int pid, uint64_t frames);                  /* frames of pid in the last second */
void vkb_ssbo_frames(int pid);                                  /* a perf window of pid with frames */
void vkb_ssbo_presentable(int pid); /* a presentable (dma-buf) image of pid: a learned start is pending from there (server_ssbo.c) */
void vkb_ssbo_fault(const int *pids, int n, const char *what);  /* a GPU fault / device lost of these processes */
int vkb_ssbo_wanted_anywhere(void);               /* the switch server-wide or in a preset file (the probe runs) */
uint32_t vkb_ssbo_test_driver_align(void);        /* the seam's value, 0: none */
uint32_t vkb_ssbo_driver_align(uint32_t real);    /* the driver's value as the bridge takes it (the seam applied) */

/* server_cbcount.c: host tests, the driver's command buffers counted beneath every layer (VKBRIDGE_TEST_CBCOUNT=1) */
void vkb_cbcount_device_init(vkb_srv_table *t);
void vkb_cbcount_device_destroy(vkb_srv_table *t);
/* server_livecount.c: the driver's live objects per kind (log only; VKBRIDGE_LIVECOUNT=0 off) */
void vkb_livecount_device_init(vkb_srv_table *t);
void vkb_livecount_device_end(vkb_srv_table *t);     /* its line, at the start of the device's teardown */
void vkb_livecount_device_destroy(vkb_srv_table *t); /* after the teardown's destroys */
void vkb_livecount_log(void);                        /* every device's counts (server_vmawatch.c's watch thread) */
int vkb_livecount_every(void);                       /* VKBRIDGE_LIVECOUNT_EVERY seconds (host tests), 0: none */

/* server_cbpool.c: driver command buffers lent from a list per device (VKBRIDGE_CBPOOL=1) */
void vkb_cbpool_device_init(vkb_srv_table *t);
void vkb_cbpool_device_destroy(vkb_srv_table *t);

/* server_bvmap.c */
void vkb_bvmap_device_init(vkb_srv_table *t);
void vkb_bvmap_device_destroy(vkb_srv_table *t);
/* Template data: the buffers (and views) in it, named by the client, become the driver's (the template's entries were kept at its creation) */
void vkb_bvmap_fix_template(struct vkb_srv_call *c, VkDescriptorUpdateTemplate tmpl, void *data);

/* server_bufmap.c: buffers named by the client (VKB_BUFMAP_TAG; the generated handlers translate, vkb_server_gen.h) */
void vkb_bufmap_device_init(vkb_srv_table *t);
void vkb_bufmap_device_destroy(vkb_srv_table *t);
VkBuffer vkb_bufmap_fix_value(struct vkb_srv_call *c, VkBuffer b);
VkBuffer vkb_bufmap_fix_table(vkb_srv_table *t, VkBuffer b);

/* server_dsmap.c */
void vkb_dsmap_device_init(vkb_srv_table *t);
void vkb_descgrow_device_init(vkb_srv_table *t);    /* server_descgrow.c: over the null descriptors, beneath the set names */
void vkb_descgrow_device_destroy(vkb_srv_table *t);
void vkb_dsmap_device_destroy(vkb_srv_table *t);

/* server_pcache.c */
/* Steam's shader pre-caching processes key their cache "<game key>.run" / "<game key>.dl" (client/conn.c pcache_key):
 * the length of the game key before that suffix, or 0 for any other key (a game's own, whatever '.' it holds) */
static inline size_t vkb_pkey_warm_len(const char *key)
{
    size_t n = strlen(key);
    if (n > 4 && !strcmp(key + n - 4, ".run")) return n - 4;
    if (n > 3 && !strcmp(key + n - 3, ".dl")) return n - 3;
    if (n > 5 && !strcmp(key + n - 5, ".warm")) return n - 5; /* W2 S2: the server's own warm replay with no game (server_warm.c) */
    return 0;
}
/* the server's own warm replay's key ("<game key>.warm", server_warm.c): the game key's length, else 0 */
static inline size_t vkb_pkey_warm_game_len(const char *key)
{
    size_t n = strlen(key);
    return n > 5 && !strcmp(key + n - 5, ".warm") ? n - 5 : 0;
}
void vkb_pcache_set_dir(const char *dir);
const char *vkb_pcache_dir(void);

/* server_live.c: whitelisted switches re-read from <cache dir>/live while the server runs (one launch, ABAB arms).
 * vkb_live_get: the file's value while the key is in it, else dflt (an atomic load). */
enum { VKB_LIVE_PVSUSP_BARRIER, VKB_LIVE_PVSUSP_STORE_NONE, VKB_LIVE_DISPATCH_BARRIER, VKB_LIVE_WIDEN_CC, VKB_LIVE_NOATTACH_SECONDARY, VKB_LIVE_COUNT };
int vkb_live_get(int key, int dflt);
/* string keys: the file's text while the key is in it (kept for the server's life: the pointer stays valid), else NULL */
enum { VKB_LIVES_DISPATCH_BARRIER_HASHES, VKB_LIVES_COUNT };
const char *vkb_live_str(int key);
uint64_t vkb_live_flips(void);
void vkb_live_start(void);
/* Writers into the cache directory (server_pcache.c): it may be removed under a running server */
int vkb_mkdirs(const char *path);                   /* mkdir -p; 0 or -1 with errno */
int vkb_cache_dir_ensure(void);                     /* made again if removed (said once); 1: there */
int vkb_cache_subdir(const char *sub);              /* <cache dir>/<sub> made if missing; 0 or -1 */
int vkb_cache_write_failed(const char *what, int e); /* ENOSPC said once; 1: caller reports e */
void vkb_cache_write_ok(void);                      /* a write went through (space again) */
void vkb_srv_env_reload(void);             /* <cache dir>/env overrides, read at each vkCreateDevice */
void vkb_srv_env_refresh(void);            /* the same when the file changed since (vkbQueryServer) */
/* A switch, first found wins: on a client's connection thread that game's preset file, then
 * <cache dir>/env, the server's environment, then that game's built-in preset (server_presets.c) */
const char *vkb_srv_env(const char *name);
enum { VKB_ENV_SRC_NONE, VKB_ENV_SRC_CACHE_ENV, VKB_ENV_SRC_ENV, VKB_ENV_SRC_PRESET_FILE, VKB_ENV_SRC_PRESET_BUILTIN };
const char *vkb_srv_env_src(const char *name, int *src);   /* the same, and where it came from (VKB_ENV_SRC_*) */
const char *vkb_srv_env_global(const char *name);          /* without the preset: server-wide state */
const char *vkb_srv_env_override(const char *name);        /* <cache dir>/env's value alone, or NULL */
const char *vkb_env_src_name(int src);                     /* "<cache dir>/env", "the environment", ... */
void vkb_pcache_device_init(vkb_srv_table *t);
void vkb_pcache_device_destroy(vkb_srv_table *t);
void vkb_pcache_wedged(vkb_srv_table *t, const char *call); /* the compile watchdog: a timeout after a contained crash on t */
int vkb_pcache_aside(const vkb_srv_table *t);                /* 1: t's cache wedged the driver and was set aside */
VkPipelineCache vkb_pcache_conv_open(vkb_srv_table *t, uint64_t srchash, size_t *loaded); /* the driver's shared BC converter cache (NULL: none) */
const char *vkb_pcache_conv_file(vkb_srv_table *t);
VkResult vkb_pcache_create_compute_conv(vkb_srv_table *t, const VkComputePipelineCreateInfo *ci, VkPipeline *out);
void vkb_pcache_conv_close(vkb_srv_table *t);
uint64_t vkb_pcache_conv_late(vkb_srv_table *t); /* converter compiles cut at the limit that have ended in the driver since the device's start */
uint64_t vkb_pcache_app_quiet_ms(void); /* ms since no app pipeline create is in the driver (0: one is); a large number: none seen */
void vkb_pcache_late_end(vkb_srv_table *t, VkPipelineCache cache); /* a cut compile ended in the driver: its entry in cache is saved next */
/* Pipelines made through the persistent caches so far, and the caches' size in the driver at their
 * last save (every device; 0 and 0 without them). */
void vkb_pcache_stats(uint64_t *pipelines, uint64_t *bytes);
void vkb_pcache_bound(uint64_t pipeline);       /* a pipeline the command stream binds (RAMSPLIT-RE8 count) */
uint64_t vkb_pcache_bound_count(int *full);   /* different pipelines bound so far; *full: the count stopped */
/* RAMCENSUS (server_ramcensus.c, VKBRIDGE_RAM_CENSUS=1, log only) on the lazy pipelines count's table: census_kind marks the app's
 * new pipelines graphics or compute (putting ones the table did not get; returns how many it could not hold), census_gone marks a
 * destroy and returns the flags it had (-1: not in the table), census_pipes counts the live ones by [graphics, compute, not marked]
 * [never bound, bound] (0: no table on t) */
#define VKB_PCC_BOUND 4u
#define VKB_PCC_GRAPHICS 8u
#define VKB_PCC_COMPUTE 16u
uint32_t vkb_pcache_census_kind(vkb_srv_table *t, const VkPipeline *h, uint32_t n, int compute);
int vkb_pcache_census_gone(vkb_srv_table *t, VkPipeline h);
int vkb_pcache_census_pipes(vkb_srv_table *t, uint64_t live[3][2]);
/* server_ramcensus.c: ramcensus: lines (M1 transient candidates, M2 never-bound pipelines, M3 host-visible memory); off by default */
void vkb_ramcensus_device_init(vkb_srv_table *t);    /* outermost, last */
void vkb_ramcensus_device_destroy(vkb_srv_table *t); /* first in the teardown */
void vkb_ramcensus_tick(long now_s);                 /* the mem: thread, every 5 s with its lines on */
/* LAZYPIPE (server_lazypipe.c over server_pcache.c): verdict -1 not for deferral (no cache, unkeyed, parked, a pre-caching or
 * frozen cache), 0 new, 1 found in a cache of t (*key: its key, 0 unkeyed); take: the create deferred with that stand-in, counted as
 * found now (pcache's counts as without deferral), 0 when no longer found; unhold: one stand-in made or gone (no park while any);
 * making: set around a stand-in's make (counted at its create, not again) */
int vkb_pcache_lazy_verdict(vkb_srv_table *t, int compute, const void *ci, uint64_t *key);
int vkb_pcache_lazy_take(vkb_srv_table *t, uint64_t key, uint64_t standin);
int vkb_pcache_lazy_take_new(vkb_srv_table *t, uint64_t key, uint64_t standin); /* VKBRIDGE_LAZY_NEW: a key no cache lists */
void vkb_pcache_lazy_unhold(vkb_srv_table *t);
extern __thread int vkb_pcache_lazy_making;
extern __thread unsigned vkb_guard_fallbacks; /* server_guard.c: fallbacks tried on this thread (a create answered by one is not the driver's own) */
/* server_lazypipe.c (VKBRIDGE_LAZY_PIPES=1): stand-ins for found, never-bound pipelines, made at their first bind */
void vkb_lazypipe_device_init(vkb_srv_table *t, const VkDeviceCreateInfo *ci);
int vkb_pcache_evict_hold(vkb_srv_table *t, uint64_t key); /* PIPEEVICT: 1 = key in a cache of the device, not parked, a lazy hold taken */
void vkb_lazypipe_device_destroy(vkb_srv_table *t);
void vkb_lazypipe_scan(vkb_srv_table *t, const uint8_t *stream, size_t len); /* a command stream about to be replayed */
/* DRAWSIG (server_drawsig.c): per command buffer counts + shape signatures, a line per submit */
typedef struct vkb_ds_acc {
    uint8_t on;
    uint8_t t2, susp;                 /* tier 2 on for this recording; the open rendering was begun SUSPENDING */
    uint32_t d, i_calls, ic_calls, rp, cs, ci, q, cq, ec, cr, binds, left;
    uint64_t i_sum, ic_max, sa, sa0, sb, rec;
} vkb_ds_acc;
void vkb_drawsig_device_init(vkb_srv_table *t);
void vkb_drawsig_device_destroy(vkb_srv_table *t); /* tier 2's ring goes, after the device's work is done */
int vkb_drawsig_on(const vkb_srv_table *t);
void vkb_dispbar_device_destroy(vkb_srv_table *t); /* ARM B (server_conn.c): the count line at the device end */
/* ARM B mode 3 + 'dispatch hashes' (server_dishash.c): compute pipelines' module hashes, dispatch/barrier counts per hash */
typedef struct vkb_dish_slot vkb_dish_slot;
typedef struct vkb_dish_set vkb_dish_set;
int vkb_dish_device_init(vkb_srv_table *t);       /* installs the module/pipeline records; 1: on for t */
void vkb_dish_device_destroy(vkb_srv_table *t);   /* the 'in all' summary and the listed hashes' count lines */
vkb_dish_slot *vkb_dish_slot_for(vkb_srv_table *t, uint64_t pipeline); /* the counters of the bound compute pipeline's hash */
uint64_t vkb_dish_slot_hash(const vkb_dish_slot *s);
void vkb_dish_count(vkb_dish_slot *s, int barrier);
const vkb_dish_set *vkb_dish_set_now(const char *env_list); /* the HASHES list in force (the live file's, else env_list) */
int vkb_dish_set_has(const vkb_dish_set *set, uint64_t hash);
uint64_t vkb_dish_slot_key(const vkb_dish_slot *s);                          /* its shape key (k-, spirv_shapekey.h) */
int vkb_dish_set_has_slot(const vkb_dish_set *set, const vkb_dish_slot *s);  /* an h- entry naming its code or a k- entry its shape */
/* RE Village flicker chain probe + descriptor tracking (server_chainprobe.c): off unless VKBRIDGE_CHAIN_PROBE, VKBRIDGE_DESC_TRACK or
 * VKBRIDGE_DISPATCH_BARRIER=7 at the device's start; then the bindless descriptors behind each dispatch's push-constant words */
void vkb_cprobe_device_init(vkb_srv_table *t);   /* beneath the set names (before vkb_dsmap_device_init): the driver's handles */
void vkb_cprobe_device_destroy(vkb_srv_table *t);
int vkb_cprobe_on(const vkb_srv_table *t);       /* tracking installed for t */
/* fcap (server_fcap.c, DIAG, off unless VKBRIDGE_FCAP=1): one or two frames recorded whole on <cache dir>/capture-now */
typedef struct vkb_cprobe_hit {
    uint32_t word, elem, set_idx, binding, type, absent, acc, kind; /* kind 1 image view, 2 buffer, 3 view not seen */
    uint64_t obj, obj2, a0, a1;
    uint32_t l0, l1, fmt;
} vkb_cprobe_hit;
uint32_t vkb_cprobe_lookup(const uint64_t *mods, uint32_t nmods, const uint64_t *sets, const uint32_t *words, const uint8_t *widx, uint32_t nw,
                           uint32_t span, vkb_cprobe_hit *out, uint32_t max);
int vkb_fcap_wanted(const vkb_srv_table *t);
extern int vkb_fcap_any; /* a device has the capture on: the replay's per-command check */
void vkb_fcap_device_init(vkb_srv_table *t);       /* beneath the set names, next to the chain probe */
void vkb_fcap_device_init_outer(vkb_srv_table *t); /* outermost: modules and pipelines as the client made them */
void vkb_fcap_device_destroy(vkb_srv_table *t);
void vkb_fcap_cb_begin(vkb_srv_table *t, VkCommandBuffer cb);
void vkb_fcap_cmd(uint32_t id, uint32_t idx);
void vkb_fcap_cb_end(vkb_srv_table *t, VkCommandBuffer cb, int in_pass, uint32_t ncmds);
void vkb_fcap_submit(vkb_srv_table *t, VkQueue q, uint32_t n, const VkCommandBuffer *cbs);
void vkb_fcap_tick(vkb_srv_table *t, int submit); /* a frame tick: 0 an acquire, 1 a submit */
void vkb_cprobe_module(uint64_t h, uint64_t k, const uint32_t *code, size_t size); /* the listed modules saved once (capped file) */
void vkb_cprobe_replay_begin(void);              /* a recording's replay starts on this thread */
/* the coming dispatch (module h-) vs the accesses since the last barrier (this chain's; keep: also earlier pipelines'); 1 hazard, 0 none,
 * -1 unknown; raw_only: read-after-write / write-after-read only (write-after-write alone is none) */
int vkb_cprobe_pre(int same_chain, uint64_t h, int keep, int raw_only);
void vkb_cprobe_barrier(void);                   /* a barrier was recorded (the app's or ours): the accesses before it are ordered */
void vkb_cprobe_post(vkb_srv_table *t, uint64_t h, uint64_t k, uint64_t pipeline, unsigned clen, uint32_t cmd); /* after the dispatch */
void vkb_cprobe_chain_end(const char *why, unsigned clen);
int vkb_learn_want(vkb_srv_table *t, uint64_t h, int hz); /* mode 15 at a repeat: 1 = the barrier (learning: hz != 0; learned: the set) */
void vkb_dish_tick(vkb_srv_table *t);              /* the periodic summary, when due */
void vkb_drawsig_begin(const vkb_srv_table *t, vkb_ds_acc *a);
void vkb_drawsig_cmd(vkb_srv_table *t, VkCommandBuffer cb, vkb_ds_acc *a, uint32_t id, const uint8_t *p, uint32_t n, uint64_t gfx, uint64_t comp,
                     vkb_arena *arena);
void vkb_drawsig_recorded(const vkb_srv_table *t, VkCommandBuffer cb, const vkb_ds_acc *a);
void vkb_drawsig_submit(vkb_srv_table *t, VkQueue q, uint32_t n, const VkCommandBuffer *cbs);

/* a pipeline the server builds for itself, through the device's cache (VK_NULL_HANDLE without one) */
VkResult vkb_pcache_create_compute(vkb_srv_table *t, const VkComputePipelineCreateInfo *ci, VkPipeline *out);
/* the device's persistent cache: its program's file handed the driver nothing at its start (a program new to this driver), or none */
int vkb_pcache_started_empty(vkb_srv_table *t);
uint64_t vkb_pcache_listed(vkb_srv_table *t);   /* LAZYAUTO: pipelines the cache file named at the device's start (complete or partial list) */
void vkb_pcache_lazy_defer_on(vkb_srv_table *t); /* LAZYAUTO turned the lazy layer on: a partial list's keys kept for its verdicts */
const char *vkb_pcache_warmable(vkb_srv_table *t); /* NULL when a recipe replay can warm the device's cache, else why not */
int vkb_pcache_warm_game(vkb_srv_table *t);        /* the device is the server's own warm replay (key <game>.warm, W2 S2) */
int vkb_pcache_known(vkb_srv_table *t, const VkGraphicsPipelineCreateInfo *ci); /* 1 held by a cache of the device, 0 not, -1 unknown */
int vkb_pcache_known_comp(vkb_srv_table *t, const VkComputePipelineCreateInfo *ci); /* the same for a compute pipeline */
/* the program's cache file (things kept beside it), NULL: none, or one never written */
const char *vkb_pcache_file(vkb_srv_table *t);
/* a cache for the server's own compiles on a device without a table (the startup probe's) */
VkPipelineCache vkb_pcache_own_open(const vkb_dispatch *r, const VkPhysicalDeviceProperties *gpu, VkDevice d, const char *name, char *path,
                                    size_t cap);
void vkb_pcache_own_close(const vkb_dispatch *r, VkDevice d, VkPipelineCache c, const char *path);

/* server_hitch.c: per-hitch attribution (VKBRIDGE_HITCH_MS). Notes are dropped unless the process
 * has it on (one pointer test); times are CLOCK_MONOTONIC ns. */
enum { VKB_HITCH_COMPILE, VKB_HITCH_BC, VKB_HITCH_ALLOC, VKB_HITCH_PCACHE, VKB_HITCH_CLASSES };
uint64_t vkb_hitch_now(void);
uint32_t vkb_hitch_ms_setting(void); /* VKBRIDGE_HITCH_MS for this thread's client (presets, <cache dir>/env); 0: off */
void vkb_hitch_enable(vkb_srv_proc *p, uint32_t ms);
static inline int vkb_hitch_on(const vkb_srv_proc *p) { return p && __atomic_load_n(&p->hitch, __ATOMIC_RELAXED) != NULL; }
void vkb_hitch_note(vkb_srv_proc *p, int cls, uint64_t t0, uint64_t t1, uint32_t n, uint64_t bytes);
/* a BC conversion recorded: its texels and the most GPU time it can take on this GPU (server_emu_bcn.c) */
/* inflight_ns: added to the conversions in flight on the GPU (bc_inflight_est_ms), taken off by vkb_hitch_bc_done when the
 * command buffer's work is over; vkb_hitch_bc_calib: a command buffer's estimate against its measured GPU time (F0) */
void vkb_hitch_note_bc(vkb_srv_proc *p, uint64_t t0, uint64_t t1, uint64_t texels, uint64_t gpu_est_ns, uint64_t inflight_ns);
void vkb_hitch_bc_done(vkb_srv_proc *p, uint64_t inflight_ns);
void vkb_hitch_bc_calib(uint64_t est_ns, uint64_t gpu_ns);
void vkb_hitch_compile(vkb_srv_proc *p, const char *what, uint32_t n, uint64_t t0, uint64_t t1, int result);
void vkb_hitch_proc_gone(vkb_srv_proc *p); /* the summary line, and the ring freed */
int vkb_test_hitch_delay_ms(void);         /* server_emu_bcn.c: VKBRIDGE_TEST_HITCH_DELAY_MS (host tests) */

/* server_perf.c: always-on performance diagnostics: per 10-s window "perf:" and
 * "perf-threads:" lines, and the report's Performance section. VKBRIDGE_PERF_DIAG=0: off. */
#define VKB_PERF_CAUSES 6 /* server_hitch.c's hitch causes: compile, bc, alloc, pcache, wait, other */
typedef struct vkb_perf_win {
    uint64_t t0, t1, susp_ns, frames, over, repeats, worst_ns; /* one of the client's per-second windows */
    uint64_t causes[VKB_PERF_CAUSES];                           /* its hitches by cause */
    double app_ms, present_ms, present_rt_ms, compile_ms, bc_ms, alloc_ms;
    uint32_t ft_p50_us, ft_p90_us;
} vkb_perf_win;
int vkb_perf_on(void);
void vkb_perf_window(vkb_srv_proc *p, const vkb_perf_win *w); /* server_hitch.c, at each window message */
void vkb_perf_proc_gone(vkb_srv_proc *p);
void vkb_perf_session(void);                 /* a new session: the run's sums of processes still alive start again */
void vkb_perf_report(FILE *f, int json);     /* the report's section (under the report's lock) */
int vkb_report_thermal(void);                /* server_report.c: Android's thermal status from vkbridge-clocks.log, -1 unknown */

/* server_latency.c: the latency log (VKBRIDGE_LATLOG); the lines come from the client's vkbLatency */
uint32_t vkb_present_wait_setting(void); /* VKBRIDGE_PRESENT_WAIT the same way: 0 unset, VKB_PRESENT_WAIT_ON/OFF */
uint32_t vkb_frame_queue_setting(void); /* VKBRIDGE_FRAME_QUEUE for this thread's client, the same way: 0 off, 1-8 */
uint32_t vkb_lat_setting(void); /* for this thread's client (presets, <cache dir>/env, the environment): 1 on */

/* server_conn.c */
void vkb_srv_serve(int listen_fd);
void vkb_srv_stats_reload(void); /* VKBRIDGE_STATS read again (after vkb_srv_env_reload) */
vkb_srv_table *vkb_table_get(uint32_t id);
uint32_t vkb_table_register(vkb_srv_table *t);
void vkb_table_unregister(vkb_srv_table *t);
void vkb_srv_reply_status(vkb_srv_call *c, uint32_t status);
/* The table of the call being executed on this thread (emulation wrappers use it). */
vkb_srv_table *vkb_srv_current_table(void);
void vkb_cbfail_device_init(vkb_srv_table *t); /* server_conn.c */
void vkb_cbfail_device_destroy(vkb_srv_table *t);
void vkb_syncfd_device_init(vkb_srv_table *t);   /* server_syncfd.c: sync-fd exports with a deadline */
int vkb_syncfd_device_destroy(vkb_srv_table *t); /* 1: an export is still in the driver, leave the device alive */
int vkb_syncfd_order_ms(uint32_t table, uint32_t cmd); /* the order wait's deadline for that request, 0: none */
uint32_t vkb_syncfd_client_knobs(uint32_t driver_id);  /* VKB_KNOB_SYNCFD_SIDE_SHIFT bits for vkbQueryServer's reply */
/* server_conn.c: the current request's order wait ran out (vkb_syncfd_order_ms); finish: wait the
 * rest of it now; done: go on without it */
int vkb_srv_order_skipped(void);
void vkb_srv_order_finish(void);
void vkb_srv_order_done(void);
/* server_conn.c, VKBRIDGE_FAST_CREATE (VKB_F_FAST_CREATE): a create the client let run ahead of its process's queued work. pre:
 * the handler's first act before the driver's create (image or buffer create info, the other NULL): at once where nothing
 * queued can change what it makes, else the order wait as without the bit. reply: the tail of vkCreateImage's reply (the
 * image's requirements). set: what the process was told at its first vkbQueryServer (1 off, 2 on). */
/* (pre and reply: common/vkb_server_iface.h, for the generated handlers) */
void vkb_srv_fast_create_set(vkb_srv_proc *p, int on);
/* server_emu_bcn.c: 1 when the switches ask for a BC rule that weighs bytes alive (the game's preset, <cache dir>/env, the
 * environment): VKB_KNOB_FAST_CREATE_BC_SHIFT OFF */
int vkb_emu_bcn_rules_wanted(void);
/* A request that waits on the CPU for a later request of its program (an emulated timeline's wait-before-signal,
 * server_timeline.c): 1 before the wait, 0 after. order_wait does not take it for one still running. */
void vkb_srv_parked(int on);
uint32_t vkb_srv_running_cmd(void); /* server_conn.c: the running request's command id + 1 (0: none) */
int vkb_srv_proc_running(const vkb_srv_proc *p, char *buf, size_t cap); /* server_conn.c: p's running requests + ages */
/* server_vacheck.c (VKBRIDGE_RE8VA probe B): installed at the very bottom of a device's dispatch, before t->dt is copied;
 * destroyed after the driver's vkDestroyDevice */
void vkb_vacheck_device_init(vkb_srv_table *t);
/* server_rwho.c (VKBRIDGE_RWHO=1, a diagnostic, off by default): at the very bottom of a device's dispatch, before t->dt is copied */
void vkb_rwho_device_init(vkb_srv_table *t);
void vkb_rwho_buffer_named(uint64_t real, uint64_t name); /* server_bufmap.c: the client's name for a driver buffer, for the lines */
void vkb_rwho_device_destroy(const vkb_srv_table *t); /* after the driver's vkDestroyDevice: its slot freed */
void vkb_vacheck_device_destroy(vkb_srv_table *t);
/* server_unboundmem.c (VKBRIDGE_UNBOUNDMEM=bind|free|both, off by default): installed at the very bottom of a device's dispatch,
 * before t->dt is copied; destroyed after the driver's vkDestroyDevice */
void vkb_unboundmem_device_init(vkb_srv_table *t);
/* server_fastview.c: images whose memory bind has run (VKBRIDGE_FAST_VIEWS: a view runs ahead of the queue only for those) */
void vkb_fastview_device_init(vkb_srv_table *t);
int vkb_fastview_bound(VkDevice d, VkImage image);
void vkb_fastview_count(int ahead);
void vkb_unboundmem_device_destroy(vkb_srv_table *t);
void vkb_sparse_instance_install(vkb_srv_table *t); /* server_emu_sparse.c */
void vkb_sparse_device_init(vkb_srv_table *t);
void vkb_sparse_device_destroy(vkb_srv_table *t);
/* server_memreport.c: the driver's own GPU memory by kind (VK_EXT_device_memory_report), VKBRIDGE_MEMREPORT=1 (off by default) */
int vkb_memreport_wanted(void);
uint32_t vkb_memreport_chain(int driver_has, VkPhysicalDeviceDeviceMemoryReportFeaturesEXT *feat, VkDeviceDeviceMemoryReportCreateInfoEXT *cb,
                             const void **pnext);
void vkb_memreport_device_made(uint32_t key);
void vkb_memreport_device_gone(uint32_t key);
int vkb_memreport_line(char *out, size_t size, int64_t *internal);
void vkb_syncfb_device_init(vkb_srv_table *t); /* server_syncfb.c */
void vkb_syncfb_device_destroy(vkb_srv_table *t);
void vkb_srv_set_current_table(vkb_srv_table *t);
int vkb_proc_cleanup(vkb_srv_proc *p); /* the tables of p left registered (they still point at p) */
int vkb_memwho_match(const vkb_srv_proc *p); /* server_memory.c: VKBRIDGE_MEMWHO diagnostic */
/* server_trail.c */
int vkb_trail_enabled(void);
void vkb_trail_note(vkb_trail *t, uint64_t ns, uint32_t cmd, uint32_t status, const void *reply, size_t reply_len);
void vkb_trail_merge(vkb_trail *into, const vkb_trail *from);
void vkb_trail_format(const vkb_trail *t, uint64_t now, char *buf, size_t cap);
void vkb_trail_report(const vkb_srv_proc *p, uint32_t device_id);
const char *vkb_result_name(int32_t r);
vkb_srv_proc *vkb_srv_current_proc(void); /* the client process this connection thread serves, or NULL */
void vkb_srv_set_current_proc(vkb_srv_proc *p); /* a compile runner serving that thread's call (server_guard.c) */

/* server_presets.c: per-game presets, by Steam app id (<cache dir>/presets/<appid>.env and
 * presets_builtin.inc) */
void vkb_preset_load(vkb_srv_proc *p);   /* at the process's hello: its app id is known */
void vkb_preset_free(vkb_srv_proc *p);
/* this process's preset value of name, or NULL; *src VKB_ENV_SRC_PRESET_FILE or _BUILTIN */
const char *vkb_preset_get(const vkb_srv_proc *p, const char *name, int *src);
const char *vkb_preset_text(const vkb_srv_proc *p, char *out, size_t cap);
int vkb_preset_appid(const vkb_srv_proc *p, char *out, size_t cap); /* the process's Steam app id as presets take it (1), or 0 */ /* "K=V ... (from file)", or "" */
/* "preset for steam<appid>: a built-in preset exists but was not tested on <gpu>; ...", or "" */
const char *vkb_preset_note(const vkb_srv_proc *p, char *out, size_t cap);
uint32_t vkb_preset_client_knobs(void);  /* vkb_server_pd_info.client_knobs for this thread's client */
uint32_t vkb_preset_perf_src(void);      /* vkb_server_pd_info.perf_src, the same way */
void vkb_preset_client_values(vkb_server_pd_info *info, vkb_srv_proc *proc); /* its .heap_max_mb, .spoof_gpu and .present_timeout_s, the same way */
void vkb_srv_running_seq_refresh(void); /* server_conn.c: VKBRIDGE_RUNNING_SEQ, at start + each env read */
void vkb_lbcache_apply(void);  /* server_memory.c: VKBRIDGE_LARGEBLOCK_CACHE (scudo secondary cache bound), at start + each env read */
uint64_t vkb_memtotal_mb(void); /* RAM in MB (MemTotal; VKBRIDGE_FAKE_MEMTOTAL_MB for tests), 0: unknown */
/* server_compile_gate.c: at most VKBRIDGE_COMPILE_THREADS pipeline compiles in the driver at once (1 while
 * memory is low). enter waits for a slot and returns whether it took one; leave gives back what enter took. */
int vkb_compile_gate_enter(VkPipelineCreateFlags flags);
void vkb_compile_gate_leave(int took);
int vkb_compile_gate_drop(void);   /* the calling thread's slot given back before its create ends (interrupted: fallbacks, stand-in) */
int vkb_compile_gate_inside(void); /* slots held now */
void vkb_compile_gate_pass(int on);     /*  LAZYGATE: 1 = this thread's next creates pass the gate, 0 = end */
uint64_t vkb_compile_gate_passed(void);
extern unsigned vkb_pcache_save_seq;    /* : odd while a background pipeline cache save runs */
int vkb_compile_gate_enter_bg(VkPipelineCreateFlags flags); /* a background create (DXVK state cache thread): waits for spare capacity, game first */
void vkb_compile_gate_bg_stats(uint64_t *entries, uint64_t *waits, double *wait_s);
int vkb_compile_gate_try_bg(void); /* background compiles: 1 a slot taken, 0 the gate is off (both: vkb_compile_gate_leave(r) after),
                                    * -1 not now (fewer than 2 slots free, or memory low): nothing taken */
int vkb_compile_gate_default(int cores);
void vkb_compile_gate_stats(int *limit, int *peak, uint64_t *waits, uint64_t *tight_waits, double *wait_s, double *wait_max_s);
uint64_t vkb_memavail_kb(void); /* MemAvailable in KB (VKBRIDGE_FAKE_MEMAVAIL_MB for tests), 0: unknown */
uint64_t vkb_swaptotal_mb(void); /* SwapTotal in MB (VKBRIDGE_FAKE_SWAPTOTAL_MB for tests), 0: none or unknown */
uint64_t vkb_swapfree_mb(void); /* SwapFree in MB (VKBRIDGE_FAKE_SWAPFREE_MB for tests) */
uint32_t vkb_heap_default_cap_mb(int mode, uint64_t ram_mb); /* the safe-mode heap cap for 8 and 12 GB devices, 0: none */

/* server_instance.c */
void vkb_selftest_all(void);
extern int vkb_selftest_too_old;
const vkb_pd_knowledge *vkb_pd_lookup(const vkb_dispatch *dt, VkPhysicalDevice pd);
extern vkb_pd_knowledge vkb_pds[VKB_MAX_PDS];
int vkb_pds_select_mode(void); /* the mode read again, its emulation masks in force; returns it */
extern int vkb_npds;

/* server_memory.c */
extern PFN_vkGetDeviceProcAddr vkb_mem_gdpa;
int vkb_mem_dmaheap_available(void);
int vkb_mem_export_backing(void); /* the dma-buf export emulation's pages: 1 dma-heap, 2 AHardwareBuffer (its check passed), 0 none */
const char *vkb_mem_export_backing_name(void);
const char *vkb_mem_ahb_export_result(void); /* the start's check of the AHardwareBuffer pages; "" where not checked */
void vkb_mem_export_install(vkb_srv_table *t);
void vkb_mem_instance_install(vkb_srv_table *t); /* VKBRIDGE_FAKE_MISSING=lazymem: Mali's memory types (host tests) */
void vkb_mem_mutable_instance_install(vkb_srv_table *t); /* PR #31: a refused mutable LINEAR-modifier dma-buf query asked without the flag */
void vkb_mem_device_install(vkb_srv_table *t);   /* VKBRIDGE_FAKE_MISSING=dmabuftypes: Mali's dma-buf fd properties (host tests) */
/* VKBRIDGE_FAKE_MISSING=xringmem or g720mem: another Mali's memory table beneath the whole server (host tests) */
PFN_vkGetInstanceProcAddr vkb_mem_imitate_gipa(PFN_vkGetInstanceProcAddr gipa);
void vkb_mem_log_types(vkb_srv_table *t, uint32_t id);
void vkb_mem_selftest(vkb_pd_knowledge *k, VkInstance inst, const vkb_dispatch *idt, VkPhysicalDevice pd);
/* Cached readback as the client is told: the self-test's types gated by VKBRIDGE_CACHED_READBACK
 * and the mode (VKB_MODE_*); clears cached_types/cached_flags when off. */
void vkb_mem_cached_gate(vkb_server_pd_info *info, int mode);
const char *const *vkb_mem_required_extensions(uint32_t strategy, uint32_t *count);
void vkb_mem_track(vkb_srv_table *dev, vkb_srv_mem *m);
vkb_srv_mem *vkb_mem_find(vkb_srv_table *dev, VkDeviceMemory mem, int remove);
void *vkb_mem_cpu_view(vkb_srv_table *t, VkDeviceMemory mem, VkDeviceSize *size, uint32_t *type, int *driver_map); /* server_memory.c */
uint32_t vkb_mem_type_of(vkb_srv_table *t, VkDeviceMemory mem);
void vkb_mem_release(vkb_srv_table *dev, vkb_srv_mem *m);
void vkb_mem_free_all(vkb_srv_table *dev);
int vkb_left_devices(void); /* stopped devices left registered in this server; their memory is given back (server_conn.c) */
/* Accounting, one line every ~5 s while it changes (VKBRIDGE_MEM_STATS=0: off). */
uint8_t vkb_memstat_dedicated(const VkMemoryAllocateInfo *ai);
/* KB of the apps' allocations whose pages the server's statm "shared" counts (native GPU memory that Mali's kbase books to
 * RssFile, host pointers' mapped pages): the heapkind probes take it off what "shared" grew by during a request. */
int64_t vkb_memstat_native_kb(void);
void vkb_memstat_image(VkFormat bc, int64_t bytes, int64_t bc_src_bytes, int64_t bc_decoded_bytes); /* bc 0: not BC */
/* A non-BC image's shape for the memory line's per-format table (bytes < 0: destroyed). */
#define VKB_IMG_SHAPE_TARGET 1 /* colour/depth attachment or storage */
#define VKB_IMG_SHAPE_MIPS 2   /* not a target, a mip chain */
#define VKB_IMG_SHAPE_OVER 4   /* and 2D with a side over 1024 */
void vkb_memstat_image_shape(VkFormat format, int shape, int64_t bytes);
void vkb_memstat_buffer(int64_t bytes);
/* memowner (server_memory.c): per client process, images by kind and buffers by usage class, said while memory is low */
enum { VKB_OW_IMG_BC, VKB_OW_IMG_TARGET, VKB_OW_IMG_OTHER, VKB_OW_IMG_N };
uint8_t vkb_memstat_buf_class(VkBufferUsageFlags usage);
void vkb_memstat_owner_image(int pid, uint8_t kind, int64_t bytes);
void vkb_memstat_owner_buffer(int pid, uint8_t ucls, int64_t bytes);
void vkb_memstat_owner_bcsrc(int pid, int64_t bytes); /* the BC data (as the app made it) of the process's emulated BC images */
/* the process's peak BC images (driver bytes) and peak BC data so far: 1, or 0 when it has no slot */
int vkb_memstat_owner_bc_peak(int pid, int64_t *held, int64_t *src);
void vkb_memstat_query(int pid, int64_t *pid_bytes, int64_t *total, int64_t *images, int64_t *bc_images, int64_t *bc_src);
/* server_clientwatch.c: the report thread's per-process GPU memory sample; names non-game clients holding much of it (log only) */
void vkb_clientwatch_sample(const int *pids, char (*comms)[32], const int64_t *mem, int n);
/* 1 while the device's memory is low (MemAvailable under an eighth of RAM, until it is over a sixth
 * again; VKBRIDGE_FAKE_MEMAVAIL_MB / _MEMTOTAL_MB for tests): what the server holds without need is
 * let go. Watched every ~5 s by the accounting thread, VKBRIDGE_MEM_STATS=0 too. */
int vkb_mem_low(void);
/* MemAvailable under a sixth of RAM (the mark low memory clears at), or low: no new optional memory (BC small decode) */
int vkb_mem_tight(void);

/* OPAQUE_FD on dma-bufs (server_opaque.c) */
void vkb_opaque_instance_install(vkb_srv_table *t);
int vkb_opaque_alloc_info(vkb_srv_table *t, VkMemoryAllocateInfo *ai);
VkResult vkb_opaque_alloc_retry(vkb_srv_table *t, VkMemoryAllocateInfo *ai, vkb_srv_mem *m);
int vkb_opaque_shared_info(vkb_srv_table *t, VkMemoryAllocateInfo *ai);
void vkb_opaque_shared_done(vkb_srv_mem *m, int out_fd);
const VkMemoryGetFdInfoKHR *vkb_opaque_get_fd_info(vkb_srv_table *t, const VkMemoryGetFdInfoKHR *gi, VkMemoryGetFdInfoKHR *tmp);

/* server_apicap.c: Steam mode's own processes (Xwayland, steam, steamwebhelper) shown Vulkan 1.1 and
 * gamescope 1.2 on the black-screen gate: Arm job-manager Malis below r54 with VK_EXT_extended_dynamic_state
 * (the Steam-mode black screen, MaliBridge#3/#15/#28, #11;
 * VKBRIDGE_STEAM_API_CAP, vkbQueryServer's api_cap). */
int vkb_errata_arm_release_pd(const vkb_srv_table *t, VkPhysicalDevice pd, int *arm, int *jm);
int vkb_black_gate(const vkb_srv_table *t, VkPhysicalDevice pd, const char **why);
uint32_t vkb_steam_api_cap(const vkb_srv_table *t, VkPhysicalDevice pd);

/* server_driverid.c: Arm's own driver told from others with Arm's vendor ID (Mesa PanVK) by driverID.
 * vkb_driver_id: the VkDriverId, 0 when the driver cannot say (asked once per physical device, kept
 * for the process; inst_api: the instance's version). vkb_driver_is_arm: driverID ARM_PROPRIETARY,
 * or without one vendor 0x13B5 (driver_id 0: what was asked before). */
uint32_t vkb_driver_id(const vkb_dispatch *dt, VkPhysicalDevice pd, uint32_t inst_api);
int vkb_driver_is_arm(const VkPhysicalDeviceProperties *p, uint32_t driver_id);
int vkb_driver_is_powervr(const VkPhysicalDeviceProperties *p, uint32_t driver_id); /* IMAGINATION_PROPRIETARY, else vendor 0x1010 */
int vkb_arm_driver(const vkb_dispatch *dt, VkPhysicalDevice pd, uint32_t inst_api);
const char *vkb_driver_id_name(uint32_t id);
void vkb_driver_log(const vkb_dispatch *dt, VkPhysicalDevice pd, uint32_t inst_api); /* the self-test's line */
PFN_vkGetInstanceProcAddr vkb_driverid_imitate_gipa(PFN_vkGetInstanceProcAddr gipa); /* VKBRIDGE_FAKE_DRIVER (host tests) */

/* emulation (server_emu*.c) */
uint32_t vkb_emu_detect(const vkb_dispatch *idt, VkPhysicalDevice pd, uint32_t *missing);
int vkb_emu_robust2_driver(const vkb_dispatch *dt, VkPhysicalDevice pd, VkBool32 *buf, VkBool32 *img, VkBool32 *null_desc);
int vkb_emu_robust2_image_stand_in(vkb_srv_table *inst, VkPhysicalDevice pd, uint32_t emu, const VkDeviceCreateInfo *ci);
PFN_vkGetInstanceProcAddr vkb_emu_imitate_gipa(PFN_vkGetInstanceProcAddr gipa);
/* VKBRIDGE_FAKE_MISSING=dmabufexportfail (host tests): a driver whose dma-buf export fails as claimed (server_dmabuf_ahb.c) */
PFN_vkGetInstanceProcAddr vkb_dab_imitate_gipa(PFN_vkGetInstanceProcAddr gipa);
/* BC6H -> ASTC 4x4 HDR: whether the device gets textureCompressionASTC_HDR for it (transcoding wanted,
 * the GPU has the feature; api: the instance's version): 0 no, 1 as Vulkan 1.3 core, 2 through
 * VK_EXT_texture_compression_astc_hdr (which vkCreateDevice then enables). VKBRIDGE_FAKE_MISSING=
 * ...,astchdr: no. */
int vkb_emu_bcn_astc_hdr(const vkb_dispatch *idt, VkPhysicalDevice pd, uint32_t api);
void vkb_emu_device_create_info(vkb_srv_table *inst, VkPhysicalDevice pd, uint32_t emu,
                                VkDeviceCreateInfo *ci, vkb_arena *a);
/* extension features the app turned on that the driver lacks, taken off (DXVK 1.x's geometryStreams and
 * shaderDrawParameters);
 * avail: the driver's extensions */
void vkb_emu_device_protected_off(vkb_srv_table *inst, VkDeviceCreateInfo *ci); /* protectedMemory kept from the driver (server_emu.c) */
void vkb_emu_device_clamp_features(vkb_srv_table *inst, VkPhysicalDevice pd, VkDeviceCreateInfo *ci,
                                   const VkExtensionProperties *avail, uint32_t avail_n);
/* a refused vkCreateDevice: what the request asks for that the driver lacks, as one line into out (#32) */
void vkb_emu_device_lacks(vkb_srv_table *inst, VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
                          const VkExtensionProperties *avail, uint32_t avail_n, char *out, size_t cap);
void vkb_emu_device_init(vkb_srv_table *dev, uint32_t emu);
/* host imitation of a driver without maintenance5 (VKBRIDGE_FAKE_MISSING=maint5), at the driver boundary:
 * before every driver-near layer */
void vkb_emu_driver_imitate_init(vkb_srv_table *dev);
/* server_vpzero.c: VKBRIDGE_TEST_VPINDEX_ZERO=1 (host builds only): ViewportIndex stores store 0, the GitHub #72 driver imitated */
void vkb_vpzero_imitate_init(vkb_srv_table *t);
void vkb_emu_device_destroy(vkb_srv_table *dev);
/* first when a device goes: stops the emulations' threads, which call through the layers */
void vkb_emu_device_quiesce(vkb_srv_table *dev);

/* server_hudtap.c (frame warp v2 route B, dev only) */
uint32_t vkb_hudtap_setting(void);
void vkb_hudtap_device_gone(VkDevice device);

#endif
