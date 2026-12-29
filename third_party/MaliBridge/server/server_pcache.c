/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Persistent pipeline cache. Mali compiles every pipeline from scratch in each new process unless
 * it is handed a VkPipelineCache; games through DXVK pass none. With a cache directory set
 * (--cache-dir), each device gets a cache loaded from <dir>/<vendor>-<device>-<cacheUUID>-<key>.vkpc,
 * <key> being what the client says (client/conn.c pcache_key: steam<appid> for a Steam game,
 * steam<appid>.run / .dl for Steam's shader pre-caching of it) or else the process name:
 *   - pipelines created without a cache use it;
 *   - the first caches the app creates empty start from it, and the caches the app creates are
 *     merged back into it every few seconds while the app compiles into them and when they or the
 *     device go away - except those made EXTERNALLY_SYNCHRONIZED: Zink makes one per GL program
 *     and keeps each in Mesa's disk cache itself, and never uses this one;
 *   - it is written back every few seconds while new pipelines come in (the app stops the server
 *     with SIGKILL, so there is no reliable last chance) and when the device goes away, the
 *     owner's process killed included;
 *   - several processes on one file (Steam's replayer runs a process per core) each add to what
 *     the others saved instead of replacing it (the replayer's processes start empty and save
 *     every half minute: each would otherwise hold, and reload, all of it);
 *   - a game's cache takes in the pre-caching files when it starts, and they go once it is saved
 *     with them, so "Processing Vulkan shaders" warms the cache the game itself loads.
 * The file's header is checked against the GPU before the driver sees it.
 * A device taken as lost (server_lost.c's latch) has its cache never saved or merged again: the
 * file stays as it was last saved before the loss (a player log, Mali-G615 r44p1, Resident Evil Village:
 * the device was lost 25 s into play, the game went on compiling, and its cache was saved twice
 * after the loss, 68 and 74 MB, over the one from before; the next start loaded that). Whether a
 * lost device's cache data is bad is not known: nothing of it is kept, as nothing of it runs again.
 * A cache that wedged the driver is set aside (vkb_pcache_wedged): PowerVR's DXT 25.1@6794074 (Pixel 10
 * Pro XL, a player log sessions 05 and 07) faulted building gamescope's YCbCr compute pipeline with the
 * program's saved cache loaded, and every later compute compile of that device spun until the compile
 * watchdog: a black screen at every second start. A compile that times out on a device after a contained
 * crash on it, with the device's cache loaded from its file at this start, renames that file to
 * <name>.wedged.vkpc (the total limit still trims it; no program loads it), and nothing of that run is
 * saved or merged again (a save would call into the wedged driver too). The next start compiles without
 * it. Neither a crash alone nor timeouts alone do this: a game's cache is not dropped for one bad shader.
 * Only on Imagination's driver (p->img), where it acts with VKBRIDGE_PCACHE_RELOAD=1 (by default nothing is
 * loaded there, below); every other driver, Mali included, keeps its cache and stuck notes as before.
 * Imagination's driver (driverID IMAGINATION_PROPRIETARY) is handed no saved data at all, and nothing is
 * saved for it (reload_off): the Pixel 10 Pro XL's DXT 25.1@6794074 failed 3 of 3 reloads of the ~6 MB
 * cache it wrote for gamescope - a fault in a later build and every compile after it wedged (a player log
 * sessions 05, 07), and vkCreatePipelineCache allocating until the phone had no memory left (PIXEL-NEXT
 * A2, 9 GB in 9 s) - while the small caches it wrote reloaded. That last form cannot be contained, and
 * the failure depends on the data, so it goes by the driver, not by a startup check a small cache would
 * pass. Each device keeps a cache in memory for its session (what a process builds twice is found);
 * every start compiles as a first one. VKBRIDGE_PCACHE_RELOAD=1 hands it back anyway (to try a newer
 * driver), =0 hands nothing back on any GPU (host tests).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_cores.h"

#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

/* One file per program, with a limit: a single shared file grew to 58 MB over a night of games
 * and every device (gamescope, Xwayland, Steam, each game) loaded all of it, and every cache an app
 * made was seeded with another copy - the server ran out of memory in vkCreatePipelineCache. With
 * a file per game (and pre-caching folded into it) 32 MB was too tight, and 64 MB too: RE2 (vkd3d,
 * ~9 KB a pipeline) passed it within minutes on two tablets, HL2 did too, and from then on nothing
 * new was kept, so the same compile stutter came back at every launch.
 *
 * Now VKBRIDGE_PCACHE_MAX_MB, by default RAM/64 within 64-128 MB, never more than the total limit.
 * The memory free at the device's start no longer lowers it: it used to (a quarter of MemAvailable,
 * at least 32 MB), and one tight start left RE Village's 82 MB file unloaded and the next save
 * replaced it with a few MB (Pixel 8 Pro, 2026-10). Now the memory free decides only whether the
 * file is loaded this time (about twice its size free); when it is not, saves only merge into it,
 * never write this run's smaller cache over it. The cache is one VkPipelineCache in the driver (a pipeline is created with one cache, so
 * all that should hit has to be in it, and the driver holds all of it in memory however the files
 * are cut), and a save that merges with what another process wrote holds about three of them in
 * the driver for a moment (ours, the file's, the merge, while vkGetPipelineCacheData copies it):
 * at 256 MB that was ~750 MB mid-game, enough for the low-memory killer on an 8 GB device. So the
 * default stays at 128 MB on phones under 12 GB, and a merge is skipped
 * when the memory free is under three times what it would hold (the save writes ours alone, said
 * once). What this also keeps down is the server's own copies around it: files are mapped, not
 * read into the heap, saves go from vkGetPipelineCacheData straight into the (preallocated) file's
 * pages, and they come further apart as the cache grows (a save writes all of it). Past the limit
 * the file keeps what it has, and that is said once per device.
 * Where ours with the file's would be over the limit but ours alone is not, ours alone is written
 * (this run's, the newest) instead of nothing. Steam's pre-caching files get the limit less the
 * game's own file, so that the game can take them in at its start: a player log (OPPO, Rise of the Tomb
 * Raider, v0.5.4.2) had an 89 MB game file and a 128 MB .run file, so the .run file was left out
 * at every start and the replays only merged into it. (A cache's data is the driver's own format:
 * single entries cannot be picked out of it, only whole caches kept or replaced.)
 * From 12 GB the limit follows RAM/64 up to 256 MB (about 175 MB on a 12 GB tablet, whose MemTotal reads ~11.2 GB): HL2's file reached 131 MB and was left
 * out at 128, so its stutter came back at every launch; the merge's three copies (~600-750 MB) are what the 3x-free
 * check above guards, and such a phone keeps several GB free in a game. Needs a save's memory measured on a Mali-G925 tablet. */
#define PC_MAX_MB_MIN 64u
#define PC_MAX_MB_MAX 128u
#define PC_MAX_MB_MAX_BIGRAM 256u /* from 12 GB of RAM (see the top) */
#define PC_BIGRAM_MB (12000u - 1000u) /* MemTotal of a "12 GB" phone reads ~11.2-11.6 GB */
#define PC_MAX_MB_UNKNOWN_RAM 64u
/* While the memory free is over PC_OVER_FREE_X times the limit, a program's cache may reach PC_OVER_X times it:
 * Steam's pre-caching with the game's own file was left out for being over the limit together (a player log, a
 * 15 GB phone with 7.5 GB free: 122 MB + 130 MB over 242 MB), and the game's shaders compiled again at
 * every start. VKBRIDGE_PCACHE_OVER_X=<n>: the factor (1: off, the limit is hard). A merge still needs three
 * times its size free and a file is loaded only with twice its size free (both below), and a file over the
 * plain limit is kept as it is when the memory is not there at a start. */
#define PC_OVER_X_DEFAULT 2u
#define PC_OVER_FREE_X 4u
#define PC_MAX_MB_SET_MAX (1u << 20) /* VKBRIDGE_PCACHE_MAX_MB above this is taken as this */
/* A <file>.<pid>.<n>.tmp left by a killed save (its size reserved in full) goes at the next trim
 * once its process is gone, or after this long whatever its pid (pids are reused). */
#define PC_TMP_STALE_S 600
/* App-made caches start from the program's cache only while it is this small, and only the first
 * few: Zink makes one per GL program (and keeps each in Mesa's disk cache), so every one of them
 * got - and wrote back to Mesa's cache, and copied over the socket - the whole Steam UI cache. */
/* All the program files together (VKBRIDGE_PCACHE_TOTAL_MB, 0: no limit). On Android the directory
 * is in the app's files now, which the system never trims, and a file per game adds up: past the
 * limit the files used longest ago go, at the server's start and now and then at a new device
 * (a file is touched when it is loaded, so its time is when it was last used or saved). */
#define PC_TOTAL_MB_DEFAULT 1024u
#define PC_TRIM_PERIOD_S 300
#define PC_SEED_MAX (8u << 20)
#define PC_SEED_CACHES 2
#define PC_SAVE_PERIOD_S 10
#define PC_FULL_SLACK_DIV 2 /* see reload() */
/* Above this a save waits longer, in proportion (a 256 MB cache: every 60 s at most). */
#define PC_SAVE_BIG (32u << 20)
#define PC_SAVE_PERIOD_MAX_S 60
#define PC_WARM_SAVE_PERIOD_S 30
#define PC_WARM_KINDS 3
/* Files of Steam's pre-caching a game takes in at one start (each replay device writes one of its own, below);
 * more wait for the next start. */
#define PC_WARM_FILES 64

static const char *const warm_kinds[PC_WARM_KINDS] = {"run", "dl", "warm"}; /* recorded here first; "warm": the server's own (W2 S2) */

/* A set of 64-bit pipeline keys (open addressing; 0 is never a key). */
typedef struct pc_keyset {
    uint64_t *k;
    size_t cap, n;
} pc_keyset;

/* Shader module handle -> hash of its code (PC_MM_DEAD: a destroyed one's slot). */
typedef struct pc_modmap {
    uint64_t *h, *v;
    size_t cap, n;
} pc_modmap;

/* A file as last read or written (another process saving it changes it). */
typedef struct pc_ident {
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtime;
    int valid;
} pc_ident;

/* A cache the app made. */
typedef struct pc_app {
    VkPipelineCache cache;
    int extsync; /* VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT: never merged */
    int used;    /* compiled into since it was last merged */
    int route;   /* made empty: pipelines made with it are made with the program's cache instead (see "app caches made empty") */
    struct pc_app *next;
} pc_app;

typedef struct vkb_pcache {
    vkb_srv_table *t;
    VkPipelineCache cache;
    char path[512];
    int dirty;
    /* the converter cache shared by every program of this driver (vkb_pcache_conv_*): the BC converters compile into it, not into `cache` */
    VkPipelineCache conv;
    char conv_path[600];
    int conv_dirty, conv_told;
    uint64_t conv_late;   /* compiles into it cut at the limit that ended in the driver after (vkb_pcache_late_end; atomic) */
    size_t conv_saved, conv_loaded;
    size_t saved_size;    /* size of `cache` at the last save (or load) */
    size_t mem_size;      /* its size in the driver at the last save, over the limit too (vkb_pcache_stats) */
    pc_ident file;        /* the file as this cache last read or wrote it */
    int covers;           /* the file holds nothing `cache` lacks (it was written from it alone) */
    int full_warned;
    int full;             /* ours alone was over the limit at a save: never written again, so app caches are no longer merged into it (atomic) */
    unsigned reloads;     /* times it went back to the file past the limit (reload) */
    int over_warned;      /* warn_over said for this device */
    int nomerge_warned;   /* a merge skipped for want of memory, said */
    int lost_warned;      /* a save skipped because the device was lost, said (atomic) */
    int loaded;           /* its own file's data was handed to the driver at the device's start */
    int wedged;           /* the driver wedged with it (vkb_pcache_wedged): never saved or merged again (atomic) */
    int aside;            /* and it came from its file, which was set aside: what times out on the device now is the wedge's doing (atomic) */
    int memonly;          /* reload_off: nothing loaded, seeded, merged or saved; the cache lives for the session only */
    int no_session;       /* pipelines the app made without a cache get none of ours either (Imagination's driver; VKBRIDGE_PCACHE_SESSION) */
    int img;              /* Imagination's driver (driverID): the only one whose wedged cache is set aside (vkb_pcache_wedged) */
    int not_loaded;       /* the file was left unloaded for want of memory: saves only merge into it */
    size_t started;       /* what its own file (or the program's file by name) handed the driver at the device's start */
    int keep_warned;      /* a save skipped to keep that file, said */
    int alone_warned;     /* a save of ours alone in place of a merge over the limit, said */
    uint64_t beside;      /* Steam's pre-caching: the size of the game's own file, which the limit leaves room for */
    uint64_t max;         /* the per-program limit in bytes (file_limit at the device's start; raised to max_ext when the cache was over it with plenty of memory free) */
    uint64_t max_ext;     /* the most it may be raised to (PC_OVER_X times file_limit, within the total limit) */
    int save_err;         /* errno of the last failed save, said once (0: the last one worked) */
    int warm_role;        /* Steam's shader pre-caching (key steam<id>.run/.dl), or the server's own warm replay (.warm) */
    int warm_game;        /* W2 S2: the server's own warm replay with no game (key <game>.warm, server_warm.c) */
    pc_keyset wkeys;      /* its game's file's keys (that file's .keys): what the replay need not make (under klock) */
    time_t last_save;     /* CLOCK_MONOTONIC seconds */
    unsigned low_held;    /* background saves held in this low-memory spell (low_hold) */
    time_t low_held_at;   /* CLOCK_MONOTONIC seconds of the first of them (0: none held now) */
    char (*warm)[512];    /* pre-caching files taken in, removed after the next save (PC_WARM_FILES at most) */
    pc_ident *warm_id;
    uint64_t took_hash;   /* of the server's own warm files among them (vkb_pcache_took_warm) */
    int nwarm;
    char warm_base[512];  /* Steam's pre-caching: <dir>/<gpu>-<key> (steam<id>.dl / .run), the start of every file of its kind */
    unsigned warm_saves;  /* its saves that wrote */
    uint64_t with_app, with_ours; /* pipelines made with a cache of the app's / with ours (atomic; said at a pre-caching device's end) */
    pthread_rwlock_t use; /* merges into `cache` (write) / pipelines compiled with it (read) */
    pthread_mutex_t alock;
    uint64_t imi_grow;    /* VKBRIDGE_TEST_PCACHE_GROW: pipelines made through it (atomic) */
    pc_app *apps;
    unsigned seeded;
    unsigned routes;       /* app caches made empty, routed to this one (atomic; see "app caches made empty") */
    uint64_t routed;       /* pipelines made with them (atomic) */
    int seed_logged;
    PFN_vkCreateGraphicsPipelines create_gfx;
    PFN_vkCreateComputePipelines create_compute;
    PFN_vkCreatePipelineCache create_cache;
    PFN_vkDestroyPipelineCache destroy_cache;
    PFN_vkCreateShaderModule create_module;
    PFN_vkDestroyShaderModule destroy_module;
    /* Generations (see "pipeline keys" below). */
    pthread_mutex_t klock; /* the key sets, the module map and the counts; taken after `use`, never before it */
    pc_keyset keys;        /* pipelines `cache` holds (complete when `listed`) */
    pc_keyset fresh;       /* pipelines `rc` holds: new this session, not in the file */
    pc_keyset sidekeys;    /* pipelines `side` holds */
    pc_keyset seen;        /* pipelines made this session (each counted once) */
    pc_keyset pkeys;       /* the partial-list fix: the keys a PARTIAL list named (or `keys` when pre-caching made the list partial): in `cache`
                            * all the same (a subset of it), so a make of one is a find. Kept only with VKBRIDGE_LAZY_PIPES=1
                            * (lz_defer), for vkb_pcache_lazy_verdict/take and the list the next save writes; never in the
                            * generation counts (not listed = build times decide, as before) */
    pc_keyset ckeys;       /* the count mode (VKBRIDGE_LAZY_PIPES not 1): the keys a PARTIAL list named, kept ONLY for the count line's
                            * 'found' (in the file all the same); nothing else reads them ( 12-11: the count mode threw them
                            * away, so 'found' was this session's repeats: ER on a warm cache 'found 89, new 8877') */
    int lz_defer;          /* VKBRIDGE_LAZY_PIPES=1 (or defer): the lazy layer may defer creates (server_lazypipe.c) */
    /* RELIST (VKBRIDGE_PCACHE_RELIST=1, with lz_defer): on a file with no complete list, the keys
     * first built this session under VKBRIDGE_PCACHE_SLOW_MS (found by the driver: in the file), not named by the list; a save
     * that writes no data (nothing grew, or past the limit) rewrites only the list with them (relist_write) */
    int relist_on;
    pc_keyset relist;
    size_t relist_told;    /* relist.n when the list last named them all */
    unsigned relists;      /* lists written by relist_write (for its line) */
    pc_modmap mods;        /* shader module -> hash of its code */
    VkPipelineCache rc;    /* new pipelines, kept apart from `cache` until both fit the limit together (listed only) */
    VkPipelineCache side;  /* the previous generation once a new one started: found pipelines this session, never saved */
    int gen_on;            /* VKBRIDGE_PCACHE_GEN (default on) */
    int listed;            /* `keys` lists all of `cache` (its file had a complete list, or it started empty) */
    int route;             /* new pipelines go to `rc` (gen_on and listed) */
    const char *nolist;    /* why there is no complete list (for its line) */
    int apps_in;           /* an app's own cache (not made empty) was merged into `cache`: pipelines without keys are in it, so the
                            * list it saves is partial (see "a list naming none") */
    uint64_t gen;          /* the generation of the file it saves */
    unsigned gens;         /* generations started this session */
    unsigned folds;        /* times rc went into the program's cache */
    uint64_t at_load;      /* pipelines listed at the device's start */
    uint64_t n_hit, n_new, n_slow, n_fast, n_dropped; /* this session (under klock) */
    uint64_t n_hit_slow;   /* found keys whose first build took the slow mark or more: the driver compiled them (a rewrite beneath this
                            * layer changed what it gets, e.g. after an update; our key the same). Under klock */
    uint64_t n_warm;       /* made ahead by the recipe replay (vkb_bg_compile; under klock): never in n_hit/n_new or `seen`, so
                            * the game's own create of the same pipeline later counts as found */
    uint64_t imi_rc;       /* VKBRIDGE_TEST_PCACHE_GROW: pipelines made into rc */
    /* LAZYPIPE step 1, the count mode (VKBRIDGE_LAZY_PIPES, default count; 0 off): per device, the creates a lazy layer could
     * defer (found in a cache = no compile at a later first bind) and whether the game binds them. Handles -> class in lz_h/lz_f
     * (open addressing, grown at 3/4), under lzlock. lz_line: "lazy pipelines (count), device N: ..." every 30 s while it changes
     * and at the device's end. */
    /* SHAREPIPE (VKBRIDGE_SHARE_PIPES): byte-identical creates (ex_hash) share one driver pipeline;
     * the app gets a stand-in (an sp_alias address) for each repeat. Under splock: sp_byhash exact hash -> sp_ent, sp_byreal real
     * pipeline -> sp_ent, sp_alias set; bind / destroy / basePipelineHandle translate stand-ins (pc_CmdBindPipeline, pc_DestroyPipeline). */
    int sp_on;
    pthread_mutex_t splock;
    struct sp_map { uint64_t *k, *v; uint32_t cap, n; } sp_byhash, sp_byreal, sp_alias;
    uint64_t sp_creates, sp_shared, sp_told, sp_told_ns;
    uint64_t sp_not[6]; /* creates not tried, by reason: 1 flags, 2 library/feedback structure, 3 flags2, 4 in a batch, 5 unkeyed */
    PFN_vkCmdBindPipeline bind_pipe;
    PFN_vkDestroyPipeline destroy_pipe;
    int lz_on, lz_exact;   /* lz_exact: VKBRIDGE_LAZY_PIPES=exact, repeats checked on the whole encoded create info too */
    uint64_t lz_gen;       /* SRVCALL: bumped at each lz_put (a handle's flags may start over): the per-thread "counted as bound" cache */
    int lz_fast;           /* SRVCALL on for this device (server_srvcall.c) */
    pc_keyset lz_xseen;    /* exact hashes made this session (under klock) */
    uint64_t lz_xrep;
    pthread_mutex_t lzlock;
    uint64_t *lz_h;
    uint8_t *lz_f;
    uint32_t lz_cap, lz_n;
    uint64_t lz_c, lz_keyed, lz_rep, lz_found, lz_new, lz_app, lz_bound, lz_bfound, lz_bnew, lz_told, lz_told_ns;
    int lazy_hold;         /* LAZYPIPE (server_lazypipe.c): stand-ins whose pipeline is not made yet (atomic); no park while any */
    /* SAVEHOLD (, see saver): creates in flight / last create (atomic), held background save */
    int inflight;
    uint64_t last_create_ns;
    time_t hold_since;     /* the saver's thread only */
    unsigned holds, forced;
    double hold_s_total, hold_s_max;
    size_t empty_size;     /* the data of an empty cache (its header) */
    size_t aux_size;       /* rc and side at the last save (vkb_pcache_stats) */
    /* Parking (see park()): while memory is low and no pipeline is made, `cache` is an empty one and its file holds
     * everything it held; the first use made after that makes it again from the file (unpark). */
    int parked;            /* atomic; changed under park_mx and the write lock of `use` */
    int start_plenty;      /* memory was plentiful at the device's start (plenty_now): a later raise_limit may use it */
    int danger;            /* this program ran short of memory here (<file>.danger exists or was written now): never raised (atomic) */
    time_t last_make;      /* CLOCK_MONOTONIC seconds of the last pipeline creation through this device (atomic) */
    unsigned parks;        /* times parked (under park_mx) */
    unsigned remade;       /* times made again after a park (atomic): each makes the next park wait longer (park_wait) */
    pthread_mutex_t park_mx;
    /* LAZYLOAD (see lazy_load_on): the device started parked, its file not handed to the driver until its first use */
    int lazy_start;        /* started parked (under park_mx) */
    uint64_t handed;       /* bytes of saved cache data handed to the driver this session: at the start, unparks (atomic) */
    /* OVERFLOW (see "the overflow" below): a full file with no complete list keeps what it compiled past its limit apart */
    int ov_on;             /* this device routes the noted misses to the overflow (cleared under the write lock of `use`) */
    int ov_state;          /* 0: its data not handed to the driver yet, 1: ovc made (from <file>.over.vkpc or empty), -1: could not (off) */
    int ov_full;           /* the overflow is over its cap: nothing new routed to it (atomic) */
    int ov_dirty;          /* ovc holds pipelines its file lacks (atomic) */
    int ov_miss_dirty;     /* misses noted, or wanted ones built, since the miss list was written (atomic) */
    int ov_drop;           /* a new generation took the overflow in: its files go at that generation's first save */
    char ov_path[520];     /* <file>.over.vkpc (its list: <file>.over.keys) */
    char ov_miss[520];     /* <file>.over.miss */
    VkPipelineCache ovc;
    pc_ident ov_file;      /* the overflow file as ovc last read or wrote it */
    pc_keyset ovkeys;      /* pipelines ovc holds (complete); under klock */
    pc_keyset ovwant;      /* misses noted by earlier sessions, not in it yet: made with ovc when created; under klock */
    pc_keyset ovpend;      /* first builds over the slow mark into `cache` since the last save; under klock */
    pc_keyset ovmiss;      /* misses noted this session (a save refused for size, and `cache` grew): for the next start; under klock */
    size_t ov_last;        /* `cache`'s size at the last save's look (0: since its file was loaded = saved_size) */
    uint64_t ov_cap;       /* the overflow's own limit (bytes) */
    uint64_t ov_imi;       /* VKBRIDGE_TEST_PCACHE_GROW: pipelines in ovc (atomic) */
    uint64_t ov_found, ov_built, ov_noted; /* this session: creates found in it / built into it, misses noted (under klock) */
    unsigned ov_saves;
    size_t ov_size;        /* ovc at its last save (vkb_pcache_stats) */
    pthread_mutex_t ov_mx;
    struct vkb_pcache *next;
} vkb_pcache;

static const char *pc_dir;
/* pc_lock: the list and trim, held only briefly (a new device takes it). save_lock: every save, so
 * the checks of a file against what another device in this process wrote hold until its rename; a
 * cache is freed only with it held, so the saver can walk the list without pc_lock while saving. */
static pthread_mutex_t pc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t save_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned tmp_seq;
static vkb_pcache *pc_list;
static int pc_thread_started;
static void app_used(vkb_pcache *p, VkPipelineCache cache);
static void conv_save(vkb_pcache *p, const char *when);
static uint64_t pc_made; /* pipelines made through the caches (atomic; the server's memory line) */
/* VKBRIDGE_TEST_PCACHE_GROW=<n> (host tests; 1 when not a number): a driver whose cache grows with every pipeline imitated
 * over one whose cache data keeps one size (lavapipe: its data is a header, so no save past the first ever happened on it).
 * Each pipeline made through a device's caches adds n bytes to the size its saves see, so they write (the driver's own data)
 * as on Mali; a start whose file lists its pipelines starts at n bytes each of them. -1: not read yet. */
static int imi_grow_on = -1;
/* VKBRIDGE_TEST_PCACHE_HELD=<a .keys file> (host tests, with VKBRIDGE_TEST_PCACHE_GROW): the keys the imitated driver already holds
 * in a file with no complete list (Steam's pre-caching, earlier sessions: G720 tablet RE8, 17375 of 17392 found and the data never grew):
 * a pipeline of one adds no imitated growth, and such a file's start counts the driver's data as saved, so a session that only
 * finds saves nothing, as on Mali. Read once (pc_imi_held_load). */
static int ks_add(pc_keyset *s, uint64_t k);
static pc_keyset imi_held;
static int imi_held_on = -1;
static void pc_imi_held_load(void)
{
    if (__atomic_load_n(&imi_held_on, __ATOMIC_ACQUIRE) >= 0) return;
    const char *f = getenv("VKBRIDGE_TEST_PCACHE_HELD");
    int on = 0;
    FILE *fp = f && *f ? fopen(f, "rb") : NULL;
    if (fp) {
        uint8_t hdr[56];
        uint64_t k;
        if (fread(hdr, 1, sizeof(hdr), fp) == sizeof(hdr))
            while (fread(&k, sizeof(k), 1, fp) == 1) on |= ks_add(&imi_held, k);
        fclose(fp);
    }
    if (on) VKB_WARN("VKBRIDGE_TEST_PCACHE_HELD: %zu keys imitated as held by the driver in a file with no complete list (host tests)", imi_held.n);
    __atomic_store_n(&imi_held_on, on, __ATOMIC_RELEASE);
}
/* VKBRIDGE_TEST_PCACHE_SLOW_UNHELD=1 (host tests, with _GROW and _HELD): a build's time is imitated too, as on Mali: a pipeline the
 * imitated driver holds (HELD) takes no time (found), any other one takes longer than VKBRIDGE_PCACHE_SLOW_MS (compiled). lavapipe
 * builds every test pipeline in about the same time, so build times alone cannot tell a find from a compile there. */
static int imi_slow_unheld(void)
{
    static int v = -1;
    if (__atomic_load_n(&v, __ATOMIC_RELAXED) < 0) {
        const char *e = getenv("VKBRIDGE_TEST_PCACHE_SLOW_UNHELD");
        __atomic_store_n(&v, e && !strcmp(e, "1"), __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&v, __ATOMIC_RELAXED) && __atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0 &&
           __atomic_load_n(&imi_held_on, __ATOMIC_RELAXED) > 0;
}

const char *vkb_pcache_dir(void) { return pc_dir; }

static void trim(const char *keep, int now);
static void keys_path(const char *vkpc, char *out, size_t cap);

/* Test toggles without restarting the app (the server lives in it and reads its environment once):
 * <cache dir>/env holds KEY=VALUE lines (# comments), read again at every vkCreateDevice, and
 * vkb_srv_env() prefers them to the process environment. Only switches read per device take
 * effect this way (VKBRIDGE_SPIRV_FIX, VKBRIDGE_EMU_OFF, ... - see their users). A removed file
 * drops the overrides at the next device. Old tables stay allocated: a returned value is never freed. */
typedef struct env_kv {
    char *key, *val;
    int app; /* inside the app's '# >>> droiddeck-env passthrough' block (its own settings for the session), not a tester's line */
} env_kv;
static env_kv *env_tab;
static unsigned env_n;
static pthread_mutex_t env_lock = PTHREAD_MUTEX_INITIALIZER;
/* The file as last read (vkb_srv_env_refresh): there or not, and its identity, size and times */
typedef struct env_stamp {
    int there;
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtime, ctime;
} env_stamp;
static env_stamp env_read;
static int env_loaded; /* env_lock: env_tab/env_read are from a read of the file (ENVKEEP) */

static env_stamp env_stamp_of(const struct stat *st)
{
    env_stamp s = {0};
    if (!st) return s;
    s.there = 1;
    s.dev = st->st_dev;
    s.ino = st->st_ino;
    s.size = st->st_size;
    s.mtime = st->st_mtim;
    s.ctime = st->st_ctim;
    return s;
}

static int env_stamp_same(const env_stamp *a, const env_stamp *b)
{
    if (a->there != b->there) return 0;
    if (!a->there) return 1;
    return a->dev == b->dev && a->ino == b->ino && a->size == b->size && a->mtime.tv_sec == b->mtime.tv_sec &&
           a->mtime.tv_nsec == b->mtime.tv_nsec && a->ctime.tv_sec == b->ctime.tv_sec && a->ctime.tv_nsec == b->ctime.tv_nsec;
}

void vkb_srv_env_reload(void)
{
    if (!pc_dir) return;
    vkb_cache_dir_ensure(); /* a new device is a good time to notice it went */
    char path[600];
    snprintf(path, sizeof(path), "%s/env", pc_dir);
    FILE *f = fopen(path, "r");
    struct stat st;
    env_stamp stamp = env_stamp_of(f && fstat(fileno(f), &st) == 0 ? &st : NULL);
    /* ENVKEEP: the file unchanged since it was last read (identity, size, times): its table is kept, not read and allocated
     * again (each device's vkCreateDevice comes here; a new table was ~1-4 KB the server kept for its life, as old tables
     * are never freed). Its overrides are said again as before. A published table is never changed, so it is read unlocked. */
    pthread_mutex_lock(&env_lock);
    int keep = env_loaded && stamp.there && env_stamp_same(&stamp, &env_read);
    const env_kv *kt = env_tab;
    unsigned kn = env_n;
    pthread_mutex_unlock(&env_lock);
    if (keep) {
        fclose(f);
        for (unsigned i = 0; i < kn; i++) VKB_INFO("override from %s: %s=%s", path, kt[i].key, kt[i].val);
        if (kn) VKB_INFO("%u override(s) from %s in effect (the file unchanged: its table kept)", kn, path);
        vkb_lbcache_apply();
        vkb_srv_running_seq_refresh();
        return;
    }
    env_kv *tab = NULL;
    unsigned n = 0, cap = 0;
    char line[512];
    int in_app = 0;
    while (f && fgets(line, sizeof(line), f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (!strncmp(s, "# >>> droiddeck-env passthrough", 31)) in_app = 1;
        else if (!strncmp(s, "# <<< droiddeck-env passthrough", 31)) in_app = 0;
        if (*s == '#' || !*s) continue;
        size_t len = strcspn(s, "\r\n");
        s[len] = 0;
        char *eq = strchr(s, '=');
        if (!eq || eq == s) continue;
        *eq = 0;
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            env_kv *t = realloc(tab, cap * sizeof(*tab));
            if (!t) break;
            tab = t;
        }
        tab[n].key = strdup(s);
        tab[n].val = strdup(eq + 1);
        tab[n].app = in_app;
        VKB_INFO("override from %s: %s=%s", path, tab[n].key, tab[n].val);
        n++;
    }
    if (f) fclose(f);
    pthread_mutex_lock(&env_lock);
    if (env_n || n) VKB_INFO("%u override(s) from %s in effect", n, path);
    env_tab = tab; /* the previous table is left allocated (see above) */
    env_n = n;
    env_read = stamp;
    env_loaded = 1;
    pthread_mutex_unlock(&env_lock);
    vkb_lbcache_apply(); /* VKBRIDGE_LARGEBLOCK_CACHE may come from this file (droiddeck-env passthrough) */
    vkb_srv_running_seq_refresh(); /* VKBRIDGE_RUNNING_SEQ, the same */
}

/* Read again only when the file changed since it was last read (written, edited, replaced or
 * removed). At vkbQueryServer: a process asks for its client switches (VKBRIDGE_HEAP_MAX_MB,
 * VKBRIDGE_SPOOF_GPU, VKBRIDGE_PRESENT_TIMEOUT_S, VKBRIDGE_QUERY_MIRROR, VKBRIDGE_HITCH_MS, ...) before it makes a
 * device, so without this the first process after the file changed got the values from before
 * (only vkCreateDevice read it again). */
void vkb_srv_env_refresh(void)
{
    if (!pc_dir) return;
    char path[600];
    snprintf(path, sizeof(path), "%s/env", pc_dir);
    struct stat st;
    env_stamp now = env_stamp_of(stat(path, &st) == 0 ? &st : NULL);
    pthread_mutex_lock(&env_lock);
    int same = env_stamp_same(&now, &env_read);
    pthread_mutex_unlock(&env_lock);
    if (!same) vkb_srv_env_reload();
}

const char *vkb_srv_env_list(char *out, size_t cap)
{
    size_t len = 0;
    out[0] = 0;
    pthread_mutex_lock(&env_lock);
    for (unsigned i = 0; i < env_n && len < cap; i++)
        len += (size_t)snprintf(out + len, cap - len, "%s%s=%s", len ? " " : "", env_tab[i].key, env_tab[i].val);
    pthread_mutex_unlock(&env_lock);
    return out;
}

/* The same, only the app's own lines (app 1) or only the others (app 0: a tester's overrides). */
const char *vkb_srv_env_list_from(char *out, size_t cap, int app)
{
    size_t len = 0;
    out[0] = 0;
    pthread_mutex_lock(&env_lock);
    for (unsigned i = 0; i < env_n && len < cap; i++)
        if (!env_tab[i].app == !app)
            len += (size_t)snprintf(out + len, cap - len, "%s%s=%s", len ? " " : "", env_tab[i].key, env_tab[i].val);
    pthread_mutex_unlock(&env_lock);
    return out;
}

const char *vkb_srv_env_override(const char *name)
{
    const char *v = NULL;
    pthread_mutex_lock(&env_lock);
    for (unsigned i = 0; i < env_n && !v; i++)
        if (!strcmp(env_tab[i].key, name)) v = env_tab[i].val;
    pthread_mutex_unlock(&env_lock);
    return v;
}

/* First found wins: on a client's connection thread that game's preset file (the user's own choice
 * for it), then <cache dir>/env (the developer's and tester's override, read again at each
 * device), the server's environment, then that game's built-in preset (server_presets.c). The
 * global places beat the built-in preset so that one line in <cache dir>/env overrides a stale
 * one for every game at once. */
const char *vkb_srv_env_src(const char *name, int *src)
{
    int ps = VKB_ENV_SRC_NONE, s;
    const char *pv = vkb_preset_get(vkb_srv_current_proc(), name, &ps);
    const char *v = NULL;
    if (pv && ps == VKB_ENV_SRC_PRESET_FILE) v = pv, s = ps;
    else if ((v = vkb_srv_env_override(name))) s = VKB_ENV_SRC_CACHE_ENV;
    else if ((v = getenv(name))) s = VKB_ENV_SRC_ENV;
    else v = pv, s = ps;
    if (src) *src = v ? s : VKB_ENV_SRC_NONE;
    return v;
}

const char *vkb_srv_env(const char *name) { return vkb_srv_env_src(name, NULL); }

const char *vkb_srv_env_global(const char *name)
{
    const char *v = vkb_srv_env_override(name);
    return v ? v : getenv(name);
}

const char *vkb_env_src_name(int src)
{
    switch (src) {
    case VKB_ENV_SRC_CACHE_ENV: return "<cache dir>/env";
    case VKB_ENV_SRC_ENV: return "the environment";
    case VKB_ENV_SRC_PRESET_FILE: return "the game's preset file";
    case VKB_ENV_SRC_PRESET_BUILTIN: return "the game's built-in preset";
    default: return "the default";
    }
}

/* mkdir -p: 0, or -1 with errno. */
int vkb_mkdirs(const char *path)
{
    char buf[600];
    size_t n = strlen(path);
    if (!n || n >= sizeof(buf)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(buf, path, n + 1);
    for (char *s = buf + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (mkdir(buf, 0700) != 0 && errno != EEXIST) return -1;
        *s = '/';
    }
    if (mkdir(buf, 0700) != 0 && errno != EEXIST) return -1;
    struct stat st;
    if (stat(buf, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    return 0;
}

/* The cache directory can go while the server runs: Android empties an app's cache directory when
 * storage runs out (a tablet at 100% lost it, the server's files and the env file with it, and
 * every save after that failed with ENOENT). Each writer into it calls this when it is missing:
 * it is made again, once, and said once. 1 when the directory is there. */
static pthread_mutex_t dir_lock = PTHREAD_MUTEX_INITIALIZER;
static int dir_fail_logged, nospace;

int vkb_cache_dir_ensure(void)
{
    if (!pc_dir) return 0;
    struct stat st;
    if (stat(pc_dir, &st) == 0 && S_ISDIR(st.st_mode)) return 1;
    pthread_mutex_lock(&dir_lock);
    int ok = stat(pc_dir, &st) == 0 && S_ISDIR(st.st_mode); /* another writer made it meanwhile */
    if (!ok) {
        ok = vkb_mkdirs(pc_dir) == 0;
        if (ok) {
            dir_fail_logged = 0;
            VKB_WARN("cache directory %s was removed; recreated (its pipeline caches, probe profile and env file are gone with it)", pc_dir);
        } else if (!dir_fail_logged) {
            dir_fail_logged = 1;
            VKB_WARN("cache directory %s was removed and cannot be made again: %s; nothing is saved until it can", pc_dir, strerror(errno));
        }
    }
    pthread_mutex_unlock(&dir_lock);
    return ok;
}

/* <cache dir>/<sub>, made (and the cache directory with it) if missing; 0 or -1 with errno. */
int vkb_cache_subdir(const char *sub)
{
    if (!pc_dir || !vkb_cache_dir_ensure()) {
        errno = ENOENT;
        return -1;
    }
    char path[700];
    snprintf(path, sizeof(path), "%s/%s", pc_dir, sub);
    if (mkdir(path, 0700) != 0 && errno != EEXIST) return -1;
    return 0;
}

/* A write into the cache directory failed with errno e. A full storage is said once until a write
 * goes through again (vkb_cache_write_ok), whoever hits it: the server keeps running and the
 * writers keep trying quietly. Returns 1 when the caller should report the error itself. */
int vkb_cache_write_failed(const char *what, int e)
{
    if (e != ENOSPC && e != EDQUOT) return 1;
    if (!__atomic_exchange_n(&nospace, 1, __ATOMIC_RELAXED))
        VKB_WARN("cache directory %s: no space left on the device (%s not written); the bridge keeps running and tries again quietly", pc_dir ? pc_dir : "",
                 what);
    return 0;
}

void vkb_cache_write_ok(void)
{
    if (__atomic_load_n(&nospace, __ATOMIC_RELAXED) && __atomic_exchange_n(&nospace, 0, __ATOMIC_RELAXED))
        VKB_INFO("cache directory %s: writes go through again", pc_dir ? pc_dir : "");
}

void vkb_pcache_set_dir(const char *dir)
{
    if (!dir || !*dir) return;
    vkb_mkdirs(dir);
    /* A copy: the in-app start frees its string after server_init (The412Banner, e40cd361). */
    char *copy = strdup(dir);
    if (!copy) return;
    free((char *)pc_dir);
    pc_dir = copy;
    VKB_INFO("pipeline cache directory %s", dir);
    pthread_mutex_lock(&pc_lock);
    trim(NULL, 1);
    pthread_mutex_unlock(&pc_lock);
}

typedef struct pc_entry {
    char name[256];
    off_t size;
    struct timespec mtime;
    int cls; /* trim order: 0 Steam's pre-caching leftovers, 1 system programs, 2 games */
} pc_entry;

/* Which files a trim takes first. Games last: a game's cache removed is compile stutter at every new place the next time it runs
 * (a Sekiro run 11-21: '0 KB loaded' after our 1 GB trim, with 59 GB free). */
static const char *const pc_system_names[] = {"vulkaninfo", "gamescope", "Xwayland", "steam", "steamwebhelper", "plasmashell",
    "kwin_wayland", "ksplashqml", "droiddeck-vkbri", "vulkandriverque", "xdg-desktop-por", "kaccess", "ksmserver", "DiscoverNotifie",
    "glxgears", "vkcube", "explorer.exe", "hellovr_vulkan", "gldriverquery", "fossilize_repla", NULL};

static int entry_class(const char *name)
{
    size_t len = strlen(name);
    const char *dl = strstr(name, ".dl.");
    if (dl && len > 5) { /* <prog>.dl.<pid>.vkpc: one replay process's own file, taken in by the game */
        const char *q = dl + 4;
        while (*q >= '0' && *q <= '9') q++;
        if (q > dl + 4 && !strcmp(q, ".vkpc")) return 0;
    }
    const char *prog = name; /* <vendor>-<device>-<driver hash>-<program>.vkpc */
    for (int dash = 0; dash < 3 && prog; dash++) prog = strchr(prog, '-'), prog = prog ? prog + 1 : NULL;
    if (!prog) return 2;
    size_t plen = strlen(prog) > 5 ? strlen(prog) - 5 : 0;
    for (int i = 0; pc_system_names[i]; i++)
        if (strlen(pc_system_names[i]) == plen && !strncmp(prog, pc_system_names[i], plen)) return 1;
    return 2;
}

static int entry_older(const void *a, const void *b)
{
    const pc_entry *x = a, *y = b;
    if (x->cls != y->cls) return x->cls < y->cls ? -1 : 1;
    if (x->mtime.tv_sec != y->mtime.tv_sec) return x->mtime.tv_sec < y->mtime.tv_sec ? -1 : 1;
    return x->mtime.tv_nsec < y->mtime.tv_nsec ? -1 : x->mtime.tv_nsec > y->mtime.tv_nsec;
}

static uint64_t total_limit(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_PCACHE_TOTAL_MB");
    return (uint64_t)(v && *v ? strtoull(v, NULL, 10) : PC_TOTAL_MB_DEFAULT) << 20;
}

/* The folder's limit for a trim: the base (VKBRIDGE_PCACHE_TOTAL_MB, 1 GB by default) plus a tenth of the free storage, at most
 * eight times the base, so game caches stay while storage is plentiful; under PC_LOW_FREE_MB free, the base alone (as before).
 * VKBRIDGE_TEST_FREE_MB stands in for the free storage (host tests). */
#define PC_LOW_FREE_MB 2048u
/* A game's file started in the last PC_RECENT_DAYS is not removed by the trim while storage is not low: the limit is soft for them.
 * The Ultra 12-04: the folder sat at its ~1.6 GB limit with 8 GB free, three games of 340-410 MB took 69 % of it, and every game last
 * started before 11-30 had been removed - DMC5 (last started 11-25) began at '0 KB loaded' and compiled its 700 pipelines again.
 * Under PC_LOW_FREE_MB free storage the old rule stays (oldest first, games last). */
#define PC_RECENT_DAYS 14
static uint64_t storage_limit(uint64_t base, uint64_t *free_mb, int *low)
{
    const char *v = vkb_srv_env("VKBRIDGE_TEST_FREE_MB");
    uint64_t f = 0;
    if (v && *v) f = strtoull(v, NULL, 10);
    else {
        struct statvfs sv;
        if (!pc_dir || statvfs(pc_dir, &sv) != 0) { *free_mb = 0; *low = 1; return base; }
        f = ((uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize) >> 20;
    }
    *free_mb = f;
    *low = f < PC_LOW_FREE_MB;
    if (*low) return base;
    uint64_t grown = base + ((f << 20) / 10), cap = base * 8;
    return grown < cap ? grown : cap;
}

/* The limit of one program's file, in bytes (see the top). */
static uint64_t file_limit(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_PCACHE_MAX_MB");
    double set = v && *v ? strtod(v, NULL) : 0; /* fractions too (the host tests' caches are KB) */
    uint64_t bytes;
    if (set > 0) {
        if (set > PC_MAX_MB_SET_MAX) set = PC_MAX_MB_SET_MAX; /* (uint64_t) of a huge double is undefined */
        bytes = set * 1048576.0 < 1024 ? 1024 : (uint64_t)(set * 1048576.0);
    } else {
        uint64_t ram = vkb_memtotal_mb(), mb = ram ? ram / 64 : PC_MAX_MB_UNKNOWN_RAM;
        uint64_t max = ram >= PC_BIGRAM_MB ? PC_MAX_MB_MAX_BIGRAM : PC_MAX_MB_MAX;
        mb = mb < PC_MAX_MB_MIN ? PC_MAX_MB_MIN : mb > max ? max : mb;
        bytes = mb << 20;
    }
    uint64_t total = total_limit();
    return total && bytes > total ? total : bytes;
}

/* A limit for the log: "256 MB" (or "4 KB" below 1 MB). */
static const char *limit_str(char out[32], uint64_t bytes)
{
    if (bytes >= (1u << 20)) snprintf(out, 32, "%llu MB", (unsigned long long)(bytes >> 20));
    else snprintf(out, 32, "%llu KB", (unsigned long long)(bytes >> 10));
    return out;
}

/* The most a program's file may reach when memory is plentiful: PC_OVER_X times its limit, within the total limit. */
static uint64_t over_limit(uint64_t max)
{
    const char *v = vkb_srv_env("VKBRIDGE_PCACHE_OVER_X");
    uint64_t x = v && *v ? strtoull(v, NULL, 10) : PC_OVER_X_DEFAULT;
    if (x < 1) x = 1;
    if (x > 16) x = 16;
    uint64_t total = total_limit(), ext = max * x;
    if (total && ext > total) ext = total;
    return ext < max ? max : ext;
}

/* Is there room to go over the limit: the memory free is over PC_OVER_FREE_X times it (unknown: no). */
static int over_ok(const vkb_pcache *p)
{
    uint64_t avail_kb = vkb_memavail_kb();
    return p->max_ext > p->max && avail_kb && avail_kb > (p->max >> 10) * PC_OVER_FREE_X;
}

/* Memory plentiful now: over the limit's PC_OVER_FREE_X rule, not low (vkb_mem_low), and at least twice the low line's
 * leave threshold (MemTotal/6, so a third of RAM) free (12 GB phones sit at 0.5-1.3 GB free in RE Village). */
static int plenty_now(const vkb_pcache *p)
{
    uint64_t avail = vkb_memavail_kb(), total = vkb_memtotal_mb();
    return over_ok(p) && !vkb_mem_low() && avail && total && avail >= (total << 10) / 3;
}

#define PC_DANGER_KB (512u << 10)

/* A program that ran short of memory here (MemAvailable under 512 MB during its session) is flagged for good in
 * <file>.danger: its cache never goes over its plain limit again (the phones that get killed see no change). */
static void danger_check(vkb_pcache *p)
{
    if (p->warm_role || p->memonly || __atomic_load_n(&p->danger, __ATOMIC_RELAXED)) return;
    uint64_t avail = vkb_memavail_kb();
    if (!avail || avail >= PC_DANGER_KB) return;
    __atomic_store_n(&p->danger, 1, __ATOMIC_RELAXED);
    char dp[540];
    snprintf(dp, sizeof(dp), "%s.danger", p->path);
    int fd = open(dp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        char line[96];
        int n = snprintf(line, sizeof(line), "%ld %llu KB free\n", (long)time(NULL), (unsigned long long)avail);
        if (write(fd, line, (size_t)n) != n) { /* the flag still holds for this session */ }
        close(fd);
    }
    VKB_INFO("device %u: memory ran short for %s (%llu KB free, under 512 MB): flagged, its pipeline cache never goes over its "
             "plain limit (%s)", p->t->id, p->path, (unsigned long long)avail, fd >= 0 ? "flag file written" : "flag file not written");
}

/* A cache that grows past its plain limit DURING a session: the limit goes to max_ext, as it does for a file over it at the
 * device's start, when the program never ran short here (danger) and memory is plentiful now or was at the device's start
 * (plenty_now). Before this only the start raised it, so a game whose working set passes the limit mid-session went full for
 * good when it found more than it built (the new-generation rule): RE Village on the S10+ (15922 listed, 8752 found, 8640
 * new; 193 MB over 180 MB at the castle load with 0.9 GB free, 4.7-5.3 GB free at its start) compiled the castle's ~1.7k new
 * pipelines again at every launch. The raise allocates nothing (the pipelines are in the driver's cache already; full only
 * stops writing them); the next start loads the bigger file only under over_ok, and pcachepark gives it back when memory is
 * low. 1: raised (said, with the rule). Called with save_lock held. */
static int raise_limit(vkb_pcache *p, uint64_t size)
{
    if (p->warm_role || p->max_ext <= p->max || size > p->max_ext) return 0;
    danger_check(p);
    if (__atomic_load_n(&p->danger, __ATOMIC_RELAXED)) return 0;
    int now = plenty_now(p);
    if (!now && !p->start_plenty) return 0;
    char a[32], b[32];
    VKB_INFO("device %u: pipeline cache %s grew to %llu KB this session, past its %s limit: limit raised to %s (%s; this game never "
             "ran short of memory here; %llu KB free now)", p->t->id, p->path, (unsigned long long)(size >> 10), limit_str(a, p->max),
             limit_str(b, p->max_ext), now ? "memory is plentiful now" : "by the start rule: memory was plentiful at the device's start",
             (unsigned long long)vkb_memavail_kb());
    p->max = p->max_ext;
    return 1;
}

static time_t mono_s(void);

/* <name> (in d) is a save's <file>.vkpc.<pid>[.<n>].tmp: removed when its process is gone, or when
 * it is older than PC_TMP_STALE_S (a pid may be in use again by now); not one this server is
 * writing (saves take far less than that). */
static void stale_tmp(DIR *d, const char *name, time_t wall)
{
    const char *at = strstr(name, ".vkpc.") + 6;
    long pid = strtol(at, NULL, 10);
    struct stat st;
    if (fstatat(dirfd(d), name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) return;
    int gone = pid > 0 && pid != (long)getpid() && kill((pid_t)pid, 0) != 0 && errno == ESRCH;
    if (!gone && wall - st.st_mtim.tv_sec < PC_TMP_STALE_S) return;
    if (unlinkat(dirfd(d), name, 0) == 0)
        VKB_INFO("pipeline cache %s/%s (%lld KB) removed: left by a save that did not finish", pc_dir, name, (long long)(st.st_size >> 10));
}

/* The .vkpc files over the total limit, oldest first, but never one a device has open (keep: one
 * more, by path); and the temporary files of saves that were killed. With pc_lock held. */
static void trim(const char *keep, int now)
{
    static time_t last;
    time_t t = mono_s();
    if (!pc_dir || (!now && last && t - last < PC_TRIM_PERIOD_S)) return;
    last = t;
    uint64_t base = total_limit(), free_mb = 0;
    int low = 0;
    uint64_t limit = storage_limit(base, &free_mb, &low);
    DIR *d = opendir(pc_dir);
    if (!d) return;
    pc_entry *e = NULL;
    size_t n = 0, cap = 0;
    uint64_t total = 0;
    time_t wall = time(NULL);
    for (struct dirent *de; (de = readdir(d));) {
        size_t len = strlen(de->d_name);
        if (len > 4 && !strcmp(de->d_name + len - 4, ".tmp") && strstr(de->d_name, ".vkpc.")) {
            stale_tmp(d, de->d_name, wall);
            continue;
        }
        if (len < 6 || len >= sizeof(e->name) || strcmp(de->d_name + len - 5, ".vkpc")) continue;
        struct stat st;
        if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            pc_entry *g = realloc(e, cap * sizeof(*e));
            if (!g) break;
            e = g;
        }
        memcpy(e[n].name, de->d_name, len + 1);
        e[n].size = st.st_size;
        e[n].mtime = st.st_mtim;
        e[n].cls = entry_class(de->d_name);
        total += (uint64_t)st.st_size;
        n++;
    }
    closedir(d);
    if (limit && total > limit) {
        qsort(e, n, sizeof(*e), entry_older);
        uint64_t freed = 0, kept_mb = 0;
        unsigned gone = 0, kept = 0;
        for (size_t i = 0; i < n && total - freed > limit; i++) {
            if (!low && e[i].cls == 2 && wall - e[i].mtime.tv_sec < (time_t)PC_RECENT_DAYS * 86400) {
                kept++, kept_mb += e[i].size >> 20; /* a game started recently: kept past the limit while storage is not low */
                continue;
            }
            char path[600];
            snprintf(path, sizeof(path), "%s/%s", pc_dir, e[i].name);
            int busy = keep && !strcmp(path, keep);
            for (vkb_pcache *p = pc_list; p && !busy; p = p->next) busy = !strcmp(p->path, path) || (p->ov_path[0] && !strcmp(p->ov_path, path));
            if (busy || unlink(path) != 0) continue;
            char kp[600];
            keys_path(path, kp, sizeof(kp));
            unlink(kp); /* its list (generations) */
            size_t pl = strlen(path);
            snprintf(kp, sizeof(kp), "%.*s.bound", (int)(pl > 5 ? pl - 5 : pl), path);
            unlink(kp); /* its bind history (server_lazypipe.c) */
            snprintf(kp, sizeof(kp), "%.*s.good", (int)(pl > 5 ? pl - 5 : pl), path);
            unlink(kp); /* its made-good set (server_lazypipe.c) */
            snprintf(kp, sizeof(kp), "%.*s.code", (int)(pl > 5 ? pl - 5 : pl), path);
            unlink(kp); /* its deferred creates' shader code (server_codefile.c) */
            freed += (uint64_t)e[i].size;
            gone++;
            VKB_INFO("pipeline cache %s (%lld KB) removed: the least recently used", path, (long long)(e[i].size >> 10));
        }
        VKB_INFO("pipeline caches: %llu MB in %zu files, over the %llu MB limit (VKBRIDGE_PCACHE_TOTAL_MB %llu MB%s, %llu MB free); "
                 "%u removed, %llu MB freed (Steam's pre-caching leftovers first, then system programs, games last); "
                 "%u game(s) started in the last %d days kept past the limit (%llu MB)%s",
                 (unsigned long long)(total >> 20), n, (unsigned long long)(limit >> 20), (unsigned long long)(base >> 20),
                 low ? ": storage is low" : " + a tenth of the free storage", (unsigned long long)free_mb, gone,
                 (unsigned long long)(freed >> 20), kept, PC_RECENT_DAYS, (unsigned long long)kept_mb,
                 low ? "" : " (storage is not low)");
    }
    free(e);
}

static vkb_pcache *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t ? t->pcache : NULL;
}

/* ------------------------------------------------------------------ pipeline keys and the file's list
 *
 * Generations. A cache's data is the driver's own format: single pipelines cannot be taken out of it, only whole caches
 * kept or replaced. Past the limit the file used to keep what it had for good, so a file full of pipelines the game no
 * longer makes kept out every one it does: a player log (POCO X8 Pro, Mali-G720 r49p1, Tomb Raider: Underworld 8140,
 * 0.5.6) loaded its 116711 KB file beside the 114 MB limit, built 2593 pipelines in 183 s at ~1 fps ("would be 123294 KB,
 * over the 114 MB limit ... pipelines compiled from now on are not saved"), and the next launch did the same. The file was
 * loaded in full ("116711 KB loaded ... mapped", "read and handed to the driver in 256.9 ms"), so neither the limit nor the
 * header cut it: the driver found nearly nothing in it (91 of the 2593 builds took under 10 ms). Why is not in that log;
 * the game's prefix was made by Valve's Proton 11.0-100 while it ran on DroidDeck-Proton 11-11.11 since 11-03, and another
 * DXVK writes other SPIR-V, which a driver's cache does not match.
 *
 * So each pipeline made through the program's cache gets a key: a hash of what the driver compiles from (each stage's
 * code as it reaches the driver, entry point, specialization, and the fixed-function state; not the render pass's or
 * layout's handles, which differ between runs), and each save writes beside the file <name>.keys, the keys it holds, its
 * generation and the file's identity (device, inode, size). A start whose file has a list knows which pipelines are in
 * it: found ones are built with the cache as before, new ones go into a cache of their own (rc), folded into the program's
 * cache at a save when both fit the limit together. When they do not, the session's counts decide: more new than found,
 * and at least VKBRIDGE_PCACHE_GEN_MIN (16) new, and the file was loaded: a new generation starts, rc becomes the program's
 * cache and replaces the file at the next save (within the limit, as before), the old one stays in memory for this session
 * only (what it holds is still found until the device goes; next time those are built once more and kept). Otherwise the
 * file keeps what it has, as before. A file with no list (saved by an older build, or holding Steam's pre-caching or
 * another file's pipelines of unknown keys) is used as before; when it goes over the limit, how long builds took decides
 * instead (a build of VKBRIDGE_PCACHE_SLOW_MS, 20 ms, or more is taken as a compile, under it as found): more compiles than
 * finds starts a new generation the same way, from an empty cache. Another process of the program that loaded the
 * previous generation follows the newer one at its next save, so its last save does not bring the old file back.
 * Each save's line and the device's end say what was listed, found and new. VKBRIDGE_PCACHE_GEN=0: off (as before; the
 * counts are still said).
 */
#define PC_GEN_MIN_DEFAULT 16u
#define PC_SLOW_MS_DEFAULT 20.0
#define PC_KEYS_MAGIC "VKBKEYS1"
#define PC_KEYS_PARTIAL 1u
#define PC_MM_DEAD (~(uint64_t)0)
#define PC_FNV_OFF 0xcbf29ce484222325ull

typedef struct pc_keyhdr {
    char magic[8];
    uint32_t version, flags;
    uint64_t gen;
    uint64_t dev, ino;
    int64_t size;
    uint64_t n;
} pc_keyhdr;

static uint64_t kmix(uint64_t h, const void *data, size_t n)
{
    const uint8_t *b = data;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static uint64_t kval(uint64_t h, uint64_t v) { return kmix(h, &v, sizeof(v)); }

static size_t ks_slot(uint64_t k, size_t cap) { return (size_t)((k ^ k >> 29) * 0x9E3779B97F4A7C15ull >> 7) & (cap - 1); }

static int ks_has(const pc_keyset *s, uint64_t k)
{
    if (!s->cap || !k) return 0;
    for (size_t i = ks_slot(k, s->cap);; i = (i + 1) & (s->cap - 1)) {
        if (s->k[i] == k) return 1;
        if (!s->k[i]) return 0;
    }
}

/* 1: added, 0: there already (or no memory: then it is not counted, nothing else changes) */
static int ks_add(pc_keyset *s, uint64_t k)
{
    if (!k) return 0;
    if ((s->n + 1) * 2 > s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 1024;
        uint64_t *nk = calloc(cap, sizeof(*nk));
        if (!nk) return 0;
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->k[i]) continue;
            size_t j = ks_slot(s->k[i], cap);
            while (nk[j]) j = (j + 1) & (cap - 1);
            nk[j] = s->k[i];
        }
        free(s->k);
        s->k = nk;
        s->cap = cap;
    }
    size_t i = ks_slot(k, s->cap);
    for (; s->k[i]; i = (i + 1) & (s->cap - 1))
        if (s->k[i] == k) return 0;
    s->k[i] = k;
    s->n++;
    return 1;
}

static void ks_free(pc_keyset *s)
{
    free(s->k);
    memset(s, 0, sizeof(*s));
}

static void ks_take(pc_keyset *dst, const pc_keyset *src)
{
    for (size_t i = 0; i < src->cap; i++)
        if (src->k[i]) ks_add(dst, src->k[i]);
}

static uint64_t mm_get(const pc_modmap *m, uint64_t h)
{
    if (!m->cap || !h || h == PC_MM_DEAD) return 0;
    for (size_t i = ks_slot(h, m->cap);; i = (i + 1) & (m->cap - 1)) {
        if (m->h[i] == h) return m->v[i];
        if (!m->h[i]) return 0;
    }
}

static void mm_put(pc_modmap *m, uint64_t h, uint64_t v)
{
    if (!h || h == PC_MM_DEAD) return;
    if ((m->n + 1) * 2 > m->cap) {
        size_t live = 0;
        for (size_t i = 0; i < m->cap; i++) live += m->h[i] && m->h[i] != PC_MM_DEAD;
        size_t cap = m->cap ? m->cap : 1024;
        while ((live + 1) * 2 > cap / 2) cap *= 2; /* room for half again as many before the next rebuild */
        uint64_t *nh = calloc(cap, sizeof(*nh)), *nv = calloc(cap, sizeof(*nv));
        if (!nh || !nv) {
            free(nh);
            free(nv);
            return;
        }
        for (size_t i = 0; i < m->cap; i++) {
            if (!m->h[i] || m->h[i] == PC_MM_DEAD) continue;
            size_t j = ks_slot(m->h[i], cap);
            while (nh[j]) j = (j + 1) & (cap - 1);
            nh[j] = m->h[i];
            nv[j] = m->v[i];
        }
        free(m->h);
        free(m->v);
        m->h = nh;
        m->v = nv;
        m->cap = cap;
        m->n = live;
    }
    size_t i = ks_slot(h, m->cap);
    for (; m->h[i] && m->h[i] != PC_MM_DEAD; i = (i + 1) & (m->cap - 1))
        if (m->h[i] == h) {
            m->v[i] = v;
            return;
        }
    if (!m->h[i]) m->n++;
    m->h[i] = h;
    m->v[i] = v;
}

static void mm_del(pc_modmap *m, uint64_t h)
{
    if (!m->cap || !h || h == PC_MM_DEAD) return;
    for (size_t i = ks_slot(h, m->cap);; i = (i + 1) & (m->cap - 1)) {
        if (m->h[i] == h) {
            m->h[i] = PC_MM_DEAD;
            return;
        }
        if (!m->h[i]) return;
    }
}

/* The key of one stage (0: its code is not known here, e.g. a module made beneath this layer). */
static uint64_t key_stage(vkb_pcache *p, uint64_t h, const VkPipelineShaderStageCreateInfo *s)
{
    uint64_t code = 0;
    h = kval(h, s->flags);
    h = kval(h, s->stage);
    if (s->module) {
        pthread_mutex_lock(&p->klock);
        code = mm_get(&p->mods, (uint64_t)(uintptr_t)s->module);
        pthread_mutex_unlock(&p->klock);
    }
    for (const VkBaseInStructure *b = s->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO && !s->module) {
            const VkShaderModuleCreateInfo *m = (const VkShaderModuleCreateInfo *)b;
            if (m->pCode && m->codeSize) code = kmix(PC_FNV_OFF, m->pCode, m->codeSize) | 1;
        } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT && !s->module) {
            const VkPipelineShaderStageModuleIdentifierCreateInfoEXT *m = (const VkPipelineShaderStageModuleIdentifierCreateInfoEXT *)b;
            if (m->pIdentifier && m->identifierSize) code = kmix(PC_FNV_OFF ^ 1, m->pIdentifier, m->identifierSize) | 1;
        } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO) {
            h = kval(h, ((const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *)b)->requiredSubgroupSize);
        }
    }
    if (!code) return 0;
    h = kval(h, code);
    if (s->pName) h = kmix(h, s->pName, strlen(s->pName) + 1);
    const VkSpecializationInfo *si = s->pSpecializationInfo;
    if (si) {
        h = kval(h, si->mapEntryCount);
        if (si->pMapEntries)
            for (uint32_t i = 0; i < si->mapEntryCount; i++) {
                h = kval(h, si->pMapEntries[i].constantID);
                h = kval(h, si->pMapEntries[i].offset);
                h = kval(h, si->pMapEntries[i].size);
            }
        h = kval(h, si->dataSize);
        if (si->pData && si->dataSize) h = kmix(h, si->pData, si->dataSize);
    }
    return h;
}

/* Struct bytes from a field to the end of another (no trailing padding). */
#define KSPAN(h, ptr, first, last) kmix((h), &(ptr)->first, offsetof(__typeof__(*(ptr)), last) + sizeof((ptr)->last) - offsetof(__typeof__(*(ptr)), first))

static uint64_t key_gfx(vkb_pcache *p, const VkGraphicsPipelineCreateInfo *ci)
{
    uint64_t h = kval(PC_FNV_OFF, 0x676678u);
    h = kval(h, ci->flags);
    h = kval(h, ci->stageCount);
    for (uint32_t i = 0; ci->pStages && i < ci->stageCount; i++)
        if (!(h = key_stage(p, h, &ci->pStages[i]))) return 0;
    const VkPipelineVertexInputStateCreateInfo *vi = ci->pVertexInputState;
    if (vi) {
        h = kval(h, vi->vertexBindingDescriptionCount);
        for (uint32_t i = 0; vi->pVertexBindingDescriptions && i < vi->vertexBindingDescriptionCount; i++)
            h = kmix(h, &vi->pVertexBindingDescriptions[i], sizeof(VkVertexInputBindingDescription));
        h = kval(h, vi->vertexAttributeDescriptionCount);
        for (uint32_t i = 0; vi->pVertexAttributeDescriptions && i < vi->vertexAttributeDescriptionCount; i++)
            h = kmix(h, &vi->pVertexAttributeDescriptions[i], sizeof(VkVertexInputAttributeDescription));
    }
    if (ci->pInputAssemblyState) h = KSPAN(h, ci->pInputAssemblyState, flags, primitiveRestartEnable);
    if (ci->pTessellationState) h = kval(h, ci->pTessellationState->patchControlPoints);
    if (ci->pViewportState) h = kval(h, (uint64_t)ci->pViewportState->viewportCount << 32 | ci->pViewportState->scissorCount);
    if (ci->pRasterizationState) h = KSPAN(h, ci->pRasterizationState, flags, lineWidth);
    const VkPipelineMultisampleStateCreateInfo *ms = ci->pMultisampleState;
    if (ms) {
        h = KSPAN(h, ms, flags, minSampleShading);
        h = kval(h, ms->pSampleMask ? ms->pSampleMask[0] : ~0u);
        h = KSPAN(h, ms, alphaToCoverageEnable, alphaToOneEnable);
    }
    if (ci->pDepthStencilState) h = KSPAN(h, ci->pDepthStencilState, flags, maxDepthBounds);
    const VkPipelineColorBlendStateCreateInfo *cb = ci->pColorBlendState;
    if (cb) {
        h = KSPAN(h, cb, flags, attachmentCount);
        for (uint32_t i = 0; cb->pAttachments && i < cb->attachmentCount; i++)
            h = kmix(h, &cb->pAttachments[i], sizeof(VkPipelineColorBlendAttachmentState));
        h = kmix(h, cb->blendConstants, sizeof(cb->blendConstants));
    }
    const VkPipelineDynamicStateCreateInfo *ds = ci->pDynamicState;
    if (ds && ds->pDynamicStates) h = kmix(h, ds->pDynamicStates, ds->dynamicStateCount * sizeof(*ds->pDynamicStates));
    h = kval(h, (uint64_t)ci->subpass << 1 | (ci->renderPass != VK_NULL_HANDLE));
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
            const VkPipelineRenderingCreateInfo *r = (const VkPipelineRenderingCreateInfo *)b;
            h = kval(h, r->viewMask);
            h = kval(h, r->colorAttachmentCount);
            if (r->pColorAttachmentFormats) h = kmix(h, r->pColorAttachmentFormats, r->colorAttachmentCount * sizeof(VkFormat));
            h = kval(h, (uint64_t)r->depthAttachmentFormat << 32 | r->stencilAttachmentFormat);
        } else if (b->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) {
            h = kval(h, ((const VkGraphicsPipelineLibraryCreateInfoEXT *)b)->flags);
        } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
            if (((const VkPipelineLibraryCreateInfoKHR *)b)->libraryCount) return 0; /* a link of libraries: not keyed */
        } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR) {
            h = kval(h, ((const VkPipelineCreateFlags2CreateInfoKHR *)b)->flags);
        }
    }
    return h ? h : 1;
}

static uint64_t key_comp(vkb_pcache *p, const VkComputePipelineCreateInfo *ci)
{
    uint64_t h = kval(PC_FNV_OFF, 0x636f6du);
    h = kval(h, ci->flags);
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR)
            h = kval(h, ((const VkPipelineCreateFlags2CreateInfoKHR *)b)->flags);
    if (!(h = key_stage(p, h, &ci->stage))) return 0;
    return h ? h : 1;
}

/* <name>.keys beside <name>.vkpc */
static void keys_path(const char *vkpc, char *out, size_t cap)
{
    size_t n = strlen(vkpc);
    if (n > 5 && !strcmp(vkpc + n - 5, ".vkpc")) snprintf(out, cap, "%.*s.keys", (int)(n - 5), vkpc);
    else snprintf(out, cap, "%s.keys", vkpc);
}

/* The list beside the file: 1 when it is the file's as id says (device, inode, size), its keys added into `into` (NULL: the
 * header only); 0 otherwise (none, another file's, cut short). */
static int keys_read(const char *vkpc, const pc_ident *id, pc_keyhdr *hdr, pc_keyset *into)
{
    char path[600];
    keys_path(vkpc, path, sizeof(path));
    memset(hdr, 0, sizeof(*hdr));
    if (!id || !id->valid) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int ok = 0;
    struct stat st;
    if (pread(fd, hdr, sizeof(*hdr), 0) == (ssize_t)sizeof(*hdr) && !memcmp(hdr->magic, PC_KEYS_MAGIC, 8) && hdr->version == 1 &&
        hdr->dev == (uint64_t)id->dev && hdr->ino == (uint64_t)id->ino && hdr->size == (int64_t)id->size && fstat(fd, &st) == 0 &&
        (uint64_t)st.st_size == sizeof(*hdr) + hdr->n * sizeof(uint64_t)) {
        ok = 1;
        if (into && hdr->n) {
            uint64_t buf[512];
            for (uint64_t done = 0; ok && done < hdr->n;) {
                size_t want = hdr->n - done < 512 ? (size_t)(hdr->n - done) : 512;
                if (pread(fd, buf, want * sizeof(uint64_t), (off_t)(sizeof(*hdr) + done * sizeof(uint64_t))) != (ssize_t)(want * sizeof(uint64_t))) {
                    ok = 0;
                    break;
                }
                for (size_t i = 0; i < want; i++) ks_add(into, buf[i]);
                done += want;
            }
        }
    }
    close(fd);
    if (!ok) memset(hdr, 0, sizeof(*hdr));
    return ok;
}

/* The list for the file as just written (id): the keys of a, of b not in a, and of c in neither (b, c may be NULL). Failures are
 * quiet: no list (or a stale one, which no longer matches the file) only means the next start counts nothing and decides by
 * build times. */
static void keys_write(const char *vkpc, const pc_ident *id, uint64_t gen, uint32_t flags, const pc_keyset *a, const pc_keyset *b,
                       const pc_keyset *c)
{
    char path[600], tmp[640];
    keys_path(vkpc, path, sizeof(path));
    if (!id || !id->valid) {
        unlink(path);
        return;
    }
    /* <file>.vkpc.<pid>.<n>.keys.tmp: a killed write's goes as a killed save's .tmp does (trim) */
    snprintf(tmp, sizeof(tmp), "%s.%d.%u.keys.tmp", vkpc, (int)getpid(), __atomic_add_fetch(&tmp_seq, 1, __ATOMIC_RELAXED));
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    uint64_t n = 0;
    size_t cap = 512, k = 0;
    uint64_t buf[512];
    int e = 0;
    pc_keyhdr hdr = {{0}, 1, flags, gen, (uint64_t)id->dev, (uint64_t)id->ino, (int64_t)id->size, 0};
    memcpy(hdr.magic, PC_KEYS_MAGIC, 8);
    if (pwrite(fd, &hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr)) e = 1;
    const pc_keyset *sets[3] = {a, b, c};
    for (int si = 0; si < 3 && !e; si++) {
        const pc_keyset *s = sets[si];
        for (size_t i = 0; s && i < s->cap && !e; i++) {
            if (!s->k[i] || (si >= 1 && a && ks_has(a, s->k[i])) || (si == 2 && b && ks_has(b, s->k[i]))) continue;
            buf[k++] = s->k[i];
            if (k == cap) {
                if (pwrite(fd, buf, k * sizeof(uint64_t), (off_t)(sizeof(hdr) + n * sizeof(uint64_t))) != (ssize_t)(k * sizeof(uint64_t))) e = 1;
                n += k;
                k = 0;
            }
        }
    }
    if (!e && k && pwrite(fd, buf, k * sizeof(uint64_t), (off_t)(sizeof(hdr) + n * sizeof(uint64_t))) != (ssize_t)(k * sizeof(uint64_t))) e = 1;
    n += k;
    hdr.n = n;
    if (!e && pwrite(fd, &hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr)) e = 1;
    if (close(fd) != 0) e = 1;
    if (e || rename(tmp, path) != 0) {
        unlink(tmp);
        unlink(path); /* a stale list must not stand for the new file (it would not match it anyway) */
    }
}

/* VKBRIDGE_PCACHE_GEN_MIN / _SLOW_MS */
static unsigned gen_min(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_PCACHE_GEN_MIN");
    return v && *v ? (unsigned)strtoul(v, NULL, 10) : PC_GEN_MIN_DEFAULT;
}

static double slow_ms(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_PCACHE_SLOW_MS");
    return v && *v ? strtod(v, NULL) : PC_SLOW_MS_DEFAULT;
}

/* This session's counts for a line: ", this session: L listed at the start, H of them found, N new" (listed) or
 * ", this session: B built, F of them in under X ms" (no list). */
static const char *counts_str(vkb_pcache *p, char *out, size_t cap)
{
    pthread_mutex_lock(&p->klock);
    char warm[64] = "";
    if (p->n_warm) snprintf(warm, sizeof(warm), " (+%llu made ahead by the recipe)", (unsigned long long)p->n_warm);
    if (p->listed || p->gens)
    {
        char hs[96] = ""; /* only when some: the line as before otherwise */
        if (p->n_hit_slow) snprintf(hs, sizeof(hs), ", %llu found ones built slowly (the driver compiled them)", (unsigned long long)p->n_hit_slow);
        snprintf(out, cap, "this session: %llu listed at the start, %llu of them found, %llu new%s%s", (unsigned long long)p->at_load,
                 (unsigned long long)p->n_hit, (unsigned long long)p->n_new, hs, warm);
    }
    else
        snprintf(out, cap, "this session: %llu built, %llu of them in under %.0f ms (no list of the file's pipelines)",
                 (unsigned long long)(p->n_slow + p->n_fast), (unsigned long long)p->n_fast, slow_ms());
    pthread_mutex_unlock(&p->klock);
    return out;
}

/* The header every pipeline cache starts with (VkPipelineCacheHeaderVersionOne). */
static int header_for(const VkPhysicalDeviceProperties *p, const uint8_t *data, size_t size)
{
    VkPipelineCacheHeaderVersionOne h;
    if (size < sizeof(h)) return 0;
    memcpy(&h, data, sizeof(h));
    const VkPhysicalDeviceProperties props = *p;
    return h.headerSize >= sizeof(h) && h.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           h.vendorID == props.vendorID && h.deviceID == props.deviceID &&
           !memcmp(h.pipelineCacheUUID, props.pipelineCacheUUID, VK_UUID_SIZE);
}

static int header_ok(const vkb_srv_table *t, const uint8_t *data, size_t size)
{
    VkPhysicalDeviceProperties props;
    t->real.vkGetPhysicalDeviceProperties(t->physical, &props);
    return header_for(&props, data, size);
}

static void ident_of(const struct stat *st, pc_ident *id)
{
    id->dev = st->st_dev;
    id->ino = st->st_ino;
    id->size = st->st_size;
    id->mtime = st->st_mtim;
    id->valid = 1;
}

static int ident_stat(const char *path, pc_ident *id)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        memset(id, 0, sizeof(*id));
        return 0;
    }
    ident_of(&st, id);
    return 1;
}

/* The same file content for the park: every save replaces the file (temporary file + rename = a new inode), so device, inode
 * and size say it; the time is left out because each device start of the program touches it for the trim (utimensat), and
 * RE Village opens several devices on its file (test77pr C2: device 51 was never parked after device 52 started). */
static int ident_same_content(const pc_ident *a, const pc_ident *b)
{
    return a->valid && b->valid && a->dev == b->dev && a->ino == b->ino && a->size == b->size;
}

static int ident_eq(const pc_ident *a, const pc_ident *b)
{
    return a->valid && b->valid && a->dev == b->dev && a->ino == b->ino && a->size == b->size &&
           a->mtime.tv_sec == b->mtime.tv_sec && a->mtime.tv_nsec == b->mtime.tv_nsec;
}

/* A file's data for the driver: read into the heap, or mapped read-only. A mapping is no heap (a
 * file read into a buffer is that much more memory while the driver makes its copy), but a page
 * that cannot be read (an I/O error, a file cut short under us, storage that goes away: FUSE,
 * sdcardfs, a network or removable file system) is a SIGBUS in whatever touches it, here the
 * driver, which no handler can safely leave. So only big files are mapped, and only on local
 * file systems that do not compress the file; everything else is read, and a read error starts
 * empty. Files are only ever replaced by a rename, never truncated, so a mapping of ours stays
 * valid. VKBRIDGE_PCACHE_MMAP=0 never maps (saves too); =all maps any size where it may. */
#define PC_MAP_MIN ((size_t)16 << 20)

typedef struct pc_map {
    uint8_t *data; /* NULL: missing, empty, over the limit or unreadable */
    size_t size;
    off_t over;    /* > 0: the file's size, over the limit (not loaded) */
    int mapped;    /* data is a mapping (else the heap) */
} pc_map;

/* Local storage where a mapped page is not expected to fail. VKBRIDGE_PCACHE_FAKE_FS=fuse: the
 * host test's stand-in for /sdcard. */
static int fs_local(int fd)
{
    const char *fake = vkb_srv_env_global("VKBRIDGE_PCACHE_FAKE_FS");
    if (fake && *fake) return 0;
    struct statfs sf;
    if (fstatfs(fd, &sf) != 0) return 0;
    switch ((unsigned long)sf.f_type) {
    case 0xEF53UL:     /* ext2/3/4 */
    case 0xF2F52010UL: /* f2fs */
    case 0x01021994UL: /* tmpfs */
    case 0x9123683EUL: /* btrfs */
    case 0x58465342UL: /* xfs */
        break;
    default:
        return 0;
    }
    int flags = 0;
    /* f2fs and btrfs compression: blocks are not reserved, a full storage is a SIGBUS on write */
    if (ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0 && (flags & FS_COMPR_FL)) return 0;
    return 1;
}

/* Whether n bytes of fd are mapped rather than read or written through the heap. */
static int map_ok(int fd, size_t n)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_PCACHE_MMAP");
    if (v && !strcmp(v, "0")) return 0;
    if (n < PC_MAP_MIN && !(v && !strcmp(v, "all"))) return 0;
    return fs_local(fd);
}

static pc_map map_file(const char *path, uint64_t limit, pc_ident *id)
{
    pc_map m = {NULL, 0, 0, 0};
    if (id) memset(id, 0, sizeof(*id));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return m;
    struct stat st;
    if (fstat(fd, &st) == 0) {
        if (id) ident_of(&st, id);
        size_t n = (size_t)st.st_size;
        if (st.st_size > 0 && (uint64_t)st.st_size > limit) {
            m.over = st.st_size;
        } else if (st.st_size > 0 && map_ok(fd, n)) {
            void *a = mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0);
            if (a != MAP_FAILED) {
                m.data = a;
                m.size = n;
                m.mapped = 1;
            }
        }
        if (st.st_size > 0 && !m.over && !m.data) {
            uint8_t *b = malloc(n);
            size_t got = 0;
            int e = b ? 0 : ENOMEM;
            while (!e && got < n) {
                ssize_t r = pread(fd, b + got, n - got, (off_t)got);
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) e = r < 0 ? errno : EIO; /* cut short under us */
                else got += (size_t)r;
            }
            if (e) {
                VKB_WARN("pipeline cache %s could not be read (%s): starting without it", path, strerror(e));
                free(b);
            } else {
                m.data = b;
                m.size = n;
            }
        }
    }
    close(fd);
    return m;
}

static void unmap_file(pc_map *m)
{
    if (m->data && m->mapped) munmap(m->data, m->size);
    else free(m->data);
    m->data = NULL;
    m->size = 0;
    m->mapped = 0;
}

/* The cache's data written to path: next to it and renamed over it, so a kill mid-write loses
 * nothing; for a big cache on local storage (map_ok) straight from the driver into the file's
 * pages (its blocks reserved first, so a full storage is an error here and not a SIGBUS in the
 * driver), else through the heap, as where the file system cannot reserve blocks.
 * 0; 1: over limit (*size: how big); -1 with errno. */
static int save_to(const vkb_dispatch *r, VkDevice d, VkPipelineCache c, const char *path, uint64_t limit, size_t *size)
{
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.%d.%u.tmp", path, (int)getpid(), __atomic_add_fetch(&tmp_seq, 1, __ATOMIC_RELAXED));
    for (int tries = 0; tries < 3; tries++) {
        size_t n = 0;
        *size = 0;
        if (r->vkGetPipelineCacheData(d, c, &n, NULL) != VK_SUCCESS || !n) {
            errno = EIO;
            return -1;
        }
        *size = n;
        if (n > limit) return 1;
        /* Room for what other threads compile into it meanwhile (the background compiler does,
         * all the time): the file is cut to what was written. */
        n += n / 16 + 4096;
        int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0 && errno == ENOENT && vkb_cache_dir_ensure()) fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return -1;
        int e = 0;
        size_t got = n;
        VkResult vr = VK_ERROR_UNKNOWN;
        uint8_t *heap = NULL;
        void *map = MAP_FAILED;
        int use_map = map_ok(fd, n);
        if (use_map && fallocate(fd, 0, 0, (off_t)n) == 0) {
            map = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (map == MAP_FAILED) e = errno;
            else vr = r->vkGetPipelineCacheData(d, c, &got, map); /* the fsync below writes the pages */
        } else if (use_map && (errno == ENOSPC || errno == EDQUOT || errno == EIO)) {
            e = errno;
        } else if (!(heap = malloc(n))) {
            e = ENOMEM;
        } else if ((vr = r->vkGetPipelineCacheData(d, c, &got, heap)) == VK_SUCCESS) {
            for (size_t done = 0; !e && done < got;) {
                ssize_t w = write(fd, heap + done, got - done);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) e = w < 0 ? errno : EIO;
                else done += (size_t)w;
            }
        }
        if (map != MAP_FAILED) munmap(map, n);
        free(heap);
        if (!e && vr == VK_SUCCESS) {
            if (got < n && ftruncate(fd, (off_t)got) != 0) e = errno;
            if (!e && fsync(fd) != 0) e = errno;
        }
        if (close(fd) != 0 && !e) e = errno;
        if (!e && vr == VK_SUCCESS && got > limit) { /* it grew past the limit into the margin */
            unlink(tmp);
            *size = got;
            return 1;
        }
        if (!e && vr == VK_SUCCESS) {
            if (rename(tmp, path) == 0) {
                *size = got;
                return 0;
            }
            e = errno;
        }
        unlink(tmp);
        if (!e && vr == VK_INCOMPLETE) continue; /* it grew between the two calls */
        errno = e ? e : EIO;
        return -1;
    }
    errno = EAGAIN; /* it kept growing faster than it was written: the next save tries again */
    return -1;
}

/* A driver cache made from a file's data (VK_NULL_HANDLE: not this GPU's, or refused). */
static VkPipelineCache cache_from(vkb_srv_table *t, const uint8_t *data, size_t size)
{
    if (!data || !header_ok(t, data, size)) return VK_NULL_HANDLE;
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, size, data};
    VkPipelineCache c = VK_NULL_HANDLE;
    if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &c) != VK_SUCCESS) c = VK_NULL_HANDLE;
    return c;
}

/* merged: only ours with what another process saved is over (ours alone is not, but saving it
 * would drop theirs). */
static void warn_full(vkb_pcache *p, size_t size, int merged)
{
    if (p->full_warned) return;
    p->full_warned = 1;
    char lim[32], beside[64] = "";
    if (p->warm_role) snprintf(beside, sizeof(beside), " (beside the game's own %llu KB)", (unsigned long long)(p->beside >> 10));
    VKB_WARN("device %u: pipeline cache %s would be %zu KB%s, over the %s limit for one program%s (VKBRIDGE_PCACHE_MAX_MB): the file "
             "keeps what it has, pipelines compiled from now on are not saved (they stay in the driver's memory until the device goes%s)",
             p->t->id, p->path, size >> 10, merged ? " with what another process saved" : "", limit_str(lim, p->max), beside,
             merged ? "" : "; the app's own caches are no longer copied into this one, and once it is half the limit over it, it goes back to what the file holds");
    char cs[200];
    VKB_INFO("device %u: pipeline cache %s full: %s", p->t->id, p->path, counts_str(p, cs, sizeof(cs)));
}

/* A file over the limit (a lower limit than when it was saved) is not loaded, and the next save
 * replaces it: said, not done silently. */
static void warn_over(vkb_pcache *p, const char *path, off_t size)
{
    if (p->over_warned) return;
    p->over_warned = 1;
    char lim[32];
    VKB_WARN("device %u: %s is %lld KB, over the %s limit for one program (VKBRIDGE_PCACHE_MAX_MB): not loaded, and the next save replaces it", p->t->id, path,
             (long long)(size >> 10), limit_str(lim, p->max));
}

static int frozen(const vkb_pcache *p);

/* The size of an empty cache's data (a header) on this device; (size_t)-1 when it cannot be read */
static size_t empty_header(vkb_srv_table *t)
{
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
    VkPipelineCache c = VK_NULL_HANDLE;
    size_t n = (size_t)-1;
    if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &c) != VK_SUCCESS) return n;
    if (t->real.vkGetPipelineCacheData(t->device, c, &n, NULL) != VK_SUCCESS) n = (size_t)-1;
    t->real.vkDestroyPipelineCache(t->device, c, NULL);
    return n;
}

/* VKBRIDGE_TEST_PCACHE_OLDLIST=1 (host tests): app-cache merges leave the list complete, as builds before this fix saved it */
static int oldlist_imitated(void)
{
#ifdef __ANDROID__
    return 0; /* host tests only */
#endif
    static int on = -1;
    if (__atomic_load_n(&on, __ATOMIC_RELAXED) < 0) {
        const char *e = vkb_srv_env("VKBRIDGE_TEST_PCACHE_OLDLIST");
        __atomic_store_n(&on, e && !strcmp(e, "1"), __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&on, __ATOMIC_RELAXED);
}

/* Before an app's own cache (not made empty) is merged into ours: 1 when it holds pipelines (more than an empty cache's
 * header). Those have no keys here: once merged, the list no longer names all of ours (see "a list naming none"). */
static int app_unkeyed(vkb_pcache *p, VkPipelineCache c)
{
    size_t n = 0;
    return !oldlist_imitated() && p->t->real.vkGetPipelineCacheData(p->t->device, c, &n, NULL) == VK_SUCCESS && n > p->empty_size;
}

/* Merges the app's caches into ours: all of them (the device is going) or those compiled into
 * since the last time, but never the externally synchronized ones (see the top). */
static int merge_apps(vkb_pcache *p, int all)
{
    vkb_srv_table *t = p->t;
    int n = 0;
    /* Past the limit nothing of ours is saved again, and a merge only grows ours by a copy of what
     * the app's cache already holds in the driver: Detroit: Become Human (a player log) compiled
     * into its own caches for 17 minutes and ours grew to 598 MB beside a 179 MB limit, part of the
     * server heap growing by ~110 MB a minute until it aborted. */
    if (__atomic_load_n(&p->full, __ATOMIC_RELAXED) || frozen(p)) return 0;
    pthread_mutex_lock(&p->alock);
    for (pc_app *a = p->apps; a; a = a->next) {
        if (a->extsync || (!all && !a->used)) continue;
        a->used = 0;
        int unkeyed = !a->route && app_unkeyed(p, a->cache);
        pthread_rwlock_wrlock(&p->use);
        if (t->real.vkMergePipelineCaches(t->device, p->cache, 1, &a->cache) == VK_SUCCESS) {
            n++;
            if (unkeyed) __atomic_store_n(&p->apps_in, 1, __ATOMIC_RELAXED);
        }
        pthread_rwlock_unlock(&p->use);
    }
    pthread_mutex_unlock(&p->alock);
    return n;
}

/* Steam's pre-caching files of one kind: <base>.vkpc (one file for every replay process, as builds before
 * 0.5.6 wrote it) and <base>.<pid>.vkpc (one per replay device, see save_warm). Their paths into out (cap
 * of them, NULL: only counted), all of their sizes added into *bytes but that of skip (a path; NULL: none).
 * Returns how many there are. */
static int warm_files(const char *base, char (*out)[512], int cap, const char *skip, uint64_t *bytes)
{
    const char *slash = strrchr(base, '/');
    if (!slash || !pc_dir) return 0;
    const char *stem = slash + 1;
    size_t ns = strlen(stem);
    DIR *d = opendir(pc_dir);
    if (!d) return 0;
    int n = 0;
    for (struct dirent *de; (de = readdir(d));) {
        const char *nm = de->d_name;
        size_t len = strlen(nm);
        if (len < ns + 5 || strncmp(nm, stem, ns) || strcmp(nm + len - 5, ".vkpc")) continue;
        const char *mid = nm + ns, *end = nm + len - 5;
        if (mid != end) { /* .<digits> */
            if (*mid != '.' || mid + 1 == end) continue;
            const char *c = mid + 1;
            while (c < end && *c >= '0' && *c <= '9') c++;
            if (c != end) continue;
        }
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", pc_dir, nm);
        if (skip && !strcmp(path, skip)) continue;
        struct stat st;
        if (fstatat(dirfd(d), nm, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) continue;
        if (bytes) *bytes += (uint64_t)st.st_size;
        if (out && n < cap) snprintf(out[n], sizeof(out[0]), "%s", path);
        n++;
    }
    closedir(d);
    return n;
}

/* The list of what the warm files waiting for a game's start hold (server_recipe_layer.c, '<base>.<fp>.rcpdone') counts only while
 * exactly these files are there: a hash of their names, sizes and times, whatever the order (0: none). base: vkb_pcache_warm_base's. */
static uint64_t warm_file_hash(const char *path, off_t size, struct timespec mt)
{
    uint64_t h = 0xcbf29ce484222325ull, v[3] = {(uint64_t)size, (uint64_t)mt.tv_sec, (uint64_t)mt.tv_nsec};
    for (const char *c = path; *c; c++) h = (h ^ (uint8_t)*c) * 0x100000001b3ull;
    for (int k = 0; k < 3; k++) h = (h ^ v[k]) * 0x9e3779b97f4a7c15ull, h ^= h >> 29;
    return h;
}

uint64_t vkb_pcache_warm_files_hash(const char *base)
{
    char (*wl)[512] = malloc(PC_WARM_FILES * sizeof(*wl));
    int n = wl ? warm_files(base, wl, PC_WARM_FILES, NULL, NULL) : 0;
    uint64_t sum = 0;
    if (n > PC_WARM_FILES) n = 0; /* more than the game takes in at once: no list */
    for (int i = 0; i < n; i++) {
        struct stat st;
        if (stat(wl[i], &st) != 0) {
            n = 0;
            break;
        }
        sum += warm_file_hash(wl[i], st.st_size, st.st_mtim);
    }
    free(wl);
    return n > 0 ? (sum ? sum : 1) : 0;
}

/* a warm replay's device (no game): the start of its files' names, else NULL */
const char *vkb_pcache_warm_base(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    return p && p->warm_role && p->warm_game ? p->warm_base : NULL;
}

/* the game's own saved cache beside a warm replay's files (base: vkb_pcache_warm_base's, '<...><game key>.warm'): its path, 0 when there is none */
int vkb_pcache_warm_game_file(const char *base, char *out, size_t cap)
{
    size_t n = strlen(base);
    struct stat st;
    if (n < 6 || strcmp(base + n - 5, ".warm")) return 0;
    snprintf(out, cap, "%.*s.vkpc", (int)(n - 5), base);
    return stat(out, &st) == 0 && st.st_size > 0;
}

/* a game's device: the hash (as vkb_pcache_warm_files_hash) of the server's own warm files it took in at its start, their base; 0: none */
uint64_t vkb_pcache_took_warm(vkb_srv_table *t, char *base, size_t cap)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    size_t n = p && !p->warm_role ? strlen(p->path) : 0;
    if (n < 6 || !p->took_hash) return 0;
    snprintf(base, cap, "%.*s.warm", (int)(n - 5), p->path);
    return p->took_hash;
}

/* 1: the last warm replay's device that ended has everything it made in its file */
static int warm_all_saved;
int vkb_pcache_warm_all_saved(void) { return __atomic_load_n(&warm_all_saved, __ATOMIC_ACQUIRE); }

/* a warm file of key there, or the warm replay of key running (the line says why it is left) */
static int warm_files_any(const char *base, const char *key)
{
    char wbase[512];
    snprintf(wbase, sizeof(wbase), "%s%s.warm", base, key);
    return warm_files(wbase, NULL, 0, NULL, NULL) > 0 || vkb_warm_running_key(key);
}

/* The pre-caching files this cache took in are in its file now. */

static void consume_warm(vkb_pcache *p)
{
    for (int i = 0; i < p->nwarm; i++) {
        pc_ident now;
        /* Not if the replayer saved more since (the next start takes that in). */
        if (ident_stat(p->warm[i], &now) && ident_eq(&now, &p->warm_id[i]) && unlink(p->warm[i]) == 0)
            VKB_INFO("device %u: %s is in %s now; removed", p->t->id, p->warm[i], p->path);
    }
    p->nwarm = 0;
}

static void save_body(vkb_pcache *p, uint64_t t0, const char *when);

/* A lost device's cache is not written or merged again (see the top): 1 when it is lost, said once
 * per device the first time a save is skipped for it. */
/* Never saved, merged or read for seeding: wedged (vkb_pcache_wedged) or a session-only cache (reload_off). */
static int frozen(const vkb_pcache *p)
{
    return p->memonly || __atomic_load_n(&p->wedged, __ATOMIC_RELAXED);
}

/* A cache's size for a line: "N bytes" under 10 KB, else KB / MB. */
static const char *size_str(char out[32], uint64_t bytes)
{
    if (bytes < 10240) snprintf(out, 32, "%llu bytes", (unsigned long long)bytes);
    else return limit_str(out, bytes);
    return out;
}

/* Size of a cache's data as the saves see it (VKBRIDGE_TEST_PCACHE_GROW adds its imitated growth). */
static size_t cache_size(vkb_pcache *p, VkPipelineCache c, uint64_t imi)
{
    size_t n = 0;
    if (!c || p->t->real.vkGetPipelineCacheData(p->t->device, c, &n, NULL) != VK_SUCCESS) return 0;
    if (__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0) n += (size_t)imi * (size_t)imi_grow_on;
    return n;
}

/* Is a new generation wanted, now that the cache is over its limit (see "pipeline keys")? */
static int gen_wanted(vkb_pcache *p)
{
    if (!p->gen_on || p->warm_role || frozen(p) || !p->loaded || p->gens) return 0;
    unsigned min = gen_min();
    pthread_mutex_lock(&p->klock);
    int want = p->listed ? p->n_new >= min && p->n_new > p->n_hit : p->n_slow >= min && p->n_slow > p->n_fast;
    pthread_mutex_unlock(&p->klock);
    return want;
}

/* A new generation (called by the saver, save_lock held): the program's cache becomes `side` (found pipelines this
 * session only, never saved), rc (listed: this session's new pipelines; else an empty cache) becomes the program's cache,
 * and the next save writes it in place of the file. to_gen: the generation it now is; why: for its line. */
static void gen_start(vkb_pcache *p, uint64_t to_gen, const char *why, size_t was)
{
    vkb_srv_table *t = p->t;
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
    VkPipelineCache nrc = VK_NULL_HANDLE, nmain = VK_NULL_HANDLE;
    if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &nrc) != VK_SUCCESS) return;
    int from_rc = p->route && p->rc;
    if (!from_rc && t->real.vkCreatePipelineCache(t->device, &ci, NULL, &nmain) != VK_SUCCESS) {
        t->real.vkDestroyPipelineCache(t->device, nrc, NULL);
        return;
    }
    pthread_rwlock_wrlock(&p->use);
    VkPipelineCache old_side = p->side;
    p->side = p->cache;
    p->cache = from_rc ? p->rc : nmain;
    VkPipelineCache old_rc = from_rc ? VK_NULL_HANDLE : p->rc;
    p->rc = nrc;
    /* the overflow (see "the overflow"): what it holds goes into the new generation, whose first save removes its files */
    VkPipelineCache old_ovc = VK_NULL_HANDLE;
    int ov_in = 0;
    uint64_t ov_n = 0;
    if (p->ov_on) {
        ov_in = p->ovc && __atomic_load_n(&p->ov_state, __ATOMIC_ACQUIRE) == 1 &&
                t->real.vkMergePipelineCaches(t->device, p->cache, 1, &p->ovc) == VK_SUCCESS;
        old_ovc = p->ovc;
        p->ovc = VK_NULL_HANDLE;
        __atomic_store_n(&p->ov_state, -1, __ATOMIC_RELEASE);
        p->ov_on = 0;
        p->ov_drop = 1;
    }
    pthread_mutex_lock(&p->klock);
    uint64_t kept = from_rc ? p->fresh.n : 0, dropped = p->keys.n;
    ks_free(&p->sidekeys);
    p->sidekeys = p->keys;
    ks_take(&p->sidekeys, &p->pkeys); /* the partial-list fix: they are in the old cache, now `side` */
    ks_free(&p->pkeys);
    ks_free(&p->relist); /* RELIST: the new generation's file holds none of them */
    p->relist_told = 0;
    if (from_rc) {
        p->keys = p->fresh;
    } else {
        memset(&p->keys, 0, sizeof(p->keys));
        ks_free(&p->fresh);
    }
    memset(&p->fresh, 0, sizeof(p->fresh));
    if (ov_in) {
        ov_n = p->ovkeys.n;
        ks_take(&p->keys, &p->ovkeys);
        kept += ov_n;
    }
    p->n_dropped += dropped;
    p->listed = 1;
    p->route = 1;
    p->gen = to_gen;
    p->gens++;
    pthread_mutex_unlock(&p->klock);
    p->imi_grow = (from_rc ? p->imi_rc : 0) + (ov_in ? __atomic_load_n(&p->ov_imi, __ATOMIC_RELAXED) : 0);
    p->imi_rc = 0;
    p->saved_size = 0;
    p->ov_last = 0;
    p->covers = 1;    /* the file is replaced, not merged with (unless another process saved it since) */
    p->not_loaded = 0;
    __atomic_store_n(&p->full, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
    pthread_rwlock_unlock(&p->use);
    if (old_side) t->real.vkDestroyPipelineCache(t->device, old_side, NULL);
    if (old_rc) t->real.vkDestroyPipelineCache(t->device, old_rc, NULL);
    if (old_ovc) t->real.vkDestroyPipelineCache(t->device, old_ovc, NULL);
    if (p->ov_drop)
        VKB_INFO("device %u: pipeline cache overflow %s: %s the new generation (%llu pipelines); its files go at that generation's first save",
                 t->id, p->ov_path, ov_in ? "taken into" : "not loaded this session, not taken into", (unsigned long long)ov_n);
    char lim[32], cs[200], ws[48] = "";
    if (was) snprintf(ws, sizeof(ws), " (it would have been %zu KB)", was >> 10);
    VKB_INFO("device %u: pipeline cache %s: a new generation (%llu): %s%s; the file is replaced at the next save by %s (%llu, within "
             "the %s limit); the %llu listed pipelines of the one before stay found in memory for this session only "
             "(VKBRIDGE_PCACHE_GEN=0: keep the file); %s",
             t->id, p->path, (unsigned long long)to_gen, why, ws,
             from_rc ? "this session's new pipelines" : "what is built from now on", (unsigned long long)kept, limit_str(lim, p->max),
             (unsigned long long)dropped, counts_str(p, cs, sizeof(cs)));
}

/* Before a save (save_lock held): this session's new pipelines (rc) go into the program's cache when both fit the limit
 * together; when they do not, a new generation may start (gen_wanted), else the file keeps what it has (full, as before),
 * and rc is emptied whenever it is over half the limit (kept for this session only, never saved). */
static void fold(vkb_pcache *p)
{
    vkb_srv_table *t = p->t;
    if (!p->route || !p->rc || p->warm_role || frozen(p)) return;
    pthread_mutex_lock(&p->klock);
    size_t nfresh = p->fresh.n;
    pthread_mutex_unlock(&p->klock);
    if (!nfresh) return;
    size_t mainsz = cache_size(p, p->cache, p->imi_grow), rcs = cache_size(p, p->rc, p->imi_rc);
    size_t est = mainsz + rcs - (rcs < p->empty_size ? rcs : p->empty_size);
    p->aux_size = rcs + (p->side ? cache_size(p, p->side, 0) : 0);
    if (!__atomic_load_n(&p->full, __ATOMIC_RELAXED) && est > p->max) raise_limit(p, est);
    if (!__atomic_load_n(&p->full, __ATOMIC_RELAXED) && est <= p->max) {
        VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
        VkPipelineCache nrc = VK_NULL_HANDLE;
        if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &nrc) != VK_SUCCESS) return;
        pthread_rwlock_wrlock(&p->use);
        VkResult r = t->real.vkMergePipelineCaches(t->device, p->cache, 1, &p->rc);
        VkPipelineCache old = VK_NULL_HANDLE;
        if (r == VK_SUCCESS) {
            old = p->rc;
            p->rc = nrc;
            pthread_mutex_lock(&p->klock);
            ks_take(&p->keys, &p->fresh);
            ks_free(&p->fresh);
            pthread_mutex_unlock(&p->klock);
            p->imi_grow += p->imi_rc;
            p->imi_rc = 0;
            __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
            /* said the first 3 times, then every 10th */
            if (++p->folds <= 3 || !(p->folds % 10)) {
                char lim[32];
                char a1[32], a2[32], a3[32];
                VKB_INFO("device %u: pipeline cache %s: %zu new pipelines (%s) kept with the %s it had (about %s together, within "
                         "the %s limit; %u time%s)", t->id, p->path, nfresh, size_str(a1, rcs), size_str(a2, mainsz), size_str(a3, est),
                         limit_str(lim, p->max), p->folds, p->folds == 1 ? "" : "s");
            }
        }
        pthread_rwlock_unlock(&p->use);
        t->real.vkDestroyPipelineCache(t->device, old ? old : nrc, NULL);
        return;
    }
    if (!__atomic_load_n(&p->full, __ATOMIC_RELAXED) && gen_wanted(p)) {
        gen_start(p, p->gen + 1, "this session's new pipelines with the file's are over the limit, and it built more new ones than it found", est);
        return;
    }
    if (!__atomic_load_n(&p->full, __ATOMIC_RELAXED)) {
        __atomic_store_n(&p->full, 1, __ATOMIC_RELAXED);
        warn_full(p, est, 0);
    }
    if (rcs > p->max / PC_FULL_SLACK_DIV) {
        /* never saved: what it holds is built again if the game makes it again (as the full cache's reload does) */
        VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
        VkPipelineCache nrc = VK_NULL_HANDLE, old;
        if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &nrc) != VK_SUCCESS) return;
        pthread_rwlock_wrlock(&p->use);
        old = p->rc;
        p->rc = nrc;
        pthread_mutex_lock(&p->klock);
        ks_free(&p->fresh);
        pthread_mutex_unlock(&p->klock);
        p->imi_rc = 0;
        pthread_rwlock_unlock(&p->use);
        t->real.vkDestroyPipelineCache(t->device, old, NULL);
        /* what it holds now: before, the size from before the let-go stayed in the stats line until the next save */
        p->aux_size = (p->side ? cache_size(p, p->side, 0) : 0);
        VKB_INFO("device %u: this session's new pipelines past the limit (%zu KB, never saved) let go", t->id, rcs >> 10);
    }
}

/* Where the next save would bring back an older generation than another process of the program wrote (save_lock held):
 * follow it. 1: followed (nothing more to save now). */
static int gen_follow(vkb_pcache *p, const pc_ident *now)
{
    if (!p->gen_on || p->warm_role || frozen(p)) return 0;
    pc_keyhdr h;
    if (!keys_read(p->path, now, &h, NULL) || h.gen <= p->gen) return 0;
    char why[96];
    snprintf(why, sizeof(why), "another process of the program started generation %llu", (unsigned long long)h.gen);
    gen_start(p, h.gen, why, 0);
    return 1;
}

/* RELIST (save_lock held): a save that writes no data - nothing grew (the driver found what was made), or past the limit - rewrites
 * only the list: still partial, the keys it named (pkeys) and the keys found this session by build time (relist), for the file as
 * this device loaded or last saved it (device, inode, size; another process's newer file keeps its own list). The .vkpc is not
 * touched and nothing is dropped. why: for its line. */
static void relist_write(vkb_pcache *p, const char *why)
{
    if (!p->relist_on || p->listed || p->warm_role || frozen(p) || p->not_loaded || !p->file.valid) return;
    pthread_mutex_lock(&p->klock);
    size_t n = p->relist.n;
    pthread_mutex_unlock(&p->klock);
    if (n <= p->relist_told) return;
    pc_ident now;
    if (!ident_stat(p->path, &now) || !ident_same_content(&now, &p->file)) return;
    pthread_mutex_lock(&p->klock);
    size_t kept = p->pkeys.n;
    n = p->relist.n;
    keys_write(p->path, &p->file, p->gen, PC_KEYS_PARTIAL, &p->pkeys, &p->relist, NULL);
    pthread_mutex_unlock(&p->klock);
    p->relist_told = n;
    if (++p->relists <= 3 || !(p->relists % 10))
        VKB_INFO("device %u: pipeline cache %s: its list now names %zu keys (+%zu found this session by build time, %zu kept from the list; "
                 "the file, %llu KB, unchanged; nothing dropped) (VKBRIDGE_PCACHE_RELIST, %s)", p->t->id, p->path, kept + n, n, kept,
                 (unsigned long long)((uint64_t)p->file.size >> 10), why);
}

/* ------------------------------------------------------------------ the overflow
 * A program's file with no complete list (Steam's pre-caching taken in, or an older build's) that is full keeps what it has, so
 * everything compiled past its limit is compiled again at every start: a player log (Mali-G925 r49p1, an 11 GB phone, Overwatch 2)
 * loaded a 360 MB file beside a 352 MB limit, mostly pipelines of an earlier Steam pre-caching and of older game builds; the session
 * built 1785 pipelines, 1259 found (under 20 ms) and 526 compiled, none saved, and the next launch did the same. A new generation
 * would drop what the file finds (finds outnumber compiles there, and other maps' pipelines are in it), and a bigger limit spends
 * memory on dead weight. So what it misses is kept apart, in a small cache of its own:
 *   - a first build of a key into the program's cache that takes VKBRIDGE_PCACHE_SLOW_MS or more is held as pending; a save takes the
 *     pending keys, then reads the cache's size: when that save is refused for size and the cache grew since the last look (a driver's
 *     cache grows only by what it compiles, a find adds nothing), they are noted as misses in <file>.over.miss; otherwise they are
 *     dropped (saved with the file, or slow finds);
 *   - at the next start a create whose key is noted, or listed in the overflow (<file>.over.vkpc, its complete list <file>.over.keys),
 *     is made with the overflow's cache: a noted one is compiled there - it would be compiled anyway, the full file still lacks it -
 *     and saved with the overflow, so from the start after that it is found. Nothing more is compiled than before, and nothing of
 *     the file is dropped;
 *   - the overflow's data goes to the driver at the first create made with it (a device that makes none, as explorer.exe, never
 *     loads it), with twice its size free (else nothing goes to it this session: as before);
 *   - its own limit (VKBRIDGE_PCACHE_OVERFLOW_MB): the plain limit / 8 within 4-32 MB; past it nothing new goes to it;
 *   - a new generation of the program's file takes the overflow in (merged into the new cache, its keys listed there), and its
 *     files go at that generation's first save.
 * Only a program's own file with no complete list, loaded: a listed file never routes, reads or writes any of it, and a file that
 * is never refused a save for size notes nothing. VKBRIDGE_PCACHE_OVERFLOW=0: off (as before). */
#define PC_OV_MIN_MB 4u
#define PC_OV_MAX_MB 32u
#define PC_OV_DIV 8u
#define PC_OV_MISS_MAX 16384u
#define PC_OV_MISS_MAGIC "VKBMISS1"

static int ov_enabled(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_PCACHE_OVERFLOW");
    return !(v && !strcmp(v, "0"));
}

static uint64_t ov_limit(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_PCACHE_OVERFLOW_MB");
    double set = v && *v ? strtod(v, NULL) : 0; /* fractions too (the host tests' caches are KB) */
    if (set > 0) {
        if (set > PC_MAX_MB_SET_MAX) set = PC_MAX_MB_SET_MAX;
        return set * 1048576.0 < 1024 ? 1024 : (uint64_t)(set * 1048576.0);
    }
    uint64_t b = file_limit() / PC_OV_DIV;
    if (b < ((uint64_t)PC_OV_MIN_MB << 20)) b = (uint64_t)PC_OV_MIN_MB << 20;
    if (b > ((uint64_t)PC_OV_MAX_MB << 20)) b = (uint64_t)PC_OV_MAX_MB << 20;
    return b;
}

typedef struct pc_misshdr {
    char magic[8];
    uint64_t n;
} pc_misshdr;

/* <file>.over.miss: its keys added into `into` (none, or cut short: nothing) */
static void ov_miss_read(const char *path, pc_keyset *into)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    pc_misshdr h;
    struct stat st;
    if (pread(fd, &h, sizeof(h), 0) == (ssize_t)sizeof(h) && !memcmp(h.magic, PC_OV_MISS_MAGIC, 8) && h.n <= PC_OV_MISS_MAX &&
        fstat(fd, &st) == 0 && (uint64_t)st.st_size == sizeof(h) + h.n * sizeof(uint64_t)) {
        uint64_t buf[512];
        for (uint64_t done = 0; done < h.n;) {
            size_t want = h.n - done < 512 ? (size_t)(h.n - done) : 512;
            if (pread(fd, buf, want * sizeof(uint64_t), (off_t)(sizeof(h) + done * sizeof(uint64_t))) != (ssize_t)(want * sizeof(uint64_t))) break;
            for (size_t i = 0; i < want; i++) ks_add(into, buf[i]);
            done += want;
        }
    }
    close(fd);
}

/* The miss list written again (save_lock held): what it held (another process's too), the ones wanted at this start and the ones
 * noted this session, less those the overflow holds now; none left: removed. */
static void ov_miss_write(vkb_pcache *p)
{
    pc_keyset all = {0};
    ov_miss_read(p->ov_miss, &all);
    pthread_mutex_lock(&p->klock);
    ks_take(&all, &p->ovwant);
    ks_take(&all, &p->ovmiss);
    uint64_t *buf = all.n ? malloc(all.n * sizeof(uint64_t)) : NULL;
    size_t n = 0;
    for (size_t i = 0; buf && i < all.cap && n < PC_OV_MISS_MAX; i++)
        if (all.k[i] && !ks_has(&p->ovkeys, all.k[i])) buf[n++] = all.k[i];
    pthread_mutex_unlock(&p->klock);
    ks_free(&all);
    if (!n) {
        if (unlink(p->ov_miss) == 0) VKB_INFO("device %u: pipeline cache overflow: no misses left to build (%s removed)", p->t->id, p->ov_miss);
        free(buf);
        return;
    }
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.%d.%u.tmp", p->ov_miss, (int)getpid(), __atomic_add_fetch(&tmp_seq, 1, __ATOMIC_RELAXED));
    pc_misshdr h;
    memcpy(h.magic, PC_OV_MISS_MAGIC, 8);
    h.n = n;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    int e = fd < 0;
    if (!e && (write(fd, &h, sizeof(h)) != (ssize_t)sizeof(h) || write(fd, buf, n * sizeof(uint64_t)) != (ssize_t)(n * sizeof(uint64_t)))) e = 1;
    if (fd >= 0 && close(fd) != 0) e = 1;
    if (e || rename(tmp, p->ov_miss) != 0) {
        unlink(tmp);
        __atomic_store_n(&p->ov_miss_dirty, 1, __ATOMIC_RELAXED); /* tried again at the next save */
    }
    free(buf);
}

/* The overflow's data handed to the driver, at the first create made with it (pc_make, `use` read-locked; nothing here needs it):
 * from its file, with twice its size free (else nothing more goes to it this session: as before), or an empty cache when there is
 * no file (one that is not this GPU's or is over its limit: its pipelines are misses again, compiled into the empty one). */
static void ov_load(vkb_pcache *p)
{
    vkb_srv_table *t = p->t;
    pthread_mutex_lock(&p->ov_mx);
    if (__atomic_load_n(&p->ov_state, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&p->ov_mx);
        return;
    }
    uint64_t t0 = vkb_hitch_now();
    pc_ident id;
    pc_map m = map_file(p->ov_path, p->ov_cap, &id);
    uint64_t avail = vkb_memavail_kb();
    VkPipelineCache c = VK_NULL_HANDLE;
    size_t from = 0;
    const char *why = NULL;
    if (m.data && avail && avail < ((uint64_t)m.size * 2 >> 10)) why = "the memory free is under twice its size";
    else if (m.data && (c = cache_from(t, m.data, m.size))) from = m.size;
    if (!why && !c) {
        if (m.data || m.over) {
            pthread_mutex_lock(&p->klock);
            ks_take(&p->ovwant, &p->ovkeys);
            ks_free(&p->ovkeys);
            pthread_mutex_unlock(&p->klock);
            __atomic_store_n(&p->ov_imi, 0, __ATOMIC_RELAXED);
        }
        VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
        if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &c) != VK_SUCCESS) {
            c = VK_NULL_HANDLE;
            why = "no cache could be made";
        }
    }
    unmap_file(&m);
    if (c) {
        if (from) p->ov_file = id;
        else memset(&p->ov_file, 0, sizeof(p->ov_file));
        p->ovc = c;
    }
    __atomic_store_n(&p->ov_state, c ? 1 : -1, __ATOMIC_RELEASE);
    uint64_t t1 = vkb_hitch_now();
    if (c)
        VKB_INFO("device %u: pipeline cache overflow %s handed to the driver at its first pipeline: %zu KB in %.1f ms", t->id, p->ov_path, from >> 10,
                 (t1 - t0) / 1e6);
    else
        VKB_WARN("device %u: pipeline cache overflow %s not used this session (%s): its pipelines go with the program's cache, as before", t->id,
                 p->ov_path, why);
    vkb_hitch_note(t->proc, VKB_HITCH_PCACHE, t0, t1, 1, from);
    pthread_mutex_unlock(&p->ov_mx);
}

/* The overflow saved (save_lock held): the miss list when it changed, and the data when its cache grew, within its own limit, merged
 * with what another process of the program saved there since. */
static void ov_save(vkb_pcache *p, const char *when)
{
    vkb_srv_table *t = p->t;
    if (p->warm_role || frozen(p) || p->ov_drop || vkb_lost_is(t)) return;
    if (__atomic_exchange_n(&p->ov_miss_dirty, 0, __ATOMIC_RELAXED)) ov_miss_write(p);
    if (__atomic_load_n(&p->ov_state, __ATOMIC_ACQUIRE) != 1 || !__atomic_exchange_n(&p->ov_dirty, 0, __ATOMIC_RELAXED)) return;
    uint64_t t0 = vkb_hitch_now();
    size_t own = cache_size(p, p->ovc, __atomic_load_n(&p->ov_imi, __ATOMIC_RELAXED));
    char lim[32];
    if (!own) {
        __atomic_store_n(&p->ov_dirty, 1, __ATOMIC_RELAXED);
        return;
    }
    if (own > p->ov_cap) {
        if (!__atomic_exchange_n(&p->ov_full, 1, __ATOMIC_RELAXED))
            VKB_WARN("device %u: pipeline cache overflow %s would be %zu KB, over its %s limit (VKBRIDGE_PCACHE_OVERFLOW_MB): the file keeps "
                     "what it has, nothing new goes into it", t->id, p->ov_path, own >> 10, limit_str(lim, p->ov_cap));
        return;
    }
    pc_ident now;
    int exists = ident_stat(p->ov_path, &now);
    int changed = exists && (!p->ov_file.valid || !ident_eq(&now, &p->ov_file));
    pc_keyset fk = {0};
    pc_keyhdr fh;
    int fk_ok = 0;
    VkPipelineCache tmp = VK_NULL_HANDLE;
    if (changed) {
        /* another process saved it: ours goes on top of it (its list says what it holds) */
        uint64_t avail = vkb_memavail_kb(), need = (((uint64_t)own + (uint64_t)now.size) * 3) >> 10;
        if (avail && avail < need) {
            __atomic_store_n(&p->ov_dirty, 1, __ATOMIC_RELAXED); /* the next save tries again */
            return;
        }
        pc_map f = map_file(p->ov_path, p->ov_cap, NULL);
        fk_ok = keys_read(p->ov_path, &now, &fh, &fk) && !(fh.flags & PC_KEYS_PARTIAL);
        tmp = fk_ok ? cache_from(t, f.data, f.size) : VK_NULL_HANDLE;
        unmap_file(&f);
        if (tmp && t->real.vkMergePipelineCaches(t->device, tmp, 1, &p->ovc) != VK_SUCCESS) {
            t->real.vkDestroyPipelineCache(t->device, tmp, NULL);
            tmp = VK_NULL_HANDLE;
        }
    }
    int merged = tmp != VK_NULL_HANDLE;
    size_t size = 0;
    int rc = save_to(&t->real, t->device, merged ? tmp : p->ovc, p->ov_path, p->ov_cap, &size);
    int e = errno;
    if (tmp) t->real.vkDestroyPipelineCache(t->device, tmp, NULL);
    if (rc == 0) {
        ident_stat(p->ov_path, &p->ov_file);
        pthread_mutex_lock(&p->klock);
        keys_write(p->ov_path, &p->ov_file, 0, 0, &p->ovkeys, merged ? &fk : NULL, NULL);
        size_t nk = p->ovkeys.n;
        pthread_mutex_unlock(&p->klock);
        __atomic_store_n(&p->ov_size, size, __ATOMIC_RELAXED);
        if (++p->ov_saves <= 3 || !(p->ov_saves % 10))
            VKB_INFO("device %u: pipeline cache overflow saved (%zu KB%s, %zu pipelines of this device) in %.1f ms, %s; limit %s", t->id, size >> 10,
                     merged ? ", with what another process saved" : "", nk, (vkb_hitch_now() - t0) / 1e6, when, limit_str(lim, p->ov_cap));
    } else if (rc == 1) {
        if (!__atomic_exchange_n(&p->ov_full, 1, __ATOMIC_RELAXED))
            VKB_WARN("device %u: pipeline cache overflow %s would be %zu KB%s, over its %s limit (VKBRIDGE_PCACHE_OVERFLOW_MB): the file keeps "
                     "what it has, nothing new goes into it", t->id, p->ov_path, size >> 10, merged ? " with what another process saved" : "",
                     limit_str(lim, p->ov_cap));
    } else {
        if (e != EAGAIN && vkb_cache_write_failed("a pipeline cache", e) && e != p->save_err)
            VKB_WARN("device %u: pipeline cache overflow not saved to %s: %s (tried again quietly)", t->id, p->ov_path, strerror(e));
        __atomic_store_n(&p->ov_dirty, 1, __ATOMIC_RELAXED);
    }
    ks_free(&fk);
}

/* The overflow's files removed (a new generation took it in, or the program's file is gone): what they held is in the new file. */
static int ov_remove(vkb_pcache *p)
{
    char kp[600];
    keys_path(p->ov_path, kp, sizeof(kp));
    int n = (unlink(p->ov_path) == 0) + (unlink(kp) == 0) + (unlink(p->ov_miss) == 0);
    return n;
}

static int lost_skip(vkb_pcache *p, const char *when)
{
    if (frozen(p)) return 1; /* said by vkb_pcache_wedged / at the device's start */
    if (!vkb_lost_is(p->t)) return 0;
    if (!__atomic_exchange_n(&p->lost_warned, 1, __ATOMIC_RELAXED))
        VKB_WARN("device %u (pid %d): pipeline cache %s not saved %s: the device was lost; the file stays as it was last saved before "
                 "the loss, and nothing compiled since goes into it", p->t->id, p->t->proc ? p->t->proc->pid : 0, p->path, when);
    return 1;
}

/* Called with save_lock held (every save in the server is, so the checks of the file hold). Timed:
 * a save writes the whole cache while the game may be compiling (its line says how long, and the
 * hitch line counts it, server_hitch.c). when: where it was made, for its line. */
static void save_warm(vkb_pcache *p, uint64_t t0, const char *when, int all);

static void save(vkb_pcache *p, const char *when, int all)
{
    uint64_t t0 = vkb_hitch_now();
    if (p->warm_role) save_warm(p, t0, when, all);
    else save_body(p, t0, when);
    vkb_hitch_note(p->t->proc, VKB_HITCH_PCACHE, t0, vkb_hitch_now(), 1, 0);
}

/* The program's cache saved; 1 when the save was refused for size (over the limit), else 0. *seen: its size as read (0: not read). */
static int save_main(vkb_pcache *p, uint64_t t0, const char *when, size_t *seen)
{
    vkb_srv_table *t = p->t;
    /* parked: `cache` is an empty stand-in and the file holds all of it; never written over the file (every caller
     * makes it again first, this is the last guard) */
    if (__atomic_load_n(&p->parked, __ATOMIC_ACQUIRE)) return 0;
    __atomic_store_n(&p->dirty, 0, __ATOMIC_RELAXED); /* pipelines from now on make it dirty again */
    size_t own = 0;
    if (t->real.vkGetPipelineCacheData(t->device, p->cache, &own, NULL) != VK_SUCCESS || !own) return 0;
    if (__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0) own += (size_t)__atomic_load_n(&p->imi_grow, __ATOMIC_RELAXED) * (size_t)imi_grow_on;
    __atomic_store_n(&p->mem_size, own, __ATOMIC_RELAXED);
    *seen = own;
    if (own == p->saved_size) {
        /* Nothing new was compiled (merges of what it already had leave the size alone). */
        if (p->nwarm && p->file.valid) consume_warm(p);
        relist_write(p, "nothing grew: the driver found what was made");
        return 0;
    }
    if (own > p->max && !raise_limit(p, own)) {
        if (gen_wanted(p)) {
            gen_start(p, p->gen + 1, p->listed ? "it is over the limit, and this session built more new pipelines than it found"
                                               : "it is over the limit, and most of this session's builds were compiles (it has no list)", own);
            return 0;
        }
        __atomic_store_n(&p->full, 1, __ATOMIC_RELAXED); /* caches only grow, and the limit stays: for good */
        warn_full(p, own, 0);
        relist_write(p, "past the limit: the data is not saved");
        return 1;
    }
    pc_ident now;
    int exists = ident_stat(p->path, &now);
    int changed = exists && !ident_eq(&now, &p->file);
    if (changed && gen_follow(p, &now)) return 0; /* the next save adds ours to the newer generation */
    pc_keyset fk = {0};
    pc_keyhdr fh;
    int fk_ok = 0;
    VkPipelineCache tmp = VK_NULL_HANDLE;
    int want_merge = exists && (changed || !p->covers);
    if (want_merge) {
        /* The driver holds ours, the file's and the merge while it is copied out: not when memory
         * is that short (the low-memory killer would take the server, and the game's cache with it). */
        uint64_t avail = vkb_memavail_kb(), need = (((uint64_t)own + (uint64_t)now.size) * 3) >> 10;
        if (avail && avail < need) {
            want_merge = 0;
            if (!p->nomerge_warned) {
                p->nomerge_warned = 1;
                VKB_WARN("device %u: pipeline cache %s saved without what another process saved: %llu KB of memory free, a merge needs about %llu KB",
                         t->id, p->path, (unsigned long long)avail, (unsigned long long)need);
            }
        }
    }
    if (p->not_loaded && exists && !want_merge) {
        /* Ours alone would replace a bigger file this run never loaded. */
        if (!p->keep_warned) {
            p->keep_warned = 1;
            VKB_INFO("device %u: pipeline cache %s not saved: the file was not loaded (memory) and a merge does not fit now; it is kept as it is",
                     t->id, p->path);
        }
        return 0;
    }
    if (want_merge) {
        /* Another process saved (or this one wrote a merge): ours goes on top of the file. */
        pc_map f = map_file(p->path, p->max, NULL);
        if (f.over) warn_over(p, p->path, f.over);
        fk_ok = keys_read(p->path, &now, &fh, &fk);
        tmp = cache_from(t, f.data, f.size);
        unmap_file(&f);
        if (tmp) {
            pthread_rwlock_rdlock(&p->use);
            VkResult r = t->real.vkMergePipelineCaches(t->device, tmp, 1, &p->cache);
            pthread_rwlock_unlock(&p->use);
            if (r != VK_SUCCESS) {
                t->real.vkDestroyPipelineCache(t->device, tmp, NULL);
                tmp = VK_NULL_HANDLE;
            }
        }
    }
    size_t size = 0;
    int merged = tmp != VK_NULL_HANDLE;
    int rc = save_to(&t->real, t->device, merged ? tmp : p->cache, p->path, p->max, &size);
    int e = errno;
    if (tmp) t->real.vkDestroyPipelineCache(t->device, tmp, NULL);
    if (rc == 1 && merged && !p->not_loaded) {
        /* Ours with the file's is over the limit, ours alone is not (own <= max above): ours goes in its place. */
        size_t with = size;
        merged = 0;
        rc = save_to(&t->real, t->device, p->cache, p->path, p->max, &size);
        e = errno;
        if (rc == 0 && !p->alone_warned) {
            p->alone_warned = 1;
            char lim[32];
            VKB_INFO("device %u: pipeline cache %s saved without what was in the file: with it %zu KB, over the %s limit",
                     t->id, p->path, with >> 10, limit_str(lim, p->max));
        }
    }
    if (rc == 1) {
        ks_free(&fk);
        warn_full(p, size, merged);
        relist_write(p, "past the limit: the data is not saved");
        return 1;
    }
    if (rc == 0) {
        char cs[200];
        VKB_INFO("device %u: pipeline cache saved (%zu KB%s) in %.1f ms, %s; %s", t->id, size >> 10, merged ? ", with what another process saved" : "",
                 (vkb_hitch_now() - t0) / 1e6, when, counts_str(p, cs, sizeof(cs)));
        ident_stat(p->path, &p->file);
        /* its list: ours, with the file's where it was merged in (no list of that: a partial one) */
        pthread_mutex_lock(&p->klock);
        uint32_t kflags = !p->listed || __atomic_load_n(&p->apps_in, __ATOMIC_RELAXED) || (merged && !fk_ok) ? PC_KEYS_PARTIAL : 0;
        uint64_t kgen = merged && fk_ok && fh.gen > p->gen ? fh.gen : p->gen;
        /* + the partial list's keys still in the cache (the partial-list fix; only with lz_defer, and only while not listed: still partial),
         * so the creates it deferred stay named in the next session's list */
        keys_write(p->path, &p->file, kgen, kflags, &p->keys, merged && fk_ok ? &fk : NULL, kflags & PC_KEYS_PARTIAL && p->pkeys.n ? &p->pkeys : NULL);
        pthread_mutex_unlock(&p->klock);
        p->saved_size = own;
        p->relist_told = p->relist.n; /* the list just written names all of this session's keys */
        p->covers = !merged;
        p->save_err = 0;
        vkb_cache_write_ok();
        consume_warm(p);
        if (p->ov_drop) {
            /* the new generation holds what the overflow held (gen_start) */
            p->ov_drop = 0;
            if (ov_remove(p)) VKB_INFO("device %u: pipeline cache overflow %s removed: the new generation of %s holds what it held", t->id, p->ov_path, p->path);
        }
    } else {
        /* Said once per cause, not at every try (every 10 s while the app compiles). EAGAIN: it
         * grew faster than it was written (compiles on other threads); the next save tries again. */
        if (e != EAGAIN && vkb_cache_write_failed("a pipeline cache", e) && e != p->save_err)
            VKB_WARN("device %u: pipeline cache not saved to %s: %s (tried again quietly)", t->id, p->path, strerror(e));
        p->save_err = e;
        __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
    }
    ks_free(&fk);
    return 0;
}

/* A save of the program's cache, and the overflow's misses decided by it (see "the overflow"): the keys first built slow since the
 * last save are taken before the cache's size is read, so each of them was in it when it was read. */
static void save_body(vkb_pcache *p, uint64_t t0, const char *when)
{
    pc_keyset pend = {0};
    int ov = __atomic_load_n(&p->ov_on, __ATOMIC_RELAXED) && !p->route;
    if (ov) {
        pthread_mutex_lock(&p->klock);
        pend = p->ovpend;
        memset(&p->ovpend, 0, sizeof(p->ovpend));
        pthread_mutex_unlock(&p->klock);
    }
    size_t own = 0;
    int refused = save_main(p, t0, when, &own);
    if (ov && own) {
        size_t base = p->ov_last ? p->ov_last : p->saved_size;
        uint64_t added = 0;
        if (refused && own > base && pend.n) {
            pthread_mutex_lock(&p->klock);
            for (size_t i = 0; i < pend.cap; i++)
                if (pend.k[i] && !ks_has(&p->ovkeys, pend.k[i]) && ks_add(&p->ovmiss, pend.k[i])) added++;
            p->ov_noted += added;
            uint64_t total = p->ov_noted;
            pthread_mutex_unlock(&p->klock);
            if (added) {
                __atomic_store_n(&p->ov_miss_dirty, 1, __ATOMIC_RELAXED);
                if (total == added)
                    VKB_INFO("device %u: pipeline cache overflow: %llu pipelines compiled past the full %s noted (%zu KB grew, not saved); the next start "
                             "builds them into %s, kept apart, and they are found from the start after that (VKBRIDGE_PCACHE_OVERFLOW=0: off)",
                             p->t->id, (unsigned long long)added, p->path, (own - base) >> 10, p->ov_path);
            }
        }
        p->ov_last = own;
    }
    ks_free(&pend);
}

/* How long the saver tries for the write lock at a swap (compiles hold the read lock while the
 * driver works; they are never made to wait for it): tried again at the next save otherwise. */
#define PC_SWAP_TRY_MS 500

/* An empty cache in place of p->cache, whose pipelines are returned (the caller saves them; nothing compiles into
 * them any more): VK_NULL_HANDLE when the write lock was not had in time (compiles hold the read lock while the
 * driver works) or no cache could be made. */
static VkPipelineCache swap_out(vkb_pcache *p)
{
    vkb_srv_table *t = p->t;
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
    VkPipelineCache nc = VK_NULL_HANDLE;
    if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &nc) != VK_SUCCESS) return VK_NULL_HANDLE;
    int locked = 0;
    for (int i = 0; i < PC_SWAP_TRY_MS && !(locked = pthread_rwlock_trywrlock(&p->use) == 0); i++) {
        struct timespec ms = {0, 1000000};
        nanosleep(&ms, NULL);
    }
    if (!locked) {
        t->real.vkDestroyPipelineCache(t->device, nc, NULL);
        return VK_NULL_HANDLE;
    }
    VkPipelineCache old = p->cache;
    p->cache = nc;
    pthread_rwlock_unlock(&p->use);
    return old;
}

/* Steam's shader pre-caching (p->warm_role). Its replayer runs a process per core, and through the bridge all of
 * them are devices of this one server, beside Steam, gamescope and the game: a player log (XRing O3, War Thunder,
 * 207k items) had 8 replay devices, each keeping all it had compiled in its own cache (8 x ~44 MB, 'pipeline
 * caches 399142K'), and each of them every 30 s loading the whole shared file (up to 231 MB) into the driver to
 * merge into it and write it back (1.1 s a save, 8 of them a round), until the driver's std::bad_alloc in
 * vkCreateGraphicsPipelines took the server and every client with it, 0.3 s after such a save. Past the limit
 * one device's 'ours alone' then wrote its 44 MB over the 231 MB the others had saved. So, for these devices only:
 *   - each writes a file of its own, <game>.<kind>.<pid>.vkpc, which the game takes in at its start as it takes
 *     in <game>.<kind>.vkpc: a save loads no other process's work, only its own file (an eighth of it);
 *   - what a save writes leaves the device's memory: its cache is swapped for an empty one first, then the old
 *     one (and the replayer's own caches) goes into the file, and is destroyed; a save that fails puts it back.
 *     The replayer builds each pipeline once, so nothing is lost by not finding it again in this session;
 *   - the limit counts all of the kind's files (what the game's own file leaves, as before): one that would go
 *     over it stops this device's saves (full), and its pipelines from then on are built with no cache of ours,
 *     so they no longer pile up in the driver; nothing another process saved is ever replaced.
 * What the game takes in is the same pipelines as before. Called with save_lock held. all: every app cache, not
 * only those compiled into since the last save (the device is going). */
static void save_warm(vkb_pcache *p, uint64_t t0, const char *when, int all)
{
    vkb_srv_table *t = p->t;
    if (__atomic_load_n(&p->full, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&p->dirty, 0, __ATOMIC_RELAXED); /* pipelines from now on make it dirty again */
    VkPipelineCache old = swap_out(p);
    int swapped = old != VK_NULL_HANDLE;
    if (!swapped) old = p->cache; /* saved in place this time, and kept (the next save tries the swap again) */
    /* the replayer's own caches go into what is saved (not into p->cache, where they would stay beside its copies) */
    pthread_mutex_lock(&p->alock);
    for (pc_app *a = p->apps; a; a = a->next) {
        if (a->extsync || (!all && !a->used)) continue;
        a->used = 0;
        if (!swapped) pthread_rwlock_wrlock(&p->use);
        t->real.vkMergePipelineCaches(t->device, old, 1, &a->cache);
        if (!swapped) pthread_rwlock_unlock(&p->use);
    }
    pthread_mutex_unlock(&p->alock);
    size_t own = 0, empty = 0;
    VkPipelineCache e0 = swapped ? p->cache : VK_NULL_HANDLE;
    if (t->real.vkGetPipelineCacheData(t->device, old, &own, NULL) != VK_SUCCESS) own = 0;
    if (e0) t->real.vkGetPipelineCacheData(t->device, e0, &empty, NULL); /* a header: what an empty cache's data is */
    if (__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0) own += (size_t)__atomic_exchange_n(&p->imi_grow, 0, __ATOMIC_RELAXED) * (size_t)imi_grow_on;
    int fresh = own > (swapped ? empty : p->saved_size); /* anything new in it */
    uint64_t others = 0;
    warm_files(p->warm_base, NULL, 0, p->path, &others);
    uint64_t lim = p->max > others ? p->max - others : 0;
    int rc = 0, merged = 0, e = 0;
    size_t size = 0;
    if (fresh) {
        pc_ident now;
        int exists = ident_stat(p->path, &now);
        VkPipelineCache tmp = VK_NULL_HANDLE;
        uint64_t avail = vkb_memavail_kb(), need = (((uint64_t)own + (uint64_t)(exists ? now.size : 0)) * 3) >> 10;
        if (exists && (uint64_t)now.size > lim) {
            rc = 1; /* its own file is at the limit already */
            size = (size_t)now.size;
        } else if (exists && avail && avail < need) {
            rc = 2; /* the memory is not there for it: not saved, and not kept either (below) */
        } else if (exists) {
            pc_map f = map_file(p->path, lim, NULL);
            tmp = cache_from(t, f.data, f.size); /* not this GPU's or unreadable: written over with these alone */
            unmap_file(&f);
            if (tmp && t->real.vkMergePipelineCaches(t->device, tmp, 1, &old) != VK_SUCCESS) {
                t->real.vkDestroyPipelineCache(t->device, tmp, NULL);
                tmp = VK_NULL_HANDLE;
            }
        }
        merged = tmp != VK_NULL_HANDLE;
        if (rc == 0) {
            rc = save_to(&t->real, t->device, merged ? tmp : old, p->path, lim, &size);
            e = errno;
        }
        if (tmp) t->real.vkDestroyPipelineCache(t->device, tmp, NULL);
    }
    if (rc == 1) {
        __atomic_store_n(&p->full, 1, __ATOMIC_RELAXED); /* for good: built with no cache of ours from now on (pc_Create*) */
        if (!p->full_warned) {
            p->full_warned = 1;
            char l1[32];
            VKB_WARN("device %u: Steam's shader pre-caching file %s would be %zu KB, over the %llu KB left of the %s limit beside the game's own "
                     "%llu KB and the other pre-caching files' %llu KB (VKBRIDGE_PCACHE_MAX_MB): it keeps what it has, and this device's "
                     "pipelines are built without a cache of ours from now on", t->id, p->path, size >> 10, (unsigned long long)(lim >> 10),
                     limit_str(l1, p->max), (unsigned long long)(p->beside >> 10), (unsigned long long)(others >> 10));
        }
    } else if (rc == 2) {
        /* What these hold is a bonus for the game's first start; the phone's memory is not: dropped (swapped out above). */
        if (!p->nomerge_warned) {
            p->nomerge_warned = 1;
            VKB_WARN("device %u: Steam's shader pre-caching: %llu KB of memory free, adding to %s needs about %llu KB: what it compiled since its "
                     "last save is dropped (said once)", t->id, (unsigned long long)vkb_memavail_kb(), p->path,
                     (unsigned long long)((((uint64_t)own + (uint64_t)p->file.size) * 3) >> 10));
        }
    } else if (rc == 0 && fresh) {
        p->warm_saves++;
        VKB_INFO("device %u: pipeline cache saved (%zu KB%s) in %.1f ms, %s", t->id, size >> 10, merged ? ", with what this device saved before" : "",
                 (vkb_hitch_now() - t0) / 1e6, when);
        ident_stat(p->path, &p->file);
        p->save_err = 0;
        vkb_cache_write_ok();
    } else if (rc < 0) {
        if (e != EAGAIN && vkb_cache_write_failed("a pipeline cache", e) && e != p->save_err)
            VKB_WARN("device %u: pipeline cache not saved to %s: %s (tried again quietly)", t->id, p->path, strerror(e));
        p->save_err = e;
        __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
        if (swapped) { /* what it held goes back, for the next save */
            pthread_rwlock_wrlock(&p->use);
            t->real.vkMergePipelineCaches(t->device, p->cache, 1, &old);
            pthread_rwlock_unlock(&p->use);
        }
    }
    if (swapped) t->real.vkDestroyPipelineCache(t->device, old, NULL);
    size_t mem = 0;
    pthread_rwlock_rdlock(&p->use);
    if (t->real.vkGetPipelineCacheData(t->device, p->cache, &mem, NULL) != VK_SUCCESS) mem = 0;
    pthread_rwlock_unlock(&p->use);
    __atomic_store_n(&p->mem_size, mem, __ATOMIC_RELAXED);
    p->saved_size = mem;
}

/* The saver's period: PC_SAVE_PERIOD_S, or VKBRIDGE_PCACHE_SAVE_S (1-60, host tests: a left device's cache reached
 * a few seconds after its program's exit, host/leftproc_test.sh). Read once. */
static uint64_t save_period(void)
{
    static int v = -1;
    if (__atomic_load_n(&v, __ATOMIC_RELAXED) < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_PCACHE_SAVE_S");
        int s = e && *e ? atoi(e) : 0;
        __atomic_store_n(&v, s >= 1 && s <= 60 ? s : PC_SAVE_PERIOD_S, __ATOMIC_RELAXED);
    }
    return (uint64_t)__atomic_load_n(&v, __ATOMIC_RELAXED);
}

/* Is a save due? Each writes the whole cache: a big one waits longer (PC_SAVE_BIG). */
static int save_due(const vkb_pcache *p, time_t now)
{
    if (p->warm_role) return now - p->last_save >= PC_WARM_SAVE_PERIOD_S;
    uint64_t period = save_period();
    if (p->saved_size > PC_SAVE_BIG) period = period * p->saved_size / PC_SAVE_BIG;
    if (period > PC_SAVE_PERIOD_MAX_S) period = PC_SAVE_PERIOD_MAX_S;
    return now - p->last_save >= (time_t)period - 1; /* the saver wakes every PC_SAVE_PERIOD_S */
}

static time_t mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* Past the limit (p->full) nothing of the cache is saved again, yet every pipeline made without a
 * cache of the app's own (DXVK and vkd3d-proton pass none) still goes into it: it grew with each new
 * pipeline for the rest of the session, in the driver's heap of the server (a4e691e stopped the
 * copies of the app's caches; this is the other way in). Once it is PC_FULL_SLACK_DIV-th of the
 * limit over it, it goes back to what the file holds: the pipelines of earlier sessions keep being
 * found, only the ones of this session past the limit (never saved anyway) are compiled again if the
 * game makes them again. VKBRIDGE_PCACHE_FULL_RELOAD=0: not (the cache grows as before). */

static int full_reload_on(void)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_PCACHE_FULL_RELOAD");
    return !(v && !strcmp(v, "0"));
}

static uint64_t full_ceiling(const vkb_pcache *p) { return p->max + p->max / PC_FULL_SLACK_DIV; }

/* Called by the saver (save_lock held, so the cache stays). The new cache is made beside the old
 * one, from the file and the pre-caching files not yet in it, the way the device's start loads them;
 * with less than twice the file's size free (where a start would not load it) it starts empty and
 * the file is kept as it is (not_loaded: saves only merge into it). */
static void reload(vkb_pcache *p)
{
    vkb_srv_table *t = p->t;
    uint64_t t0 = vkb_hitch_now();
    size_t was = __atomic_load_n(&p->mem_size, __ATOMIC_RELAXED), size = 0;
    pc_ident id = {0};
    pc_map fm = {NULL, 0, 0, 0};
    int load = !p->warm_role && !p->not_loaded;
    if (load) fm = map_file(p->path, p->max, &id);
    uint64_t avail = vkb_memavail_kb();
    int short_mem = fm.data && avail && avail < ((uint64_t)fm.size * 2 >> 10);
    VkPipelineCache nc = short_mem ? VK_NULL_HANDLE : cache_from(t, fm.data, fm.size);
    if (nc) size = fm.size;
    unmap_file(&fm);
    if (!nc) {
        VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
        if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &nc) != VK_SUCCESS) return; /* the next save tries again */
    }
    for (int i = 0; nc && load && !short_mem && i < p->nwarm; i++) {
        pc_map wm = map_file(p->warm[i], p->max, NULL);
        VkPipelineCache tmp = wm.data && size + wm.size <= p->max ? cache_from(t, wm.data, wm.size) : VK_NULL_HANDLE;
        if (tmp && t->real.vkMergePipelineCaches(t->device, nc, 1, &tmp) == VK_SUCCESS) size += wm.size;
        if (tmp) t->real.vkDestroyPipelineCache(t->device, tmp, NULL);
        unmap_file(&wm);
    }
    int locked = 0;
    for (int i = 0; i < PC_SWAP_TRY_MS && !(locked = pthread_rwlock_trywrlock(&p->use) == 0); i++) {
        struct timespec ms = {0, 1000000};
        nanosleep(&ms, NULL);
    }
    if (!locked) {
        t->real.vkDestroyPipelineCache(t->device, nc, NULL);
        return;
    }
    VkPipelineCache old = p->cache;
    p->cache = nc;
    /* what it holds now is the file's (or nothing): its keys are not known here, so it counts and routes as one with no list */
    pthread_mutex_lock(&p->klock);
    p->listed = 0;
    p->route = 0;
    p->nolist = "it went back to its file past the limit";
    ks_free(&p->keys);
    ks_free(&p->pkeys);
    ks_free(&p->ckeys);
    pthread_mutex_unlock(&p->klock);
    pthread_rwlock_unlock(&p->use);
    t->real.vkDestroyPipelineCache(t->device, old, NULL);
    size_t now = 0;
    t->real.vkGetPipelineCacheData(t->device, nc, &now, NULL);
    __atomic_store_n(&p->mem_size, now, __ATOMIC_RELAXED);
    p->saved_size = now;
    p->ov_last = 0;
    if (short_mem) {
        p->not_loaded = 1;
        p->covers = 0;
    } else if (size) {
        p->file = id;
        p->covers = 1; /* as at the start: made from the file (and pre-caching files it lacks) */
    } else {
        p->covers = 0; /* empty: the file (if any) holds what this one lacks */
    }
    p->reloads++;
    /* said the first 3 times, then every 10th (a replay's cache with no room beside the game's file goes back at every save) */
    if (p->reloads > 3 && p->reloads % 10) return;
    char lim[32];
    VKB_INFO("device %u: pipeline cache past its limit (%s) grew to %zu KB in memory, not saved: back to %s (%zu KB) in %.1f ms (%u time%s)", t->id,
             limit_str(lim, p->max), was >> 10,
             short_mem ? "empty, the memory free is under twice the file's size (the file is kept)" : size ? "what the file holds" : "empty", now >> 10,
             (vkb_hitch_now() - t0) / 1e6, p->reloads, p->reloads == 1 ? "" : "s");
}

/* ------------------------------------------------------------------ parking
 * A game makes its pipelines in bursts (RE Village: ~12.7k at the title in under a minute, all found in its cache, then
 * a few hundred per load) and the program's cache sits in the driver between them: its file was 117 MB and the driver
 * held 354-380 MB of caches for the whole session on an 11 GB phone that killed the game for memory (RAMSPLIT-RE8).
 * While memory is low (vkb_mem_low) and no pipeline was made through the device for VKBRIDGE_PCACHE_PARK_S seconds
 * (default 30; 0: never), a cache whose file holds all of it (saved, same size as at that save, the file not changed
 * since) is swapped for an empty one: parked. The first thing after that which needs it (a new pipeline, a cache the app
 * makes or destroys, a save of what the app's own caches made, the device's end) makes it again from the file first,
 * in the time a load takes (RE Village's 117 MB: ~54 ms on a G925), before the pipeline is made: no pipeline that
 * was found before is compiled. Only the program's cache is parked (not rc / side: a cache with new pipelines of this
 * session or a previous generation is never parked), never Steam's pre-caching, a frozen or session-only cache.
 * Making it again stops whoever asked for the pipeline: 79 times in our device logs, 134 ms at the median and 595 ms at most (Lies of
 * P 235 ms, Elden Ring 296 ms frames named for it), 60 of 76 within a minute of the park: an open-world game makes a few pipelines
 * every minute or so and paid for the same cache again and again. So each time it is made again the next park waits four times as
 * long without a pipeline (30 s, 2, 8, 32 minutes). A game that really stops making them still gives the memory back. Only with 14 GB
 * of RAM and more (16 GB devices): on smaller ones Android ends games for memory, and the cache's 145-215 MB count more than a
 * hitch. VKBRIDGE_PCACHE_PARK_BACKOFF=0: always the first wait, 1: the longer ones on any device. */
#define PARK_BACKOFF_RAM_MB 14336u
static int park_s(void)
{
    static int v = -1;
    if (__atomic_load_n(&v, __ATOMIC_RELAXED) < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_PCACHE_PARK_S");
        int s = e && *e ? atoi(e) : 30;
        __atomic_store_n(&v, s >= 0 && s <= 3600 ? s : 30, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&v, __ATOMIC_RELAXED);
}

static int park_backoff(void)
{
    static int v = -1;
    if (__atomic_load_n(&v, __ATOMIC_RELAXED) < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_PCACHE_PARK_BACKOFF");
        __atomic_store_n(&v, e && *e ? strcmp(e, "0") != 0 : vkb_memtotal_mb() >= PARK_BACKOFF_RAM_MB, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&v, __ATOMIC_RELAXED);
}

/* Seconds without a pipeline before this cache is parked (0: never). */
static int park_wait(vkb_pcache *p)
{
    int s = park_s();
    unsigned n = park_backoff() ? __atomic_load_n(&p->remade, __ATOMIC_RELAXED) : 0;
    return s << (2 * (n < 3 ? n : 3));
}

static size_t park_min(void)
{
    static long v = -1;
    if (__atomic_load_n(&v, __ATOMIC_RELAXED) < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_PCACHE_PARK_MIN_KB");
        long kb = e && *e ? atol(e) : 4096;
        __atomic_store_n(&v, kb >= 0 ? kb : 4096, __ATOMIC_RELAXED);
    }
    return (size_t)__atomic_load_n(&v, __ATOMIC_RELAXED) << 10;
}

/* LAZYLOAD. Every device of a program hands the driver all of the program's file at its start, and the driver copies it
 * into the server's heap (~1.15x the file: device 52 gone, "the server's heap -393 MB" for a 340852 KB file). Under a Steam
 * game every process of the game shares that file (pcache_key steam<appid>): on the S10+ with an 8 GB imitation
 * (a G720 8 GB run, RE Village) Wine's explorer.exe (a Zink device that makes no pipeline all session) and RE
 * Village's DXVK device (0 pipelines in 17 s, then destroyed) each took the whole 340852 KB file (432-871 ms, ~393 MB of
 * heap), next to the game's own vkd3d device, during the launch burst the app was killed in. With VKBRIDGE_PCACHE_LAZY_LOAD=1
 * a device whose file would be handed in full starts parked (the park's own state: `cache` empty, the file holding all
 * of it) and the file goes to the driver at the first thing that needs it - a pipeline, an app cache seeded from it or
 * merged into it, a save of the app's caches, Steam's pre-caching taken in - through unpark, as after a park: the same
 * data, before that pipeline is made (nothing found is compiled), its memory check (twice the file free) made then. A
 * device that never makes a pipeline never takes the file. Only mapped files (16 MB and more, local storage): a smaller
 * one costs little. =0: handed at the start, as before. */
/* 1: the switch, 2: unset on a phone under 14 GB of RAM (the default there: a player's 12 GB Poco, RE Village's probe devices
 * 47/49 each copied the 164 MB file into ~190 MB of server heap before the game's own device, 'device 47 gone (destroyed): the
 * server's heap -191 MB'); 0: off (=0, or 14 GB and more: handed at the start). Every RAM size for a day (12-10, s8h4x): a
 * Mali-G925 tablet ABBA showed no RAM saved there (PSS the same, only address space), and the hand-over moved from the start, when the most
 * memory is free, to the first pipeline, where its memory check can leave the session's cache empty (below) - so back to 14 GB. */
#define LAZY_LOAD_RAM_MB 14336u

/* 3: Wine's explorer.exe on every RAM size, the switch unset. It says hello under the game's key, so its Zink device (the
 * desktop window: no pipeline all session, alive all session) shared the game's file and, handed at its start, kept the
 * driver's copy of all of it in the server's heap for the whole session (a 16 GB tablet's RE4 start: the 486780 KB file
 * read and handed for its device, the server's anon 129 -> 688 MB in 3 s before the game's own device; its device never
 * went). Parked from the start like the lazy default: a pipeline it ever makes still gets the file first. */
static int lazy_helper_prog(const char *comm) { return comm && !strcmp(comm, "explorer.exe"); }
static int lazy_load_on(void)
{
    /* read at each device's start (the device's process; the env file as it is then) */
    const char *e = vkb_srv_env("VKBRIDGE_PCACHE_LAZY_LOAD");
    if (e && *e) return strcmp(e, "0") ? 1 : 0;
    uint64_t ram = vkb_memtotal_mb();
    return ram && ram < LAZY_LOAD_RAM_MB ? 2 : 0;
}

/* <file>.atstart: a lazy hand-over of this program's file once found too little memory free at its first use (that session
 * compiled without its cache); from then on the default hands the file at the start, when the most memory is free */
static void atstart_path(const char *vkpc, char *out, size_t cap)
{
    snprintf(out, cap, "%s.atstart", vkpc);
}

/* Whether the app has a cache whose pipelines merge_apps takes in (Zink's EXTERNALLY_SYNCHRONIZED ones are never merged). */
static int apps_to_merge(vkb_pcache *p)
{
    int n = 0;
    pthread_mutex_lock(&p->alock);
    for (pc_app *a = p->apps; a && !n; a = a->next) n = !a->extsync;
    pthread_mutex_unlock(&p->alock);
    return n;
}

/* Makes a parked cache again from its file (no-op when not parked). Called with none of `use` held. With less than
 * twice the file's size free (where a device's start would not load it) or no file, it stays empty and the file is
 * kept as it is (not_loaded: saves only merge into it), as reload() does. why: for its line. */
static void unpark(vkb_pcache *p, const char *why)
{
    if (!__atomic_load_n(&p->parked, __ATOMIC_ACQUIRE)) return;
    vkb_srv_table *t = p->t;
    pthread_mutex_lock(&p->park_mx);
    if (!__atomic_load_n(&p->parked, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&p->park_mx); /* another thread made it again while this one waited */
        return;
    }
    uint64_t t0 = vkb_hitch_now();
    pc_ident id = {0};
    pc_map fm = map_file(p->path, p->max, &id);
    uint64_t avail = vkb_memavail_kb();
    { /* host tests: memory free at this check only, in KB (pcachelazy_test step 9: plenty at the start, short at the first use) */
        const char *k = getenv("VKBRIDGE_TEST_UNPARK_MEMAVAIL_KB");
        if (k && *k) avail = strtoull(k, NULL, 10);
    }
    /* LAZYLOAD's first hand-over: the driver copies ~1.15x the file (the 2x of a re-load after a park is for a second copy beside the
     * old one, which a first hand-over does not have) */
    int lazy_first = p->lazy_start && !p->parks;
    uint64_t need_kb = lazy_first ? ((uint64_t)fm.size * 5 / 4) >> 10 : ((uint64_t)fm.size * 2) >> 10;
    int short_mem = fm.data && avail && avail < need_kb;
    VkPipelineCache nc = fm.data && !short_mem ? cache_from(t, fm.data, fm.size) : VK_NULL_HANDLE;
    size_t from = nc ? fm.size : 0;
    if (lazy_first && short_mem) { /* never twice: the next start of this program hands its file at the start */
        char ap[600];
        atstart_path(p->path, ap, sizeof(ap));
        int fd = open(ap, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0) close(fd);
        VKB_WARN("device %u: pipeline cache %s: its first-use hand-over found %llu MB free, under 1.25 times the file (%zu KB): this session "
                 "compiles without it; the next start of this program hands it at the start (%s)",
                 t->id, p->path, (unsigned long long)(avail >> 10), fm.size >> 10, fd >= 0 ? "<file>.atstart written" : "the marker could not be written");
    }
    unmap_file(&fm);
    int same = nc && ident_same_content(&id, &p->file);
    pthread_rwlock_wrlock(&p->use);
    VkPipelineCache old = VK_NULL_HANDLE;
    if (nc) {
        old = p->cache;
        p->cache = nc;
    }
    if (!same) {
        /* another process wrote the file since (or it could not be read): its keys are not known here */
        pthread_mutex_lock(&p->klock);
        p->listed = 0;
        p->route = 0;
        p->nolist = nc ? "it was made again from a file another process wrote while it was parked" : "it was parked and its file could not be loaded again";
        ks_free(&p->keys);
        ks_free(&p->pkeys);
        ks_free(&p->ckeys);
        ks_free(&p->relist); /* RELIST: found in the file before; not known for this one */
        p->relist_told = 0;
        pthread_mutex_unlock(&p->klock);
    }
    __atomic_store_n(&p->parked, 0, __ATOMIC_RELEASE);
    pthread_rwlock_unlock(&p->use);
    if (old) t->real.vkDestroyPipelineCache(t->device, old, NULL);
    size_t now = 0;
    t->real.vkGetPipelineCacheData(t->device, p->cache, &now, NULL);
    __atomic_store_n(&p->mem_size, now, __ATOMIC_RELAXED);
    p->saved_size = now;
    p->ov_last = 0;
    if (nc) {
        p->file = id;
        p->covers = 1;
        __atomic_add_fetch(&p->handed, (uint64_t)from, __ATOMIC_RELAXED);
    } else {
        p->not_loaded = 1;
        p->covers = 0;
    }
    double ms = (vkb_hitch_now() - t0) / 1e6;
    int first = p->lazy_start && !p->parks; /* LAZYLOAD: its first hand-over, not after a park */
    p->lazy_start = 0;
    if (nc && first)
        VKB_INFO("device %u: pipeline cache %s handed to the driver at its first use %s: %zu KB in %.1f ms (%zu KB in the driver's cache data%s)",
                 t->id, p->path, why, from >> 10, ms, now >> 10, same ? "" : "; the file had changed, its list is not known");
    else if (nc)
        VKB_INFO("device %u: pipeline cache %s made again from its file %s: %zu KB in %.1f ms (%zu KB in the driver's cache data%s)", t->id,
                 p->path, why, from >> 10, ms, now >> 10, same ? "" : "; the file had changed, its list is not known");
    else
        VKB_WARN("device %u: pipeline cache %s NOT made again from its file %s (%s): it stays empty and the file is kept as it is; %.1f ms", t->id,
                 p->path, why, short_mem ? "the memory free is under twice the file's size" : "the file could not be read", ms);
    vkb_hitch_note(t->proc, VKB_HITCH_PCACHE, t0, vkb_hitch_now(), 1, 0);
    if (nc && !first) {
        __atomic_add_fetch(&p->remade, 1, __ATOMIC_RELAXED);
        if (park_s() && park_backoff())
            VKB_INFO("device %u: pipeline cache %s: the next park waits for %d s without a new pipeline (made again %u time%s)", t->id, p->path,
                     park_wait(p), p->remade, p->remade == 1 ? "" : "s");
    }
    pthread_mutex_unlock(&p->park_mx);
}

/* The read / write lock of `use` with the cache not parked (a park between the check and the lock is undone here). */
static void use_rdlock(vkb_pcache *p, const char *why)
{
    pthread_rwlock_rdlock(&p->use);
    while (__builtin_expect(__atomic_load_n(&p->parked, __ATOMIC_ACQUIRE), 0)) {
        pthread_rwlock_unlock(&p->use);
        unpark(p, why);
        pthread_rwlock_rdlock(&p->use);
    }
}

static void use_wrlock(vkb_pcache *p, const char *why)
{
    pthread_rwlock_wrlock(&p->use);
    while (__builtin_expect(__atomic_load_n(&p->parked, __ATOMIC_ACQUIRE), 0)) {
        pthread_rwlock_unlock(&p->use);
        unpark(p, why);
        pthread_rwlock_wrlock(&p->use);
    }
}

static void made_now(vkb_pcache *p) { __atomic_store_n(&p->last_make, mono_s(), __ATOMIC_RELAXED); }

/* Called by the saver (save_lock held) for a cache it did not save this round. */
static void park(vkb_pcache *p, time_t now)
{
    vkb_srv_table *t = p->t;
    int s = park_wait(p);
    if (!s || __atomic_load_n(&p->parked, __ATOMIC_ACQUIRE) || p->warm_role || frozen(p) || p->no_session || p->not_loaded ||
        __atomic_load_n(&p->full, __ATOMIC_RELAXED) || __atomic_load_n(&p->dirty, __ATOMIC_RELAXED) || p->side || !p->file.valid)
        return;
    /* LAZYPIPE: a stand-in made at its first bind would make the cache again on the replay thread (a hitch): not parked while any is unmade */
    if (__atomic_load_n(&p->lazy_hold, __ATOMIC_RELAXED) > 0) return;
    if (now - __atomic_load_n(&p->last_make, __ATOMIC_RELAXED) < s || !vkb_mem_low()) return;
    pthread_mutex_lock(&p->klock);
    size_t nfresh = p->fresh.n;
    pthread_mutex_unlock(&p->klock);
    if (nfresh) return;
    pthread_mutex_lock(&p->park_mx);
    uint64_t t0 = vkb_hitch_now();
    size_t own = 0;
    pc_ident fid;
    /* the file holds all of it: the same size as at its last save or load (caches only grow) and the file as it wrote it */
    if (t->real.vkGetPipelineCacheData(t->device, p->cache, &own, NULL) != VK_SUCCESS || own != p->saved_size || own < park_min() ||
        !ident_stat(p->path, &fid) || !ident_same_content(&fid, &p->file)) {
        pthread_mutex_unlock(&p->park_mx);
        return;
    }
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
    VkPipelineCache nc = VK_NULL_HANDLE;
    if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &nc) != VK_SUCCESS) {
        pthread_mutex_unlock(&p->park_mx);
        return;
    }
    int locked = 0;
    for (int i = 0; i < PC_SWAP_TRY_MS && !(locked = pthread_rwlock_trywrlock(&p->use) == 0); i++) {
        struct timespec ms = {0, 1000000};
        nanosleep(&ms, NULL);
    }
    /* under the lock nothing is being made with it; anything merged or made since the checks keeps it */
    if (!locked || __atomic_load_n(&p->dirty, __ATOMIC_RELAXED) || mono_s() - __atomic_load_n(&p->last_make, __ATOMIC_RELAXED) < s) {
        if (locked) pthread_rwlock_unlock(&p->use);
        t->real.vkDestroyPipelineCache(t->device, nc, NULL);
        pthread_mutex_unlock(&p->park_mx);
        return;
    }
    VkPipelineCache old = p->cache;
    p->cache = nc;
    __atomic_store_n(&p->parked, 1, __ATOMIC_RELEASE);
    pthread_rwlock_unlock(&p->use);
    t->real.vkDestroyPipelineCache(t->device, old, NULL);
    size_t empty = 0;
    t->real.vkGetPipelineCacheData(t->device, nc, &empty, NULL);
    __atomic_store_n(&p->mem_size, empty, __ATOMIC_RELAXED);
    p->parks++;
    VKB_INFO("device %u: pipeline cache %s parked while memory is low and no pipeline was made for %ld s: %zu KB of cache data given back in %.1f ms "
             "(the file holds all of it); made again from its file at the next new pipeline (%u time%s)", t->id, p->path,
             (long)(now - __atomic_load_n(&p->last_make, __ATOMIC_RELAXED)), own >> 10, (vkb_hitch_now() - t0) / 1e6, p->parks,
             p->parks == 1 ? "" : "s");
    pthread_mutex_unlock(&p->park_mx);
}

/* SAVEHOLD (): a background save copies the whole cache out of the driver (vkGetPipelineCacheData, 1-1.6 s for
 * 220 MB on the G720 at low memory), and a create with that cache waits for it in the driver: Lies of P on the X826B
 * (p85 L1 07:59:54-55) waited 1421 ms in one first-bind make that a save of 224 MB spanned; across 193 of our device
 * sessions, creates over 100 ms ended at a background save's end ~10x as often as chance (ER, SH2, RE3, CP, LoP, W3).
 * So the saver starts a due save only in a quiet spell (no create of the device in flight, none in the last
 * VKBRIDGE_PCACHE_SAVE_QUIET_MS = 2000 ms), looks again every 0.25 s, and after VKBRIDGE_PCACHE_SAVE_HOLD_S = 30 s held saves
 * anyway (0: off, as before). A kill loses at most what the normal period and the hold made (compiled again next time).
 * The bound also holds for memory: a full cache's trims (fold's let-go of this session's new pipelines, reload() back to the
 * file) run only in a save, so while creates never stop a cache past its limit grows for one period plus one hold (10 + 30 s;
 * up to 60 + 30 s for caches over PC_SAVE_BIG) before the forced save trims it. The forced save runs in the same pass that ends
 * the hold (save_held clears hold_since and returns 0; nothing else arms it), so the hold cannot start again before it.
 * Worst seen growth 0.8 MB/s (p99 0.52, 479 device logs): ~24 MB more than without the hold, for at most 30 s.
 * VKBRIDGE_TEST_SAVE_LOCK_MS (host tests): a background save holds an imitated driver cache lock that long, and every
 * create waits for it ('test save lock: a create waited N ms'). */
extern unsigned vkb_pcache_save_seq;
static int imi_save_lock_ms = -1;
static pthread_mutex_t imi_save_mx = PTHREAD_MUTEX_INITIALIZER;
static int imi_save_lock(void)
{
    if (__atomic_load_n(&imi_save_lock_ms, __ATOMIC_RELAXED) < 0) {
        const char *e = getenv("VKBRIDGE_TEST_SAVE_LOCK_MS");
        __atomic_store_n(&imi_save_lock_ms, e && *e ? atoi(e) : 0, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&imi_save_lock_ms, __ATOMIC_RELAXED);
}
static void create_begin(vkb_pcache *p)
{
    __atomic_add_fetch(&p->inflight, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&p->last_create_ns, vkb_hitch_now(), __ATOMIC_RELAXED);
    if (__builtin_expect(imi_save_lock() > 0, 0)) {
        uint64_t t0 = vkb_hitch_now();
        pthread_mutex_lock(&imi_save_mx);
        pthread_mutex_unlock(&imi_save_mx);
        double w = (vkb_hitch_now() - t0) / 1e6;
        if (w >= 20) VKB_INFO("test save lock: a create waited %.0f ms", w);
    }
}
static void create_end(vkb_pcache *p)
{
    __atomic_store_n(&p->last_create_ns, vkb_hitch_now(), __ATOMIC_RELAXED);
    __atomic_sub_fetch(&p->inflight, 1, __ATOMIC_RELAXED);
}

static int save_hold_s(void)
{
    static int v = -2;
    if (__atomic_load_n(&v, __ATOMIC_RELAXED) == -2) {
        const char *e = vkb_srv_env_global("VKBRIDGE_PCACHE_SAVE_HOLD_S");
        __atomic_store_n(&v, e && *e ? atoi(e) : 30, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&v, __ATOMIC_RELAXED);
}
static uint64_t save_quiet_ns(void)
{
    static int64_t v = -1;
    if (__atomic_load_n(&v, __ATOMIC_RELAXED) < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_PCACHE_SAVE_QUIET_MS");
        int ms = e && *e ? atoi(e) : 2000;
        __atomic_store_n(&v, (int64_t)(ms > 0 ? ms : 0) * 1000000, __ATOMIC_RELAXED);
    }
    return (uint64_t)__atomic_load_n(&v, __ATOMIC_RELAXED);
}
/* SAVEHOLD: 1 = do not start this due background save now (creates in flight or recent), the saver looks again soon */
static int save_held(vkb_pcache *p, time_t now)
{
    int hs = save_hold_s();
    if (hs <= 0 || p->warm_role) return 0;
    uint64_t ns = vkb_hitch_now(), last = __atomic_load_n(&p->last_create_ns, __ATOMIC_RELAXED);
    int busy = __atomic_load_n(&p->inflight, __ATOMIC_RELAXED) > 0 || (last && ns - last < save_quiet_ns());
    if (busy && !p->hold_since) p->hold_since = now, p->holds++;
    if (busy && now - p->hold_since < hs) return 1;
    if (p->hold_since) {
        double s = (double)(now - p->hold_since);
        p->hold_s_total += s;
        if (s > p->hold_s_max) p->hold_s_max = s;
        if (busy) {
            p->forced++;
            VKB_INFO("device %u: pipeline cache save held %d s while pipelines were made, saved now (forced %u time%s)", p->t->id, hs,
                     p->forced, p->forced == 1 ? "" : "s");
        }
        if (p->holds <= 3 || !(p->holds % 10))
            VKB_INFO("device %u: pipeline cache save waited %.0f s for a quiet spell (no pipeline made for %.1f s; %u hold%s, longest %.0f s)",
                     p->t->id, s, save_quiet_ns() / 1e9, p->holds, p->holds == 1 ? "" : "s", p->hold_s_max);
        p->hold_since = 0;
    }
    return 0;
}

/* VKBRIDGE_PCACHE_LOW_HOLD=<s> (default off; 1 = 300): while the server's own memory-low state is on (vkb_mem_low) and
 * pipelines are still being made through a device (one within park_s()), its background save is held, for at most <s>
 * seconds after its last save. A background save copies the whole cache out of the driver and, merged with what another
 * process saved, holds about three copies of it for a moment (a player's 12 GB phone, Elden Ring: 11 saves of 6-68 MB
 * every ~10 s, all inside the low state, 24 ms -> 1.4 s each as it thrashed, swap 0 free, then the game was killed).
 * The cache stays dirty, so it is saved when the low state ends, when the compiles stop (and park() may then give it
 * back), at the cap, and at the device's end as before. A kill while held loses the pipelines made since the last save
 * (compiled again at the next start). Read once. */
static int low_hold_s(void)
{
    static int v = -1;
    if (__atomic_load_n(&v, __ATOMIC_RELAXED) < 0) {
        const char *e = vkb_srv_env_global("VKBRIDGE_PCACHE_LOW_HOLD");
        int s = e && *e ? atoi(e) : 0;
        if (s == 1) s = 300;
        if (s < 0 || s > 3600) s = 0;
        __atomic_store_n(&v, s, __ATOMIC_RELAXED);
        if (s) VKB_INFO("pipeline caches: background saves held while memory is low and pipelines are being made, at most %d s (VKBRIDGE_PCACHE_LOW_HOLD)", s);
    }
    return __atomic_load_n(&v, __ATOMIC_RELAXED);
}

/* 1: hold this due background save (see low_hold_s), said once per spell; 0: save, and say what was held before. */
static int low_hold(vkb_pcache *p, time_t now)
{
    if (save_held(p, now)) return 1; /* SAVEHOLD (): any memory state, a create in flight or within the quiet spell */
    int max = low_hold_s(), quiet = park_s() ? park_s() : 30;
    int hold = max && !p->warm_role && vkb_mem_low() && now - __atomic_load_n(&p->last_make, __ATOMIC_RELAXED) < quiet &&
               now - p->last_save < max;
    if (hold) {
        if (!p->low_held++) {
            p->low_held_at = now;
            VKB_INFO("device %u: pipeline cache %s: background saves held while memory is low and pipelines are being made "
                     "(saved again when memory recovers, the compiles stop, after %d s, or at the device's end)", p->t->id, p->path, max);
        }
        return 1;
    }
    if (p->low_held) {
        VKB_INFO("device %u: pipeline cache %s saved again after %u held save%s over %ld s (%s)", p->t->id, p->path, p->low_held,
                 p->low_held == 1 ? "" : "s", (long)(now - p->low_held_at),
                 !vkb_mem_low() ? "memory is no longer low" : now - p->last_save >= max ? "the hold's limit" : "no pipeline made lately");
        p->low_held = 0, p->low_held_at = 0;
    }
    return 0;
}

static void *saver(void *arg)
{
    (void)arg;
    vkb_cores_plain_thread();
    (void)low_hold_s(); /* its line at the start, when on */
    int held_any = 0;
    for (;;) {
        struct timespec ts = {(time_t)save_period(), 0};
        if (held_any) ts.tv_sec = 0, ts.tv_nsec = 250000000; /* SAVEHOLD: a held save looks again soon */
        nanosleep(&ts, NULL);
        int was_held = held_any;
        held_any = 0;
        /* A cache is unlinked under pc_lock but freed only under save_lock (device_destroy), so
         * with save_lock held every cache reached through the list stays valid; pc_lock is taken
         * only to step, and a new device does not wait for a save. */
        pthread_mutex_lock(&save_lock);
        time_t now = mono_s();
        pthread_mutex_lock(&pc_lock);
        vkb_pcache *p = pc_list;
        pthread_mutex_unlock(&pc_lock);
        while (p) {
            if (was_held && !p->hold_since) { /* a quick look: only the held saves */
                pthread_mutex_lock(&pc_lock);
                p = p->next;
                pthread_mutex_unlock(&pc_lock);
                continue;
            }
            if (__atomic_load_n(&p->dirty, __ATOMIC_RELAXED) && save_due(p, now) && low_hold(p, now)) {
                /* held (low_hold, SAVEHOLD inside it): stays dirty; not parked either (park() never parks a dirty cache) */
                if (p->hold_since) held_any = 1;
            } else if (__atomic_load_n(&p->dirty, __ATOMIC_RELAXED) && save_due(p, now) && !lost_skip(p, "in the background")) {
                if (imi_save_lock() > 0) pthread_mutex_lock(&imi_save_mx);
                if (imi_save_lock() > 0) { struct timespec im = {imi_save_lock() / 1000, (imi_save_lock() % 1000) * 1000000L}; nanosleep(&im, NULL); }
                unpark(p, "to save what the app's own caches made"); /* (parked caches are never dirty from our pipelines) */
                if (!p->warm_role) fold(p); /* this session's new pipelines: beside the file's, or a new generation */
                if (!p->warm_role) merge_apps(p, 0); /* a pre-caching device's go into what it saves (save_warm) */
                __atomic_add_fetch(&vkb_pcache_save_seq, 1, __ATOMIC_RELEASE);
                save(p, "in the background", 0);
                __atomic_add_fetch(&vkb_pcache_save_seq, 1, __ATOMIC_RELEASE);
                if (imi_save_lock() > 0) pthread_mutex_unlock(&imi_save_mx);
                p->last_save = now;
                if (__atomic_load_n(&p->full, __ATOMIC_RELAXED) && full_reload_on() &&
                    __atomic_load_n(&p->mem_size, __ATOMIC_RELAXED) > full_ceiling(p))
                    reload(p);
            } else {
                park(p, now);
            }
            if (p->ov_on && (__atomic_load_n(&p->ov_dirty, __ATOMIC_RELAXED) || __atomic_load_n(&p->ov_miss_dirty, __ATOMIC_RELAXED)) &&
                !lost_skip(p, "in the background"))
                ov_save(p, "in the background");
            if (p->conv && __atomic_load_n(&p->conv_dirty, __ATOMIC_RELAXED)) conv_save(p, "in the background");
            danger_check(p);
            pthread_mutex_lock(&pc_lock);
            p = p->next;
            pthread_mutex_unlock(&pc_lock);
        }
        pthread_mutex_unlock(&save_lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ wrappers */

static void app_used(vkb_pcache *p, VkPipelineCache cache)
{
    pthread_mutex_lock(&p->alock);
    for (pc_app *a = p->apps; a; a = a->next) {
        if (a->cache != cache) continue;
        if (!a->extsync) {
            a->used = 1;
            __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
        }
        break;
    }
    pthread_mutex_unlock(&p->alock);
}

/* A pipeline batch the app made without a cache of its own, through ours: keyed, routed (found: the program's cache or
 * the previous generation's; new: rc while the file is listed) and counted (see "pipeline keys"). */
/* ------------------------------------------------------------------ SHAREPIPE (see sp_on) */
typedef struct sp_ent {
    uint64_t hash;
    VkPipeline real;
    uint32_t refs; /* app handles alive: the first create's real handle and every stand-in */
} sp_ent;
typedef struct sp_alias {
    sp_ent *e;
} sp_alias;
#define SP_DEAD (~0ull)
static uint64_t *spm_slot(struct sp_map *m, uint64_t k, int add)
{
    if (!k || k == SP_DEAD) return NULL;
    if (add && (m->n + 1) * 4 >= m->cap * 3) {
        uint32_t nc = m->cap ? m->cap * 2 : 256;
        uint64_t *nk = calloc(nc, sizeof(*nk)), *nv = calloc(nc, sizeof(*nv));
        if (!nk || !nv) {
            free(nk), free(nv);
            return NULL;
        }
        uint32_t live = 0;
        for (uint32_t i = 0; i < m->cap; i++)
            if (m->k[i] && m->k[i] != SP_DEAD) {
                uint32_t j = (uint32_t)((m->k[i] * 0x9E3779B97F4A7C15ull) >> 32) & (nc - 1);
                while (nk[j]) j = (j + 1) & (nc - 1);
                nk[j] = m->k[i], nv[j] = m->v[i], live++;
            }
        free(m->k), free(m->v);
        m->k = nk, m->v = nv, m->cap = nc, m->n = live;
    }
    if (!m->cap) return NULL;
    uint64_t *tomb = NULL;
    for (uint32_t j = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 32) & (m->cap - 1);; j = (j + 1) & (m->cap - 1)) {
        if (m->k[j] == k) return &m->v[j];
        if (m->k[j] == SP_DEAD && !tomb) tomb = &m->k[j];
        if (!m->k[j]) {
            if (!add) return NULL;
            uint64_t *ks = tomb ? tomb : &m->k[j];
            if (!tomb) m->n++;
            *ks = k;
            m->v[ks - m->k] = 0;
            return &m->v[ks - m->k];
        }
    }
}
static uint64_t spm_get(struct sp_map *m, uint64_t k)
{
    uint64_t *v = spm_slot(m, k, 0);
    return v ? *v : 0;
}
static void spm_del(struct sp_map *m, uint64_t k)
{
    uint64_t *v = spm_slot(m, k, 0);
    if (v) m->k[v - m->v] = SP_DEAD, *v = 0;
}
static void spm_free(struct sp_map *m)
{
    free(m->k), free(m->v);
    memset(m, 0, sizeof(*m));
}
/* a stand-in's real pipeline, else the handle itself (splock not held) */
static VkPipeline sp_real(vkb_pcache *p, VkPipeline h)
{
    if (!p || !p->sp_on || !h) return h;
    pthread_mutex_lock(&p->splock);
    sp_alias *a = (sp_alias *)(uintptr_t)spm_get(&p->sp_alias, (uint64_t)(uintptr_t)h);
    VkPipeline r = a ? a->e->real : h;
    pthread_mutex_unlock(&p->splock);
    return r;
}
static void sp_line(vkb_pcache *p, int end) /* splock held */
{
    uint64_t tot = p->sp_creates;
    for (int i = 1; i < 6; i++) tot += p->sp_not[i];
    if (!end && tot == p->sp_told) return;
    uint64_t now = vkb_hitch_now();
    if (!end && now - p->sp_told_ns < 30000000000ull) return;
    p->sp_told = tot, p->sp_told_ns = now;
    if (!tot) return;
    uint64_t apps = 0, live = 0;
    for (uint32_t i = 0; i < p->sp_byreal.cap; i++)
        if (p->sp_byreal.k[i] && p->sp_byreal.k[i] != SP_DEAD) apps += ((sp_ent *)(uintptr_t)p->sp_byreal.v[i])->refs, live++;
    VKB_INFO("shared pipelines, device %u: %llu of %llu creates shared (%llu live driver pipelines serve %llu app pipelines), ~%.1f MB not made "
             "(at 32 KB a pipeline, pipemem G720; VKBRIDGE_SHARE_PIPES=0: off); not tried: %llu in batches, %llu flags, %llu library/feedback, "
             "%llu flags2, %llu unkeyed%s", p->t->id, (unsigned long long)p->sp_shared,
             (unsigned long long)p->sp_creates, (unsigned long long)live, (unsigned long long)apps, p->sp_shared * 32.0 / 1024,
             (unsigned long long)p->sp_not[4], (unsigned long long)p->sp_not[1], (unsigned long long)p->sp_not[2], (unsigned long long)p->sp_not[3],
             (unsigned long long)p->sp_not[5], end ? " (device end)" : "");
}
static void VKAPI_CALL pc_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline pipe)
{
    vkb_pcache *p = cur();
    p->bind_pipe(cb, bp, sp_real(p, pipe));
}
static void VKAPI_CALL pc_DestroyPipeline(VkDevice device, VkPipeline pipe, const VkAllocationCallbacks *a)
{
    vkb_pcache *p = cur();
    if (!pipe || !p->sp_on) {
        p->destroy_pipe(device, pipe, a);
        return;
    }
    VkPipeline kill = VK_NULL_HANDLE;
    int known = 0;
    pthread_mutex_lock(&p->splock);
    sp_alias *al = (sp_alias *)(uintptr_t)spm_get(&p->sp_alias, (uint64_t)(uintptr_t)pipe);
    sp_ent *e = al ? al->e : (sp_ent *)(uintptr_t)spm_get(&p->sp_byreal, (uint64_t)(uintptr_t)pipe);
    if (e) {
        known = 1;
        if (al) spm_del(&p->sp_alias, (uint64_t)(uintptr_t)pipe), free(al);
        if (!--e->refs) { /* the last app handle of it: the driver pipeline goes */
            kill = e->real;
            spm_del(&p->sp_byreal, (uint64_t)(uintptr_t)e->real);
            if ((sp_ent *)(uintptr_t)spm_get(&p->sp_byhash, e->hash) == e) spm_del(&p->sp_byhash, e->hash);
            free(e);
        }
    }
    pthread_mutex_unlock(&p->splock);
    if (!known) p->destroy_pipe(device, pipe, a);
    else if (kill) p->destroy_pipe(device, kill, a);
}

/* ------------------------------------------------------------------ LAZYPIPE count mode (see lz_on) */
/* The whole create info, encoded as the wire sends it (every structure, layout / render pass handles included), with each
 * stage's module replaced by its code's hash (a program that makes a module per pipeline from the same code repeats too)
 * and the derivative fields left out: two creates with the same hash could share one driver pipeline. klock held (mods). */
static uint64_t ex_hash(vkb_pcache *p, int compute, const void *ci)
{
    vkb_enc e;
    vkb_enc_init(&e);
    if (compute) {
        VkComputePipelineCreateInfo c = *(const VkComputePipelineCreateInfo *)ci;
        c.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT, c.basePipelineHandle = VK_NULL_HANDLE, c.basePipelineIndex = -1;
        uint64_t ch = mm_get(&p->mods, (uint64_t)(uintptr_t)c.stage.module);
        if (ch) c.stage.module = (VkShaderModule)(uintptr_t)ch;
        vkb_enc_VkComputePipelineCreateInfo(&e, &c);
    } else {
        VkGraphicsPipelineCreateInfo c = *(const VkGraphicsPipelineCreateInfo *)ci;
        VkPipelineShaderStageCreateInfo st[8];
        if (c.stageCount > 8 || (c.stageCount && !c.pStages)) {
            vkb_enc_free(&e);
            return 0;
        }
        for (uint32_t i = 0; i < c.stageCount; i++) {
            st[i] = c.pStages[i];
            uint64_t ch = mm_get(&p->mods, (uint64_t)(uintptr_t)st[i].module);
            if (ch) st[i].module = (VkShaderModule)(uintptr_t)ch;
        }
        if (c.stageCount) c.pStages = st;
        c.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT, c.basePipelineHandle = VK_NULL_HANDLE, c.basePipelineIndex = -1;
        vkb_enc_VkGraphicsPipelineCreateInfo(&e, &c);
    }
    uint64_t h = 0;
    if (!e.oom && e.buf) h = kmix(PC_FNV_OFF, e.buf, e.len);
    vkb_enc_free(&e);
    return h ? h : (e.oom ? 0 : 1);
}

#define LZ_FOUND 1u
#define LZ_NEW 2u
#define LZ_BOUND 4u
/* RAMCENSUS (server_ramcensus.c, VKBRIDGE_RAM_CENSUS=1): the app's create seen as graphics / compute, destroyed, and an entry the
 * census put itself (a create the count did not record: its binds are marked, never counted on the line) */
#define LZ_CGFX 8u
#define LZ_CCOMP 16u
#define LZ_GONE 32u
#define LZ_CONLY 64u
_Static_assert(LZ_BOUND == VKB_PCC_BOUND && LZ_CGFX == VKB_PCC_GRAPHICS && LZ_CCOMP == VKB_PCC_COMPUTE, "census flags");
static int64_t lz_find(const vkb_pcache *p, uint64_t h) /* lzlock held; -1: not there */
{
    if (!p->lz_cap || !h) return -1;
    uint32_t j = (uint32_t)((h * 0x9E3779B97F4A7C15ull) >> 32) & (p->lz_cap - 1);
    while (p->lz_h[j] && p->lz_h[j] != h) j = (j + 1) & (p->lz_cap - 1);
    return p->lz_h[j] == h ? (int64_t)j : -1;
}
static void lz_put(vkb_pcache *p, uint64_t h, uint8_t f) /* lzlock held */
{
    if (!h) return;
    if ((p->lz_n + 1) * 4 >= p->lz_cap * 3) {
        uint32_t nc = p->lz_cap ? p->lz_cap * 2 : 1u << 12;
        if (nc > (1u << 22)) return; /* 4M handles: stop recording (the counts go on) */
        uint64_t *nh = calloc(nc, sizeof(*nh));
        uint8_t *nf = calloc(nc, 1);
        if (!nh || !nf) {
            free(nh), free(nf);
            return;
        }
        for (uint32_t i = 0; i < p->lz_cap; i++)
            if (p->lz_h[i]) {
                uint32_t j = (uint32_t)((p->lz_h[i] * 0x9E3779B97F4A7C15ull) >> 32) & (nc - 1);
                while (nh[j]) j = (j + 1) & (nc - 1);
                nh[j] = p->lz_h[i], nf[j] = p->lz_f[i];
            }
        free(p->lz_h), free(p->lz_f);
        p->lz_h = nh, p->lz_f = nf, p->lz_cap = nc;
    }
    uint32_t j = (uint32_t)((h * 0x9E3779B97F4A7C15ull) >> 32) & (p->lz_cap - 1);
    while (p->lz_h[j] && p->lz_h[j] != h) j = (j + 1) & (p->lz_cap - 1);
    if (!p->lz_h[j]) p->lz_n++;
    p->lz_h[j] = h, p->lz_f[j] = f; /* a handle the driver gave again after a destroy starts over */
    __atomic_add_fetch(&p->lz_gen, 1, __ATOMIC_RELEASE);
}

static void lz_line(vkb_pcache *p, int end) /* lzlock held */
{
    if (!end && p->lz_c + p->lz_bound == p->lz_told) return;
    uint64_t now = vkb_hitch_now();
    if (!end && now - p->lz_told_ns < 30000000000ull) return;
    p->lz_told = p->lz_c + p->lz_bound, p->lz_told_ns = now;
    if (!p->lz_c) return;
    uint64_t keys = p->lz_keyed - p->lz_rep;
    char ex[40] = "";
    if (p->lz_exact) snprintf(ex, sizeof(ex), ", %llu exact", (unsigned long long)p->lz_xrep);
    VKB_INFO("lazy pipelines (count), device %u: %llu creates: %llu keyed (%llu key%s, %llu repeats%s), found %llu, new %llu, app cache %llu, "
             "unkeyed %llu; bound %llu (found %llu, new %llu); found and never bound %llu%s", p->t->id, (unsigned long long)p->lz_c,
             (unsigned long long)p->lz_keyed, (unsigned long long)keys, keys == 1 ? "" : "s", (unsigned long long)p->lz_rep, ex,
             (unsigned long long)p->lz_found, (unsigned long long)p->lz_new, (unsigned long long)p->lz_app,
             (unsigned long long)(p->lz_c - p->lz_keyed - p->lz_app), (unsigned long long)p->lz_bound, (unsigned long long)p->lz_bfound,
             (unsigned long long)p->lz_bnew, (unsigned long long)(p->lz_found - p->lz_bfound), end ? " (device end)" : "");
}

/* creates that did not go through pc_make's keys (an app's cache: app 1) */
static void lz_other(vkb_pcache *p, uint32_t n, int app, const VkPipeline *out, VkResult r)
{
    if (!p || !p->lz_on || vkb_pcache_lazy_making) return;
    pthread_mutex_lock(&p->lzlock);
    p->lz_c += n;
    if (app) p->lz_app += n;
    for (uint32_t i = 0; r == VK_SUCCESS && i < n; i++) lz_put(p, (uint64_t)out[i], 0);
    lz_line(p, 0);
    pthread_mutex_unlock(&p->lzlock);
}

/* SRVCALL: handles this thread saw counted as bound, while lz_gen is unchanged (no lz_put since): a bind of one changes no count,
 * so it skips the lock (the count line is then said at the next new bind or create instead) */
#define LZC_N 64
static __thread struct {
    vkb_pcache *p;
    uint64_t g, h;
} lzc[LZC_N];

static void lz_bind(vkb_pcache *p, uint64_t h)
{
    unsigned k = (unsigned)((h * 0x9E3779B97F4A7C15ull) >> 58) & (LZC_N - 1);
    uint64_t g = 0;
    if (p->lz_fast) {
        g = __atomic_load_n(&p->lz_gen, __ATOMIC_ACQUIRE);
        if (lzc[k].p == p && lzc[k].h == h && lzc[k].g == g) return;
    }
    int bound = 0;
    pthread_mutex_lock(&p->lzlock);
    if (p->lz_cap) {
        uint32_t j = (uint32_t)((h * 0x9E3779B97F4A7C15ull) >> 32) & (p->lz_cap - 1);
        while (p->lz_h[j] && p->lz_h[j] != h) j = (j + 1) & (p->lz_cap - 1);
        if (p->lz_h[j] == h && !(p->lz_f[j] & LZ_BOUND)) {
            p->lz_f[j] |= LZ_BOUND;
            if (!(p->lz_f[j] & LZ_CONLY)) { /* one the census put (RAMCENSUS) leaves the count line as it was */
                p->lz_bound++;
                if (p->lz_f[j] & LZ_FOUND) p->lz_bfound++;
                if (p->lz_f[j] & LZ_NEW) p->lz_bnew++;
            }
        }
        bound = p->lz_h[j] == h && (p->lz_f[j] & LZ_BOUND);
    }
    lz_line(p, 0);
    pthread_mutex_unlock(&p->lzlock);
    if (p->lz_fast && bound) lzc[k].p = p, lzc[k].h = h, lzc[k].g = g; /* g read before the lock: an lz_put since misses next time */
}

/* a create that may share (SHAREPIPE): no library, derivative, compile-required or creation-feedback parts. 0 = may share;
 * 1 = its flags, 2 = a library / creation-feedback structure, 3 = its VkPipelineCreateFlags2 (counted apart on the line) */
static int sp_eligible(int compute, const void *ci)
{
    const VkPipelineCreateFlags bad = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_DERIVATIVE_BIT |
                                      VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT;
    VkPipelineCreateFlags f = compute ? ((const VkComputePipelineCreateInfo *)ci)->flags : ((const VkGraphicsPipelineCreateInfo *)ci)->flags;
    const VkBaseInStructure *b = compute ? ((const VkComputePipelineCreateInfo *)ci)->pNext : ((const VkGraphicsPipelineCreateInfo *)ci)->pNext;
    const VkPipelineCreateFlags2KHR bad2 = VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_2_DERIVATIVE_BIT_KHR |
                                           VK_PIPELINE_CREATE_2_ALLOW_DERIVATIVES_BIT_KHR | VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_KHR |
                                           VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR | VK_PIPELINE_CREATE_2_CAPTURE_STATISTICS_BIT_KHR |
                                           VK_PIPELINE_CREATE_2_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
    if (f & bad) return 1;
    for (; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR || b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) return 2;
        /* vkd3d chains the flags2 structure on maintenance5 drivers (RE8 S10+ 11-20: 0 of 2234 shared while it was refused):
         * allowed unless it asks for one of the parts above */
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR && (((const VkPipelineCreateFlags2CreateInfoKHR *)b)->flags & bad2)) return 3;
    }
    return 0;
}

static VkResult pc_make(vkb_pcache *p, int compute, VkDevice device, uint32_t n, const void *ci, const VkAllocationCallbacks *a,
                        VkPipeline *out)
{
    uint64_t kb[8], *keys = n <= 8 ? kb : calloc(n, sizeof(*keys));
    for (uint32_t i = 0; keys && i < n; i++)
        keys[i] = compute ? key_comp(p, &((const VkComputePipelineCreateInfo *)ci)[i]) : key_gfx(p, &((const VkGraphicsPipelineCreateInfo *)ci)[i]);
    /* SHAREPIPE: a byte-identical create of a live pipeline gets a stand-in, no driver call */
    uint64_t sp_xh = 0;
    int sp_why = p->sp_on ? (n != 1 ? 4 : !keys || !keys[0] ? 5 : sp_eligible(compute, ci)) : -1;
    if (sp_why > 0) { /* not tried: counted by reason for the line */
        pthread_mutex_lock(&p->splock);
        p->sp_not[sp_why] += n;
        sp_line(p, 0);
        pthread_mutex_unlock(&p->splock);
    }
    if (sp_why == 0) {
        pthread_mutex_lock(&p->klock);
        sp_xh = ex_hash(p, compute, ci);
        pthread_mutex_unlock(&p->klock);
        if (sp_xh) {
            pthread_mutex_lock(&p->splock);
            p->sp_creates++;
            sp_ent *e = (sp_ent *)(uintptr_t)spm_get(&p->sp_byhash, sp_xh);
            sp_alias *al = e ? calloc(1, sizeof(*al)) : NULL;
            uint64_t *slot = al ? spm_slot(&p->sp_alias, (uint64_t)(uintptr_t)al, 1) : NULL;
            if (slot) {
                al->e = e, e->refs++, *slot = (uint64_t)(uintptr_t)al;
                p->sp_shared++;
                sp_line(p, 0);
                pthread_mutex_unlock(&p->splock);
                out[0] = (VkPipeline)(uintptr_t)al;
                if (p->lz_on) { /* the count mode sees it as what it is: a found repeat (its binds count on the stand-in) */
                    pthread_mutex_lock(&p->lzlock);
                    p->lz_c++, p->lz_keyed++, p->lz_rep++, p->lz_found++;
                    if (p->lz_exact) p->lz_xrep++;
                    lz_put(p, (uint64_t)(uintptr_t)al, LZ_FOUND);
                    lz_line(p, 0);
                    pthread_mutex_unlock(&p->lzlock);
                }
                if (keys != kb) free(keys);
                return VK_SUCCESS;
            }
            free(al);
            sp_line(p, 0);
            pthread_mutex_unlock(&p->splock);
        }
    }
    uint64_t t0 = vkb_hitch_now();
    use_rdlock(p, "for a new pipeline");
    int where = 0; /* 0: the program's cache, 1: rc, 2: side, 3: the overflow */
    if (keys && p->route && p->rc) {
        pthread_mutex_lock(&p->klock);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t k = keys[i];
            int w = !k || ks_has(&p->keys, k) ? 0 : p->side && ks_has(&p->sidekeys, k) ? 2 : 1;
            if (i && w != where) {
                where = 0; /* a batch of mixed ones goes as before */
                break;
            }
            where = w;
        }
        pthread_mutex_unlock(&p->klock);
    } else if (keys && p->ov_on && __atomic_load_n(&p->ov_state, __ATOMIC_ACQUIRE) >= 0) {
        /* the overflow (see "the overflow"): a key it holds, or one noted as compiled past the full file at an earlier start */
        int ofull = __atomic_load_n(&p->ov_full, __ATOMIC_RELAXED);
        pthread_mutex_lock(&p->klock);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t k = keys[i];
            int w = k && (ks_has(&p->ovkeys, k) || (!ofull && ks_has(&p->ovwant, k))) ? 3 : 0;
            if (i && w != where) {
                where = 0; /* a batch of mixed ones goes as before */
                break;
            }
            where = w;
        }
        pthread_mutex_unlock(&p->klock);
        if (where == 3 && !__atomic_load_n(&p->ov_state, __ATOMIC_ACQUIRE)) ov_load(p);
        if (where == 3 && __atomic_load_n(&p->ov_state, __ATOMIC_ACQUIRE) != 1) where = 0;
    }
    VkPipelineCache c = where == 3 ? p->ovc : where == 1 ? p->rc : where == 2 ? p->side : p->cache;
    int imi = __builtin_expect(__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0, 0);
    if (imi && !keys && where != 2) __atomic_add_fetch(&p->imi_grow, n, __ATOMIC_RELAXED);
    if (where == 3) __atomic_store_n(&p->ov_dirty, 1, __ATOMIC_RELAXED);
    else if (where != 2) __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
    /* a derivative whose base is a stand-in: the base given down is the real pipeline */
    void *bcopy = NULL;
    if (p->sp_on)
        for (uint32_t i = 0; i < n; i++) {
            VkPipeline base = compute ? ((const VkComputePipelineCreateInfo *)ci)[i].basePipelineHandle : ((const VkGraphicsPipelineCreateInfo *)ci)[i].basePipelineHandle;
            VkPipeline rb = sp_real(p, base);
            if (rb == base) continue;
            size_t sz = compute ? sizeof(VkComputePipelineCreateInfo) : sizeof(VkGraphicsPipelineCreateInfo);
            if (!bcopy && (bcopy = malloc(sz * n))) memcpy(bcopy, ci, sz * n), ci = bcopy;
            if (bcopy) {
                if (compute) ((VkComputePipelineCreateInfo *)bcopy)[i].basePipelineHandle = rb;
                else ((VkGraphicsPipelineCreateInfo *)bcopy)[i].basePipelineHandle = rb;
            }
        }
    VkResult r = compute ? p->create_compute(device, c, n, (const VkComputePipelineCreateInfo *)ci, a, out)
                         : p->create_gfx(device, c, n, (const VkGraphicsPipelineCreateInfo *)ci, a, out);
    pthread_rwlock_unlock(&p->use);
    if (r == VK_SUCCESS && sp_xh && out[0]) { /* the first of its create info: registered for later repeats */
        sp_ent *e = calloc(1, sizeof(*e));
        pthread_mutex_lock(&p->splock);
        uint64_t *hs = e ? spm_slot(&p->sp_byhash, sp_xh, 1) : NULL, *rs = hs ? spm_slot(&p->sp_byreal, (uint64_t)(uintptr_t)out[0], 1) : NULL;
        if (rs) {
            e->hash = sp_xh, e->real = out[0], e->refs = 1;
            if (!*hs) *hs = (uint64_t)(uintptr_t)e;
            *rs = (uint64_t)(uintptr_t)e;
            e = NULL;
        }
        pthread_mutex_unlock(&p->splock);
        free(e);
    }
    int lz_count = p->lz_on && !vkb_pcache_lazy_making && !vkb_bg_compile; /* a stand-in made at its first bind was counted at its create; the
                                                                           * recipe replay's are not the game's */
    uint8_t lzk[8], *lzc = lz_count && keys && r == VK_SUCCESS ? (n <= 8 ? lzk : calloc(n, 1)) : NULL;
    if (r == VK_SUCCESS && keys) {
        double ms0 = (vkb_hitch_now() - t0) / 1e6 / (n ? n : 1), slow = slow_ms();
        int imi_slow = imi_slow_unheld();
        pthread_mutex_lock(&p->klock);
        for (uint32_t i = 0; i < n; i++) {
            uint64_t k = keys[i];
            double ms = !imi_slow ? ms0 : k && (ks_has(&imi_held, k) || (where == 3 && ks_has(&p->ovkeys, k))) ? 0 : slow + 1e6; /* (host tests) */
            /* count mode: found = a cache already held it at this create (no compile); a repeat = its key made before here */
            if (lzc) lzc[i] = !k ? 0 : (ks_has(&p->keys, k) || ks_has(&p->fresh, k) || ks_has(&p->sidekeys, k) || ks_has(&p->pkeys, k) || ks_has(&p->ckeys, k) || ks_has(&p->ovkeys, k) ? LZ_FOUND : LZ_NEW) | (k && ks_has(&p->seen, k) ? 0x80 : 0);
            if (lzc && k && p->lz_exact) { /* exact: the whole create info made before here */
                uint64_t xh = ex_hash(p, compute, compute ? (const void *)&((const VkComputePipelineCreateInfo *)ci)[i] : (const void *)&((const VkGraphicsPipelineCreateInfo *)ci)[i]);
                if (xh && !ks_add(&p->lz_xseen, xh)) lzc[i] |= 0x40;
            }
            if (k && vkb_bg_compile) {
                p->n_warm++; /* the recipe replay: not this session's (the game's) count */
            } else if (k && ks_add(&p->seen, k)) {
                if (ms >= slow) p->n_slow++;
                else p->n_fast++;
                /* RELIST: a first build of the key under the slow mark is a find (in the file); a compile never is */
                if (p->relist_on && !p->listed && ms < slow && !ks_has(&p->pkeys, k)) ks_add(&p->relist, k);
                /* the overflow: found in it or built into it; a slow first build into the program's cache is pending (save_body) */
                if (where == 3) {
                    if (ks_has(&p->ovkeys, k)) p->ov_found++;
                    else p->ov_built++;
                } else if (where == 0 && p->ov_on && !p->route && ms >= slow) {
                    ks_add(&p->ovpend, k);
                }
                if (ks_has(&p->keys, k) || ks_has(&p->fresh, k) || ks_has(&p->sidekeys, k)) {
                    p->n_hit++;
                    if (ms >= slow) p->n_hit_slow++;
                } else
                    p->n_new++;
            }
            /* the imitated growth: only what is new to the cache it went into (a found one adds nothing, as in a driver) */
            int grew = where == 1 ? ks_add(&p->fresh, k) || !k : where == 0 ? ks_add(&p->keys, k) || !k : where == 3 ? ks_add(&p->ovkeys, k) : 0;
            if (grew && where == 3) __atomic_store_n(&p->ov_miss_dirty, 1, __ATOMIC_RELAXED); /* a wanted one is in it now */
            if (grew && imi && k && where != 3 && !p->listed && __atomic_load_n(&imi_held_on, __ATOMIC_RELAXED) > 0 && ks_has(&imi_held, k)) grew = 0;
            if (imi && grew) __atomic_add_fetch(where == 3 ? &p->ov_imi : where ? &p->imi_rc : &p->imi_grow, 1, __ATOMIC_RELAXED);
        }
        pthread_mutex_unlock(&p->klock);
    }
    if (lz_count) {
        pthread_mutex_lock(&p->lzlock);
        p->lz_c += n;
        for (uint32_t i = 0; lzc && i < n; i++) {
            uint8_t f = lzc[i] & 3;
            if (!f) continue;
            p->lz_keyed++;
            if (lzc[i] & 0x80) p->lz_rep++;
            if (lzc[i] & 0x40) p->lz_xrep++;
            if (f == LZ_FOUND) p->lz_found++;
            else p->lz_new++;
            lz_put(p, (uint64_t)out[i], f);
        }
        for (uint32_t i = 0; !lzc && r == VK_SUCCESS && i < n; i++) lz_put(p, (uint64_t)out[i], 0);
        lz_line(p, 0);
        pthread_mutex_unlock(&p->lzlock);
    }
    if (lzc && lzc != lzk) free(lzc);
    free(bcopy);
    if (keys != kb) free(keys);
    return r;
}

/* ------------------------------------------------------------------ app caches made empty
 * An app cache made empty used to be seeded with the program's cache, but only the first PC_SEED_CACHES and only while the
 * program's data was at most PC_SEED_MAX (8 MB), and the driver looks only in the cache a create names. No Man's Sky (native
 * Vulkan) makes every pipeline with an empty cache of its own and keeps no file of its own (its GAMEDATA/SHADERCACHE stays
 * empty): its program file was 26-35 MB, so its cache started empty at every launch, and each load compiled the same ~800
 * pipelines again (X820, Mali-G720 r44p1, creation feedback: '803 not found (compiled), driver 26313.3 ms in all') while what
 * they compiled was merged into the program's file and saved, never to be found by it (the file grew ~0.3 MB a load).
 * Now pipelines made with an app cache that was made empty (no data, or no more than an empty cache's header: what such a
 * cache gives back to an app that keeps its own file) are made as those made without a cache: with the program's cache, keyed,
 * found or kept and saved like DXVK's. The app's cache itself stays as made (empty): its data, merges and destroy work on it as
 * before. Not routed: EXTERNALLY_SYNCHRONIZED ones (Zink, its own disk cache), caches made with data of the app's own (that
 * data is what the app keeps; those creates use it as before), Steam's pre-caching devices (save_warm), a device with no
 * session cache (no_session). The creates come from any thread at once as DXVK's do (pc_make: `use` read-locked, its sets
 * under klock). VKBRIDGE_PCACHE_ROUTE=0: as before. */
static int route_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = vkb_srv_env("VKBRIDGE_PCACHE_ROUTE");
        on = !(v && !strcmp(v, "0"));
    }
    return on;
}

/* 1: the app cache is one made empty, routed to the program's cache */
static int app_routed(vkb_pcache *p, VkPipelineCache cache)
{
    int r = 0;
    pthread_mutex_lock(&p->alock);
    for (pc_app *a = p->apps; a; a = a->next)
        if (a->cache == cache) {
            r = a->route;
            break;
        }
    pthread_mutex_unlock(&p->alock);
    return r;
}

static VkResult VKAPI_CALL pc_CreateGraphicsPipelines_in(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                      const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                      VkPipeline *out)
{
    vkb_pcache *p = cur();
    made_now(p); /* a burst: no park now (park) */
    __atomic_add_fetch(&pc_made, n, __ATOMIC_RELAXED);
    /* (pc_make counts its own: into rc or the program's cache) */
    if (__builtin_expect(__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0, 0) && (cache || p->warm_role || frozen(p)))
        __atomic_add_fetch(&p->imi_grow, n, __ATOMIC_RELAXED);
    if (cache && __atomic_load_n(&p->routes, __ATOMIC_RELAXED) && app_routed(p, cache)) {
        __atomic_add_fetch(&p->routed, n, __ATOMIC_RELAXED);
        cache = VK_NULL_HANDLE; /* app caches made empty: the program's cache instead (see there) */
    }
    if (cache) {
        if (p->warm_role) __atomic_add_fetch(&p->with_app, n, __ATOMIC_RELAXED);
        app_used(p, cache);
        VkResult r0 = p->create_gfx(device, cache, n, ci, a, out);
        lz_other(p, n, 1, out, r0);
        return r0;
    }
    if (p->warm_role) {
        __atomic_add_fetch(&p->with_ours, n, __ATOMIC_RELAXED);
        /* full: nothing more of it is saved, so nothing more is kept (save_warm) */
        if (__atomic_load_n(&p->full, __ATOMIC_RELAXED)) { VkResult r0 = p->create_gfx(device, VK_NULL_HANDLE, n, ci, a, out); lz_other(p, n, 0, out, r0); return r0; }
    }
    if (p->no_session) { VkResult r0 = p->create_gfx(device, VK_NULL_HANDLE, n, ci, a, out); lz_other(p, n, 0, out, r0); return r0; }
    if (!p->warm_role && !frozen(p)) return pc_make(p, 0, device, n, ci, a, out);
    __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
    use_rdlock(p, "for a new pipeline");
    VkResult r = p->create_gfx(device, p->cache, n, ci, a, out);
    pthread_rwlock_unlock(&p->use);
    lz_other(p, n, 0, out, r);
    return r;
}

static VkResult VKAPI_CALL pc_CreateComputePipelines_in(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                     const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                     VkPipeline *out)
{
    vkb_pcache *p = cur();
    made_now(p); /* a burst: no park now (park) */
    __atomic_add_fetch(&pc_made, n, __ATOMIC_RELAXED);
    /* (pc_make counts its own: into rc or the program's cache) */
    if (__builtin_expect(__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0, 0) && (cache || p->warm_role || frozen(p)))
        __atomic_add_fetch(&p->imi_grow, n, __ATOMIC_RELAXED);
    if (cache && __atomic_load_n(&p->routes, __ATOMIC_RELAXED) && app_routed(p, cache)) {
        __atomic_add_fetch(&p->routed, n, __ATOMIC_RELAXED);
        cache = VK_NULL_HANDLE; /* app caches made empty: the program's cache instead (see there) */
    }
    if (cache) {
        if (p->warm_role) __atomic_add_fetch(&p->with_app, n, __ATOMIC_RELAXED);
        app_used(p, cache);
        VkResult r0 = p->create_compute(device, cache, n, ci, a, out);
        lz_other(p, n, 1, out, r0);
        return r0;
    }
    if (p->warm_role) {
        __atomic_add_fetch(&p->with_ours, n, __ATOMIC_RELAXED);
        /* full: nothing more of it is saved, so nothing more is kept (save_warm) */
        if (__atomic_load_n(&p->full, __ATOMIC_RELAXED)) { VkResult r0 = p->create_compute(device, VK_NULL_HANDLE, n, ci, a, out); lz_other(p, n, 0, out, r0); return r0; }
    }
    if (p->no_session) { VkResult r0 = p->create_compute(device, VK_NULL_HANDLE, n, ci, a, out); lz_other(p, n, 0, out, r0); return r0; }
    if (!p->warm_role && !frozen(p)) return pc_make(p, 1, device, n, ci, a, out);
    __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
    use_rdlock(p, "for a new pipeline");
    VkResult r = p->create_compute(device, p->cache, n, ci, a, out);
    pthread_rwlock_unlock(&p->use);
    lz_other(p, n, 0, out, r);
    return r;
}

static VkResult VKAPI_CALL pc_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                      const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                      VkPipeline *out)
{
    vkb_pcache *p = cur();
    create_begin(p);
    VkResult r = pc_CreateGraphicsPipelines_in(device, cache, n, ci, a, out);
    create_end(p);
    return r;
}

static VkResult VKAPI_CALL pc_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                     const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                     VkPipeline *out)
{
    vkb_pcache *p = cur();
    create_begin(p);
    VkResult r = pc_CreateComputePipelines_in(device, cache, n, ci, a, out);
    create_end(p);
    return r;
}

static VkResult VKAPI_CALL pc_CreatePipelineCache(VkDevice device, const VkPipelineCacheCreateInfo *ci,
                                                  const VkAllocationCallbacks *a, VkPipelineCache *out)
{
    vkb_pcache *p = cur();
    pc_app *app = calloc(1, sizeof(*app));
    if (!app) return VK_ERROR_OUT_OF_HOST_MEMORY;
    app->extsync = (ci->flags & VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT) != 0;
    app->route = route_on() && !app->extsync && !p->warm_role && !p->no_session &&
                 (!ci->initialDataSize || (p->empty_size && ci->initialDataSize <= p->empty_size));
    VkResult r;
    if (app->route) {
        /* made as the app asks: what it holds is never used (see "app caches made empty") */
        r = p->create_cache(device, ci, a, out);
        if (r == VK_SUCCESS && !__atomic_fetch_add(&p->routes, 1, __ATOMIC_RELAXED))
            VKB_INFO("device %u: the app's pipeline caches made empty are served by the program's cache %s: pipelines made with them "
                     "are found in it and kept in it (VKBRIDGE_PCACHE_ROUTE=0: as before)", p->t->id, p->path);
    } else if (ci->initialDataSize || app->extsync || frozen(p) || p->warm_role /* holds only what is not saved yet: nothing to seed */ ||
        __atomic_fetch_add(&p->seeded, 1, __ATOMIC_RELAXED) >= PC_SEED_CACHES) {
        if (!ci->initialDataSize && !p->warm_role && !__atomic_exchange_n(&p->seed_logged, 1, __ATOMIC_RELAXED))
            VKB_INFO("device %u: the app makes several pipeline caches; further empty ones start empty", p->t->id);
        r = p->create_cache(device, ci, a, out);
    } else {
        size_t size = 0;
        uint8_t *buf = NULL;
        made_now(p);
        use_rdlock(p, "for a cache the app made"); /* the saver may swap the cache (reload, park) */
        if (p->t->real.vkGetPipelineCacheData(device, p->cache, &size, NULL) == VK_SUCCESS && size && size <= PC_SEED_MAX &&
            (buf = malloc(size)) && p->t->real.vkGetPipelineCacheData(device, p->cache, &size, buf) != VK_SUCCESS)
            size = 0;
        pthread_rwlock_unlock(&p->use);
        VkPipelineCacheCreateInfo seeded = *ci;
        seeded.initialDataSize = buf ? size : 0;
        seeded.pInitialData = buf;
        r = p->create_cache(device, &seeded, a, out);
        free(buf);
    }
    if (r != VK_SUCCESS) {
        free(app);
        return r;
    }
    app->cache = *out;
    pthread_mutex_lock(&p->alock);
    app->next = p->apps;
    p->apps = app;
    pthread_mutex_unlock(&p->alock);
    return r;
}

static void VKAPI_CALL pc_DestroyPipelineCache(VkDevice device, VkPipelineCache cache, const VkAllocationCallbacks *a)
{
    vkb_pcache *p = cur();
    if (!cache) return;
    pthread_mutex_lock(&p->alock);
    pc_app *app = NULL;
    for (pc_app **pp = &p->apps; *pp; pp = &(*pp)->next) {
        if ((*pp)->cache == cache) {
            app = *pp;
            *pp = app->next;
            break;
        }
    }
    if (cache != p->cache && !(app && (app->extsync || app->route)) && !__atomic_load_n(&p->full, __ATOMIC_RELAXED) && !vkb_lost_is(p->t) && !frozen(p)) {
        made_now(p);
        int unkeyed = app_unkeyed(p, cache);
        use_wrlock(p, "to keep what a cache the app destroyed holds");
        if (p->t->real.vkMergePipelineCaches(device, p->cache, 1, &cache) == VK_SUCCESS) {
            __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
            if (unkeyed) __atomic_store_n(&p->apps_in, 1, __ATOMIC_RELAXED);
        }
        pthread_rwlock_unlock(&p->use);
    }
    pthread_mutex_unlock(&p->alock);
    free(app);
    p->destroy_cache(device, cache, a);
}

/* Shader modules: the hash of their code (as it reaches the driver) for the pipelines' keys. */
static VkResult VKAPI_CALL pc_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                 VkShaderModule *out)
{
    vkb_pcache *p = cur();
    VkResult r = p->create_module(device, ci, a, out);
    if (r == VK_SUCCESS && ci && ci->pCode && ci->codeSize) {
        /* FNV-1a of the code (kmix from PC_FNV_OFF is that): the shader code memo's answer when the code is its copy */
        uint64_t h = vkb_spv_code_hash(ci->pCode, ci->codeSize) | 1;
        pthread_mutex_lock(&p->klock);
        mm_put(&p->mods, (uint64_t)(uintptr_t)*out, h);
        pthread_mutex_unlock(&p->klock);
    }
    return r;
}

static void VKAPI_CALL pc_DestroyShaderModule(VkDevice device, VkShaderModule m, const VkAllocationCallbacks *a)
{
    vkb_pcache *p = cur();
    if (m) {
        pthread_mutex_lock(&p->klock);
        mm_del(&p->mods, (uint64_t)(uintptr_t)m);
        pthread_mutex_unlock(&p->klock);
    }
    p->destroy_module(device, m, a);
}

/* ------------------------------------------------------------------ device hooks */

static void file_name(char *out, size_t cap, const char *s)
{
    snprintf(out, cap, "%s", s);
    for (char *c = out; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '.')) *c = '_';
    if (out[0] == '.') out[0] = '_';
}

/* Whether saved data is kept from the driver (see the top). why: what decided, for the line. */
static int reload_off_env(const char **why)
{
    const char *v = vkb_srv_env("VKBRIDGE_PCACHE_RELOAD");
    if (v && *v) {
        *why = "VKBRIDGE_PCACHE_RELOAD";
        return !strcmp(v, "0") ? 1 : 0;
    }
    return -1;
}

static int reload_off(vkb_srv_table *t, const char **why)
{
    int e = reload_off_env(why);
    if (e >= 0) return e;
    *why = "Imagination's driver cannot reload the caches it writes";
    return vkb_driver_id(&t->real, t->physical, t->api_version) == VK_DRIVER_ID_IMAGINATION_PROPRIETARY;
}

void vkb_pcache_device_init(vkb_srv_table *t)
{
    if (!pc_dir || !t->real.vkCreatePipelineCache || !t->real.vkGetPipelineCacheData || !t->real.vkMergePipelineCaches) return;
    const char *off = vkb_srv_env("VKBRIDGE_NO_PCACHE");
    if (off && *off && strcmp(off, "0")) {
        VKB_INFO("device %u: persistent pipeline cache off (VKBRIDGE_NO_PCACHE)", t->id);
        return;
    }
    if (__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) < 0) {
        const char *g = getenv("VKBRIDGE_TEST_PCACHE_GROW");
        int on = g && *g && strcmp(g, "0") ? (atoi(g) > 0 ? atoi(g) : 1) : 0;
        if (on) VKB_WARN("VKBRIDGE_TEST_PCACHE_GROW: pipeline caches imitated as growing with every pipeline (host tests)");
        __atomic_store_n(&imi_grow_on, on, __ATOMIC_RELAXED);
    }
    vkb_pcache *p = calloc(1, sizeof(*p));
    if (!p) return;
    p->t = t;
    p->max = file_limit();
    p->max_ext = over_limit(p->max);
    char lim[32];
    VkPhysicalDeviceProperties props;
    t->real.vkGetPhysicalDeviceProperties(t->physical, &props);
    char uuid[2 * VK_UUID_SIZE + 1];
    for (int i = 0; i < VK_UUID_SIZE; i++) snprintf(uuid + 2 * i, 3, "%02x", props.pipelineCacheUUID[i]);
    char base[400], prog[48] = "any", key[64] = "";
    snprintf(base, sizeof(base), "%s/%04x-%04x-%s-", pc_dir, props.vendorID, props.deviceID, uuid);
    if (t->proc && t->proc->comm[0]) file_name(prog, sizeof(prog), t->proc->comm);
    if (t->proc && t->proc->pkey[0]) file_name(key, sizeof(key), t->proc->pkey);
    snprintf(p->path, sizeof(p->path), "%s%s.vkpc", base, key[0] ? key : prog);
    size_t game_len = vkb_pkey_warm_len(key);
    p->warm_role = game_len > 0;
    int warm_mine = 1; /* the warm file and the hand-over are the warm fingerprint's program's only (not explorer.exe's) */
    if (!p->warm_role && key[0]) {
        uint64_t dfp = vkb_recipe_dev_fp(t), wfp = 0;
        warm_mine = vkb_warm_fp_ok(pc_dir, key, dfp, &wfp);
        if (warm_mine) vkb_warm_handover(key, t->id, dfp); /* its own warm replay running: saved first, taken in now */
        else if (warm_files_any(base, key))
            VKB_INFO("device %u: the warm file of %s left for its own program (warm fp %016llx, this device's fp %016llx)", t->id, key,
                     (unsigned long long)wfp, (unsigned long long)dfp);
    }
    {
        char dp[540];
        snprintf(dp, sizeof(dp), "%s.danger", p->path);
        p->danger = access(dp, F_OK) == 0;
        p->start_plenty = !p->warm_role && plenty_now(p);
    }
    if (p->warm_role) {
        /* Room left beside the game's own file, so that the game can take this one in. */
        char game[512];
        struct stat gs;
        snprintf(game, sizeof(game), "%s%.*s.vkpc", base, (int)game_len, key);
        if (stat(game, &gs) == 0 && gs.st_size > 0) p->beside = (uint64_t)gs.st_size;
        p->max = p->beside < p->max ? p->max - p->beside : 0;
        p->max_ext = p->max; /* a replay's file is what is left beside the game's */
        /* a file of this device's own, beside the other replay processes' (save_warm); a pid used again (a
         * later session) finds its file there and adds to it */
        snprintf(p->warm_base, sizeof(p->warm_base), "%s%s", base, key);
        snprintf(p->path, sizeof(p->path), "%s.%d.vkpc", p->warm_base, t->proc && t->proc->pid > 0 ? (int)t->proc->pid : (int)t->id);
        if (vkb_pkey_warm_game_len(key)) {
            /* W2 S2: the server's own warm replay (no game): one file per run (the server's pid is the same every time: the
             * start time and device id make it its own), and the game's file's keys, so that only what the game's cache lacks is made */
            snprintf(p->path, sizeof(p->path), "%s.%lld%04u.vkpc", p->warm_base, (long long)time(NULL), t->id % 10000); /* digits only (warm_files) */
            p->warm_game = 1;
            pc_ident gid;
            pc_keyhdr gkh;
            int kn = ident_stat(game, &gid) && keys_read(game, &gid, &gkh, &p->wkeys);
            VKB_INFO("device %u: warm replay for %s: %s", t->id, game,
                     kn ? "its keys read (pipelines it has are not made again)" : "no list of its keys (every pipeline is made)");
        }
    }
    p->last_save = mono_s();
    pthread_mutex_lock(&pc_lock);
    trim(p->path, 0);
    pthread_mutex_unlock(&pc_lock);
    const char *off_why = NULL;
    p->img = vkb_driver_id(&t->real, t->physical, t->api_version) == VK_DRIVER_ID_IMAGINATION_PROPRIETARY;
    p->memonly = reload_off(t, &off_why);
    {
        /* Imagination's driver: the app process died at every session end in vulkan.powervr.so DestroyShader <- DestroyPipelineCache
         * called from here (vkb_pcache_device_destroy, Pixel 10 Pro XL 11-13: 6 of 6 sessions; with the session cache not given
         * to pipelines, 2 of 2 ended clean). Its cache is never saved or reloaded there (memonly), so all it bought was a second
         * build of the same pipeline in one session being found. VKBRIDGE_PCACHE_SESSION=0/1 forces it off/on on any driver. */
        const char *ns = vkb_srv_env("VKBRIDGE_PCACHE_SESSION");
        p->no_session = ns && *ns ? strcmp(ns, "0") == 0 : (p->img && p->memonly);
        if (p->no_session)
            VKB_INFO("device %u: its own pipeline cache is not given to pipelines the app makes without one (%s)", t->id,
                     ns && *ns ? "VKBRIDGE_PCACHE_SESSION=0" : "Imagination's driver frees shaders twice when that cache goes");
    }
    if (p->memonly) {
        VKB_INFO("device %u: saved pipeline caches are not handed to this driver and none is saved (%s; VKBRIDGE_PCACHE_RELOAD=1 to "
                 "try): this start compiles as a first one, and %s is left as it is", t->id, off_why, p->path);
        p->warm_role = 0;
    }
    if (p->warm_role) {
        /* The kind's files (the one all replay processes shared before, <game>.<kind>.vkpc, and the replay devices' own)
         * over what is left beside the game's file would keep every replay device from saving: the oldest go until the
         * rest fit, as the first save replaced the one file before (a lower limit, or a game file that grew since). */
        char (*wl)[512] = malloc(PC_WARM_FILES * sizeof(*wl));
        uint64_t sum = 0;
        int wn = wl ? warm_files(p->warm_base, wl, PC_WARM_FILES, NULL, &sum) : 0;
        if (wn > PC_WARM_FILES) wn = PC_WARM_FILES;
        while (wl && sum > p->max && wn > 0) {
            int o = -1;
            struct stat os = {0}, st;
            for (int i = 0; i < wn; i++)
                if (wl[i][0] && stat(wl[i], &st) == 0 &&
                    (o < 0 || st.st_mtim.tv_sec < os.st_mtim.tv_sec ||
                     (st.st_mtim.tv_sec == os.st_mtim.tv_sec && st.st_mtim.tv_nsec < os.st_mtim.tv_nsec)))
                    o = i, os = st;
            if (o < 0) break;
            if (unlink(wl[o]) == 0) {
                sum = sum > (uint64_t)os.st_size ? sum - (uint64_t)os.st_size : 0;
                VKB_INFO("device %u: %s (%lld KB) removed: Steam's shader pre-caching files are over the %s left for them beside the game's own file", t->id,
                         wl[o], (long long)(os.st_size >> 10), limit_str(lim, p->max));
            }
            wl[o][0] = 0;
        }
        free(wl);
    }
    /* Used now: the last the total limit removes (before it is read, so what is read is the file as it is). */
    if (!p->warm_role && !p->memonly) utimensat(AT_FDCWD, p->path, NULL, 0);

    uint64_t load_t0 = vkb_hitch_now();
    pc_map fm = {NULL, 0, 0, 0};
    int over_load = 0; /* the file is over the plain limit (a cache that went over it with memory to spare) */
    if (!p->warm_role && !p->memonly) fm = map_file(p->path, p->max, &p->file);
    if (fm.over && !p->warm_role && p->max_ext > p->max && (uint64_t)fm.over <= p->max_ext) {
        over_load = 1;
        if (over_ok(p)) {
            p->max = p->max_ext;
            fm = map_file(p->path, p->max, &p->file);
        }
    }
    if (fm.over && over_load) {
        /* Not the memory for it now: kept as it is (a save only merges into it), not replaced. */
        p->max = p->max_ext;
        p->not_loaded = 1;
        VKB_WARN("device %u: pipeline cache %s (%lld KB) is over the plain limit and %llu KB of memory are free: not loaded this time; the file is kept",
                 t->id, p->path, (long long)(fm.over >> 10), (unsigned long long)vkb_memavail_kb());
    } else if (fm.over) {
        warn_over(p, p->path, fm.over);
    }
    const char *from = p->path;
    char legacy[512];
    if (!fm.data && !p->file.valid && key[0] && !p->warm_role && !p->memonly) {
        /* Before keys, the program's cache was by process name: start from that one. */
        snprintf(legacy, sizeof(legacy), "%s%s.vkpc", base, prog);
        if ((fm = map_file(legacy, p->max, NULL)).data) from = legacy;
    }
    if (fm.data && !header_ok(t, fm.data, fm.size)) {
        VKB_WARN("device %u: %s is not this GPU's pipeline cache; starting empty", t->id, from);
        unmap_file(&fm);
    }
    uint64_t avail_kb = vkb_memavail_kb();
    if (fm.data && from == p->path && avail_kb && avail_kb < ((uint64_t)fm.size * 2 >> 10)) {
        /* The driver copies it into its heap: not when that is half of what is free. Kept for a
         * later start; this run's pipelines go into it by merges when memory allows. */
        VKB_WARN("device %u: pipeline cache %s (%zu KB) not loaded this time: %llu KB of memory free; the file is kept", t->id,
                 p->path, fm.size >> 10, (unsigned long long)avail_kb);
        unmap_file(&fm);
        p->not_loaded = 1;
    }
    const uint8_t *data = fm.data;
    size_t size = fm.size;
    /* LAZYLOAD: a file handed in full, mapped, of the program's own: the driver gets it at the first use (see lazy_load_on) */
    int lazy_why = lazy_load_on();
    int lazy_marked = 0;
    if (!lazy_why && t->proc && lazy_helper_prog(t->proc->comm)) {
        const char *le = vkb_srv_env("VKBRIDGE_PCACHE_LAZY_LOAD");
        if (!le || !*le) lazy_why = 3; /* an explicit =0 keeps its word */
    }
    if (lazy_why == 2) { /* the default only: an explicit switch keeps its word */
        char ap[600];
        atstart_path(p->path, ap, sizeof(ap));
        if (!access(ap, F_OK)) lazy_why = 0, lazy_marked = 1;
    }
    int lazy = data && fm.mapped && from == p->path && lazy_why && !p->no_session && size >= park_min() && p->file.valid;
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, data && !lazy ? size : 0, lazy ? NULL : data};
    VkResult r = t->real.vkCreatePipelineCache(t->device, &ci, NULL, &p->cache);
    if (r != VK_SUCCESS && data && !lazy) {
        VKB_WARN("device %u: driver refused the saved pipeline cache (%d); starting empty", t->id, r);
        ci.initialDataSize = 0;
        ci.pInitialData = NULL;
        size = 0;
        r = t->real.vkCreatePipelineCache(t->device, &ci, NULL, &p->cache);
    }
    int mapped = fm.mapped && size;
    unmap_file(&fm);
    data = NULL;
    if (r != VK_SUCCESS) {
        VKB_WARN("device %u: no pipeline cache (%d)", t->id, r);
        free(p);
        return;
    }
    if (lazy) {
        /* parked from the start: the file holds all of it (unpark makes it from the file, as after a park) */
        p->parked = 1;
        p->lazy_start = 1;
    } else if (size) {
        p->handed = size;
    }
    p->saved_size = from == p->path ? size : 0;
    p->started = size;
    p->loaded = from == p->path && size;
    p->mem_size = lazy ? 0 : size;
    p->covers = !p->not_loaded;
    pthread_mutex_init(&p->klock, NULL);
    {
        /* before Steam's pre-caching below (a cache that started parked is made from its file before it takes that in) */
        pthread_rwlockattr_t ra;
        pthread_rwlockattr_init(&ra);
        /* The saver must get its turn while a game compiles on every thread. */
        pthread_rwlockattr_setkind_np(&ra, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
        pthread_rwlock_init(&p->use, &ra);
        pthread_rwlockattr_destroy(&ra);
        pthread_mutex_init(&p->alock, NULL);
        pthread_mutex_init(&p->park_mx, NULL);
    }
    pthread_mutex_init(&p->lzlock, NULL);
    {
        static uint64_t lz_gen_base;
        p->lz_gen = __atomic_add_fetch(&lz_gen_base, 1ull << 32, __ATOMIC_RELAXED); /* a freed cache's address reused never matches */
        p->lz_fast = vkb_srvcall_on(p->t);
    }
    {
        const char *lz = vkb_srv_env("VKBRIDGE_LAZY_PIPES");
        p->lz_on = !(lz && *lz == '0' && !lz[1]); /* count mode by default (counts only; nothing deferred yet) */
        p->lz_exact = lz && !strcmp(lz, "exact"); /* + the whole create info encoded and hashed per create (diagnostic) */
        p->lz_defer = lz && (!strcmp(lz, "1") || !strcmp(lz, "defer")); /* as vkb_lazypipe_device_init decides */
        const char *rl = vkb_srv_env("VKBRIDGE_PCACHE_RELIST");
        p->relist_on = p->lz_defer && rl && !strcmp(rl, "1") && !p->warm_role && !p->memonly; /* off by default */
    }
    {
        /* Generations: the file's list (see "pipeline keys") */
        const char *g = vkb_srv_env("VKBRIDGE_PCACHE_GEN");
        p->gen_on = !(g && !strcmp(g, "0")) && !p->warm_role && !p->memonly && !p->no_session;
        pc_keyhdr kh;
        p->nolist = NULL;
        if (p->warm_role || p->memonly) {
            p->nolist = "not a program's own file";
        } else if (!size && !p->not_loaded) {
            p->listed = 1; /* starts empty: all of it is what this session makes */
        } else if (p->not_loaded) {
            p->listed = 1; /* this session's cache starts empty (the file is only merged into) */
        } else if (from != p->path) {
            p->nolist = "taken from the program's file by process name";
        } else if (!keys_read(p->path, &p->file, &kh, &p->keys)) {
            p->nolist = "saved by an older build, or its list is another file's";
            ks_free(&p->keys);
        } else if (kh.flags & PC_KEYS_PARTIAL) {
            p->nolist = "its list is partial (Steam's pre-caching, an app's own caches or another file's pipelines were added to it)";
            p->gen = kh.gen;
            if (p->lz_defer) {
                /* the partial-list fix: the keys it names are in the file all the same: kept for the lazy layer's verdict (not counted) */
                p->pkeys = p->keys;
                memset(&p->keys, 0, sizeof(p->keys));
            } else if (p->lz_on) {
                /* the count mode: kept for the count line only (what the file holds), not for any verdict, list or save */
                p->ckeys = p->keys;
                memset(&p->keys, 0, sizeof(p->keys));
            } else {
                ks_free(&p->keys);
            }
        } else if (!p->keys.n && size > empty_header(t)) {
            /* A list naming none: a complete list of 0 keys beside a file with pipelines in it = what builds before this fix
             * saved after merging an app's own caches (their pipelines have no keys). Trusted, every keyed create went into
             * the empty `rc` and the driver never looked in the file: No Man's Sky on the X820, 'lists 0 pipelines
             * (generation 0)' with a 35670 KB file, '747 not found (compiled)', its save after 897 'new' 38 KB bigger. */
            p->nolist = "its list names none of its pipelines (an app's own caches were merged into it)";
            p->gen = kh.gen;
            ks_free(&p->keys);
        } else {
            p->listed = 1;
            p->gen = kh.gen;
        }
        p->at_load = p->keys.n;
        if (__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0 && p->listed) {
            p->imi_grow = p->keys.n; /* the imitated growth of what it holds */
            p->saved_size += p->keys.n * (size_t)imi_grow_on;
            p->mem_size += p->keys.n * (size_t)imi_grow_on;
        }
        if (__atomic_load_n(&imi_grow_on, __ATOMIC_RELAXED) > 0 && !p->listed && size && !lazy) {
            pc_imi_held_load();
            if (__atomic_load_n(&imi_held_on, __ATOMIC_RELAXED) > 0) t->real.vkGetPipelineCacheData(t->device, p->cache, &p->saved_size, NULL);
        }
        VkPipelineCacheCreateInfo eci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, 0, NULL};
        VkPipelineCache ec = VK_NULL_HANDLE;
        if (t->real.vkCreatePipelineCache(t->device, &eci, NULL, &ec) == VK_SUCCESS) {
            t->real.vkGetPipelineCacheData(t->device, ec, &p->empty_size, NULL);
            if (p->gen_on && p->listed) p->rc = ec;
            else t->real.vkDestroyPipelineCache(t->device, ec, NULL);
        }
        p->route = p->rc != VK_NULL_HANDLE;
        if (!p->warm_role && !p->memonly) {
            const char *gv = vkb_srv_env("VKBRIDGE_PCACHE_GEN");
            if (!p->gen_on)
                VKB_INFO("device %u: pipeline cache generations off (%s): a full file keeps what it has", t->id,
                         gv && !strcmp(gv, "0") ? "VKBRIDGE_PCACHE_GEN=0" : "no saved cache of its own");
            else if (p->listed && size)
                VKB_INFO("device %u: %s lists %llu pipelines (generation %llu)", t->id, p->path, (unsigned long long)p->at_load, (unsigned long long)p->gen);
            else if (!p->listed)
                VKB_INFO("device %u: %s has no complete list of its pipelines (%s): what is found is not counted; past the limit, "
                         "build times decide whether a new generation starts", t->id, p->path, p->nolist);
            if (p->pkeys.n)
                VKB_INFO("device %u: the %zu keys its partial list names are kept for VKBRIDGE_LAZY_PIPES (in the file all the same: "
                         "creates of them may be made at their first bind; not counted)", t->id, p->pkeys.n);
        }
    }
    if (p->warm_role)
        VKB_INFO("device %u: pipeline cache %s (Steam's shader pre-caching: starts empty, adds to the file), limit %s", t->id, p->path,
                 limit_str(lim, p->max));
    else
        VKB_INFO("device %u: pipeline cache %s (%zu KB loaded%s%s), limit %s%s", t->id, p->path, size >> 10, from == p->path ? "" : " from ",
                 from == p->path ? "" : from, limit_str(lim, p->max), mapped ? ", mapped" : "");
    if (lazy) {
        VKB_INFO("device %u: pipeline cache of %zu KB not handed to the driver at the start: at its first use (a pipeline, an app's "
                 "cache; %s)", t->id, size >> 10,
                 lazy_why == 2   ? "by default under 14 GB of RAM; VKBRIDGE_PCACHE_LAZY_LOAD=0 hands it at the start"
                : lazy_why == 3 ? "Wine's explorer.exe makes no pipelines: by default on every RAM size; VKBRIDGE_PCACHE_LAZY_LOAD=0 hands it at the start"
                                : "VKBRIDGE_PCACHE_LAZY_LOAD");
    } else if (size) {
        uint64_t load_t1 = vkb_hitch_now();
        VKB_INFO("device %u: pipeline cache of %zu KB read and handed to the driver in %.1f ms%s", t->id, size >> 10, (load_t1 - load_t0) / 1e6,
                 lazy_marked ? " (at the start: its first-use hand-over once found too little memory free, <file>.atstart)" : "");
        vkb_hitch_note(t->proc, VKB_HITCH_PCACHE, load_t0, load_t1, 1, size);
    }

    /* A game takes in what Steam's shader pre-caching compiled for it. */
    size_t total = size;
    /* <game>.<kind>.vkpc and the replay devices' <game>.<kind>.<pid>.vkpc (save_warm), PC_WARM_FILES at most a start */
    char (*wlist)[512] = NULL;
    int wn = 0;
    for (int i = 0; key[0] && !p->warm_role && !p->memonly && i < PC_WARM_KINDS; i++) {
        if (!warm_mine && !strcmp(warm_kinds[i], "warm")) continue; /* another program's device of the game */
        char wbase[512];
        snprintf(wbase, sizeof(wbase), "%s%s.%s", base, key, warm_kinds[i]);
        if (!wlist && !(wlist = malloc(PC_WARM_FILES * sizeof(*wlist)))) break;
        int got = warm_files(wbase, wlist + wn, PC_WARM_FILES - wn, NULL, NULL);
        wn += got < PC_WARM_FILES - wn ? got : PC_WARM_FILES - wn;
    }
    if (wn && (!(p->warm = calloc(wn, sizeof(*p->warm))) || !(p->warm_id = calloc(wn, sizeof(*p->warm_id))))) wn = 0;
    for (int i = 0; i < wn; i++) {
        const char *wpath = wlist[i];
        pc_ident wid;
        pc_map wm = map_file(wpath, p->max, &wid);
        size_t wsize = wm.data ? wm.size : (size_t)wm.over;
        if (!wsize) continue;
        VkPipelineCache tmp = VK_NULL_HANDLE;
        if (total + wsize > p->max && total + wsize <= p->max_ext && over_ok(p)) {
            /* over the plain limit with the rest, with the memory to spare: the limit goes up for this device
             * (its saves keep all of it) */
            char l2[32];
            p->max = p->max_ext;
            VKB_INFO("device %u: the cache's limit is %s here: %zu KB with Steam's shader pre-caching is over the plain limit, %llu KB of memory are free",
                     t->id, limit_str(l2, p->max), (total + wsize) >> 10, (unsigned long long)vkb_memavail_kb());
        }
        if (wm.data && total + wsize <= p->max) unpark(p, "to take in Steam's shader pre-caching"); /* LAZYLOAD */
        if (total + wsize > p->max)
            VKB_WARN("device %u: %s (%zu KB) left out: over the %s limit with the rest (VKBRIDGE_PCACHE_MAX_MB)", t->id, wpath,
                     wsize >> 10, limit_str(lim, p->max));
        else if (!(tmp = cache_from(t, wm.data, wm.size)))
            VKB_WARN("device %u: %s is not this GPU's pipeline cache; left out", t->id, wpath);
        else if (t->real.vkMergePipelineCaches(t->device, p->cache, 1, &tmp) == VK_SUCCESS) {
            VKB_INFO("device %u: %zu KB of Steam's shader pre-caching taken in from %s", t->id, wsize >> 10, wpath);
            total += wsize;
            snprintf(p->warm[p->nwarm], sizeof(p->warm[0]), "%s", wpath);
            p->warm_id[p->nwarm++] = wid;
            p->dirty = 1;
            if (p->listed) {
                /* their pipelines' keys are not known: counted and routed as a file with no list */
                p->listed = 0;
                p->route = 0;
                p->nolist = "Steam's shader pre-caching was taken in";
                if (p->lz_defer) ks_take(&p->pkeys, &p->keys); /* the partial-list fix: still in the cache, now beside unknown ones */
                else if (p->lz_on) ks_take(&p->ckeys, &p->keys); /* count mode: as a partial list's (the count line; LAZYAUTO's listed count) */
                ks_free(&p->keys);
                p->at_load = 0;
                VKB_INFO("device %u: %s has no complete list of its pipelines now (%s)", t->id, p->path, p->nolist);
            }
        }
        if (tmp) t->real.vkDestroyPipelineCache(t->device, tmp, NULL);
        unmap_file(&wm);
    }
    free(wlist);
    if (!p->warm_role && p->nwarm) {
        char wb[520];
        size_t pl = strlen(p->path);
        snprintf(wb, sizeof(wb), "%.*s.warm", (int)(pl > 5 ? pl - 5 : pl), p->path);
        size_t wn = strlen(wb);
        for (int i = 0; i < p->nwarm; i++)
            if (!strncmp(p->warm[i], wb, wn) && p->warm[i][wn] == '.')
                p->took_hash += warm_file_hash(p->warm[i], p->warm_id[i].size, p->warm_id[i].mtime);
    }

    /* The overflow (see "the overflow"): a program's own file, loaded, with no complete list (now that Steam's pre-caching is in) */
    pthread_mutex_init(&p->ov_mx, NULL);
    if (!p->warm_role && !p->memonly && !p->no_session && ov_enabled()) {
        size_t pl = strlen(p->path);
        snprintf(p->ov_path, sizeof(p->ov_path), "%.*s.over.vkpc", (int)(pl > 5 ? pl - 5 : pl), p->path);
        snprintf(p->ov_miss, sizeof(p->ov_miss), "%.*s.over.miss", (int)(pl > 5 ? pl - 5 : pl), p->path);
        if (!p->listed && p->loaded) {
            p->ov_cap = ov_limit();
            pc_ident oid;
            pc_keyhdr okh;
            if (!ident_stat(p->ov_path, &oid) || !keys_read(p->ov_path, &oid, &okh, &p->ovkeys) || (okh.flags & PC_KEYS_PARTIAL)) ks_free(&p->ovkeys);
            ov_miss_read(p->ov_miss, &p->ovwant);
            p->ov_imi = p->ovkeys.n; /* the imitated growth of what it holds (host tests) */
            p->ov_on = 1;
            if (p->ovkeys.n || p->ovwant.n)
                VKB_INFO("device %u: pipeline cache overflow %s: %zu pipelines listed in it, %zu noted as compiled past the full file at earlier starts: "
                         "these are made with it (its data goes to the driver at the first of them; limit %s; VKBRIDGE_PCACHE_OVERFLOW=0: off)",
                         t->id, p->ov_path, p->ovkeys.n, p->ovwant.n, limit_str(lim, p->ov_cap));
        } else if (!p->started && !p->not_loaded && ov_remove(p)) {
            /* the program's file is gone (or was refused): the overflow of the file that was is of no use */
            VKB_INFO("device %u: pipeline cache overflow %s removed: %s starts empty", t->id, p->ov_path, p->path);
        }
    }

    p->last_make = mono_s();

    vkb_dispatch *dt = &t->dt;
    p->create_gfx = dt->vkCreateGraphicsPipelines;
    p->create_compute = dt->vkCreateComputePipelines;
    p->create_cache = dt->vkCreatePipelineCache;
    p->destroy_cache = dt->vkDestroyPipelineCache;
    p->create_module = dt->vkCreateShaderModule;
    p->destroy_module = dt->vkDestroyShaderModule;
    if (p->create_module && p->destroy_module) {
        dt->vkCreateShaderModule = pc_CreateShaderModule;
        dt->vkDestroyShaderModule = pc_DestroyShaderModule;
    }
    dt->vkCreateGraphicsPipelines = pc_CreateGraphicsPipelines;
    dt->vkCreateComputePipelines = pc_CreateComputePipelines;
    {
        const char *sp = vkb_srv_env("VKBRIDGE_SHARE_PIPES");
        p->sp_on = sp && *sp == '1'; /* off until the device A/B */
        pthread_mutex_init(&p->splock, NULL);
        if (p->sp_on && dt->vkCmdBindPipeline && dt->vkDestroyPipeline) {
            p->bind_pipe = dt->vkCmdBindPipeline, p->destroy_pipe = dt->vkDestroyPipeline;
            dt->vkCmdBindPipeline = pc_CmdBindPipeline, dt->vkDestroyPipeline = pc_DestroyPipeline;
            VKB_INFO("device %u: identical pipeline creates share one driver pipeline (VKBRIDGE_SHARE_PIPES=1)", t->id);
        } else p->sp_on = 0;
    }
    dt->vkCreatePipelineCache = pc_CreatePipelineCache;
    dt->vkDestroyPipelineCache = pc_DestroyPipelineCache;
    t->pcache = p;

    pthread_mutex_lock(&pc_lock);
    p->next = pc_list;
    pc_list = p;
    if (!pc_thread_started) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pc_thread_started = pthread_create(&th, &at, saver, NULL) == 0;
        pthread_attr_destroy(&at);
    }
    pthread_mutex_unlock(&pc_lock);
}

VkResult vkb_pcache_create_compute(vkb_srv_table *t, const VkComputePipelineCreateInfo *ci, VkPipeline *out)
{
    vkb_pcache *p = t->pcache;
    if (!p) return t->real.vkCreateComputePipelines(t->device, VK_NULL_HANDLE, 1, ci, NULL, out);
    __atomic_add_fetch(&pc_made, 1, __ATOMIC_RELAXED);
    if (p->warm_role && __atomic_load_n(&p->full, __ATOMIC_RELAXED)) return t->real.vkCreateComputePipelines(t->device, VK_NULL_HANDLE, 1, ci, NULL, out);
    made_now(p);
    __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
    use_rdlock(p, "for a new pipeline");
    VkResult r = t->real.vkCreateComputePipelines(t->device, p->cache, 1, ci, NULL, out);
    pthread_rwlock_unlock(&p->use);
    /* a save inside a long compile cleared the mark made before it: what the compile put into the cache is not saved yet */
    __atomic_store_n(&p->dirty, 1, __ATOMIC_RELAXED);
    return r;
}

/* From the compile watchdog (server_guard.c cj_run): a compile its caller cut at the limit (the caller went on) has ended in the
 * driver, long after the create-time dirty mark: the driver put its pipeline into `cache` when it ended (the runner destroys the
 * pipeline, the cache keeps the entry), and a save between the create and now cleared the mark. Marked again (the app's own cache:
 * as used again, so the save merges it), so the next save writes what the compile made and a start after this one finds it. */
void vkb_pcache_late_end(vkb_srv_table *t, VkPipelineCache cache)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p) return;
    if (cache != VK_NULL_HANDLE && cache == p->conv) {
        __atomic_store_n(&p->conv_dirty, 1, __ATOMIC_RELAXED); /* a converter's entry: the converter cache's own save */
        __atomic_add_fetch(&p->conv_late, 1, __ATOMIC_RELEASE);
        return;
    }
    if (cache != VK_NULL_HANDLE && cache != p->cache) app_used(p, cache);
    int was = __atomic_exchange_n(&p->dirty, 1, __ATOMIC_RELAXED); /* (a routed cache of ours, or none given: ours is the one that grew) */
    if (!was)
        VKB_INFO("device %u: a compile cut at its limit ended in the driver after the last save of %s: its entry is marked for the next save", t->id,
                 p->path);
}

/* (server_recipe_layer.c): whether a recipe replay can warm this device's cache (NULL), else why not */
const char *vkb_pcache_warmable(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p) return "no pipeline cache";
    if (p->warm_game && p->memonly) return "saved pipeline caches are off on this driver";
    if (p->warm_game) return __atomic_load_n(&p->full, __ATOMIC_RELAXED) ? "its warm file is full" : NULL;
    if (p->warm_role) return "Steam's shader pre-caching";
    if (p->no_session) return "no session cache on this driver";
    if (__atomic_load_n(&p->wedged, __ATOMIC_RELAXED)) return "its cache wedged the driver";
    if (__atomic_load_n(&p->full, __ATOMIC_RELAXED)) return "its cache is full";
    return NULL;
}

/* 1 when a cache of the device holds this graphics pipeline (by our key; made beneath the recipe layer), 0 not, -1 not known */
int vkb_pcache_known(vkb_srv_table *t, const VkGraphicsPipelineCreateInfo *ci)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p || (p->warm_role && !p->warm_game) || frozen(p) || p->no_session) return -1;
    uint64_t k = key_gfx(p, ci);
    if (!k) return -1;
    pthread_mutex_lock(&p->klock);
    int found = ks_has(&p->wkeys, k) || ks_has(&p->keys, k) || ks_has(&p->fresh, k) || ks_has(&p->sidekeys, k) || ks_has(&p->pkeys, k);
    pthread_mutex_unlock(&p->klock);
    return found;
}

int vkb_pcache_known_comp(vkb_srv_table *t, const VkComputePipelineCreateInfo *ci)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p || (p->warm_role && !p->warm_game) || frozen(p) || p->no_session) return -1;
    uint64_t k = key_comp(p, ci);
    if (!k) return -1;
    pthread_mutex_lock(&p->klock);
    int found = ks_has(&p->wkeys, k) || ks_has(&p->keys, k) || ks_has(&p->fresh, k) || ks_has(&p->sidekeys, k) || ks_has(&p->pkeys, k);
    pthread_mutex_unlock(&p->klock);
    return found;
}

int vkb_pcache_warm_game(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    return p && p->warm_game;
}

int vkb_pcache_started_empty(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    return !p || !p->started;
}

/* LAZYAUTO (server_lazypipe.c): the pipelines the device's cache file named at its start: a complete list's, or the keys of a
 * list that is partial (Steam's pre-caching, an app's own caches) */
uint64_t vkb_pcache_listed(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p) return 0;
    pthread_mutex_lock(&p->klock);
    uint64_t n = p->at_load + p->pkeys.n + p->ckeys.n;
    pthread_mutex_unlock(&p->klock);
    return n;
}

/* LAZYAUTO turned the lazy layer on at the device's start (VKBRIDGE_LAZY_PIPES unset): as with VKBRIDGE_LAZY_PIPES=1, a partial
 * list's keys (kept for the count line) are kept for the layer's verdicts and for the next list */
void vkb_pcache_lazy_defer_on(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p) return;
    pthread_mutex_lock(&p->klock);
    p->lz_defer = 1;
    if (p->ckeys.n) {
        ks_take(&p->pkeys, &p->ckeys);
        ks_free(&p->ckeys);
    }
    pthread_mutex_unlock(&p->klock);
}

const char *vkb_pcache_file(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    return p && !p->memonly && !p->warm_role ? p->path : NULL;
}

/* RAMSPLIT-RE8: how many different pipelines were ever bound, next to how many were made (pc_made). RE Village makes ~12.7k at
 * its title and their driver memory (1.6-2.0 GB on G720/G925) is the biggest thing the server holds; whether the game binds them
 * decides what can be given back. A set of the handles seen at the command stream's binds (server_conn.c, once per pipeline
 * change in a command buffer, not per draw): open addressing over 2^18 slots (2 MB, touched as it fills), filled to 3/4 at
 * most; past that the count stops and the line says so. Handles of destroyed pipelines stay in it (a new pipeline that gets
 * the same handle back counts once), so with heavy churn the count is a floor. */
#define PB_SLOTS (1u << 18)
static uint64_t pb_set[PB_SLOTS];
static uint32_t pb_n, pb_full;
void vkb_pcache_bound(uint64_t pipeline)
{
    if (pipeline) {
        vkb_pcache *lp = cur();
        if (lp && lp->lz_on) lz_bind(lp, pipeline);
    }
    if (!pipeline || __atomic_load_n(&pb_full, __ATOMIC_RELAXED)) return;
    uint64_t h = pipeline * 0x9E3779B97F4A7C15ull;
    for (uint32_t i = (uint32_t)(h >> 46), k = 0; k < PB_SLOTS; i = (i + 1) & (PB_SLOTS - 1), k++) {
        uint64_t cur = __atomic_load_n(&pb_set[i], __ATOMIC_RELAXED);
        if (cur == pipeline) return;
        if (cur) continue;
        if (__atomic_compare_exchange_n(&pb_set[i], &cur, pipeline, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            if (__atomic_add_fetch(&pb_n, 1, __ATOMIC_RELAXED) >= PB_SLOTS / 4 * 3) __atomic_store_n(&pb_full, 1, __ATOMIC_RELAXED);
            return;
        }
        if (cur == pipeline) return; /* another thread put the same one there */
    }
}

/* Different pipelines bound so far; *full: the set stopped counting (the number is a floor). */
uint64_t vkb_pcache_bound_count(int *full)
{
    *full = (int)__atomic_load_n(&pb_full, __ATOMIC_RELAXED);
    return __atomic_load_n(&pb_n, __ATOMIC_RELAXED);
}

/* RAMCENSUS (server_ramcensus.c, log only): the lazy pipelines count's table is the census's pipeline list. The census marks the
 * app's creates by kind (its own entry for a handle the count did not record), its destroys, and counts the live ones. */
static vkb_pcache *census_cache(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    return p && p->lz_on ? p : NULL;
}

uint32_t vkb_pcache_census_kind(vkb_srv_table *t, const VkPipeline *h, uint32_t n, int compute)
{
    vkb_pcache *p = census_cache(t);
    uint32_t miss = 0;
    for (uint32_t i = 0; !p && i < n; i++) miss += h[i] != VK_NULL_HANDLE;
    if (!p) return miss;
    pthread_mutex_lock(&p->lzlock);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t k = (uint64_t)h[i];
        if (!k) continue;
        int64_t j = lz_find(p, k);
        if (j >= 0 && (p->lz_f[j] & LZ_GONE)) p->lz_f[j] = LZ_CONLY; /* a handle given again that the count did not record */
        if (j < 0) {
            lz_put(p, k, LZ_CONLY);
            j = lz_find(p, k);
        }
        if (j < 0) miss++;
        else p->lz_f[j] |= compute ? LZ_CCOMP : LZ_CGFX;
    }
    pthread_mutex_unlock(&p->lzlock);
    return miss;
}

int vkb_pcache_census_gone(vkb_srv_table *t, VkPipeline h)
{
    vkb_pcache *p = census_cache(t);
    if (!p || !h) return -1;
    pthread_mutex_lock(&p->lzlock);
    int64_t j = lz_find(p, (uint64_t)h);
    int f = j >= 0 && !(p->lz_f[j] & LZ_GONE) ? p->lz_f[j] : -1;
    if (f >= 0) p->lz_f[j] |= LZ_GONE;
    pthread_mutex_unlock(&p->lzlock);
    return f;
}

int vkb_pcache_census_pipes(vkb_srv_table *t, uint64_t live[3][2])
{
    vkb_pcache *p = census_cache(t);
    if (!p) return 0;
    pthread_mutex_lock(&p->lzlock);
    for (uint32_t j = 0; j < p->lz_cap; j++) {
        uint8_t f = p->lz_f[j];
        if (!p->lz_h[j] || (f & LZ_GONE)) continue;
        live[f & LZ_CCOMP ? 1 : f & LZ_CGFX ? 0 : 2][!!(f & LZ_BOUND)]++;
    }
    pthread_mutex_unlock(&p->lzlock);
    return 1;
}

/* ------------------------------------------------------------------ LAZYPIPE (server_lazypipe.c, the layer right above this one)
 * A create whose key a cache of the device holds may be deferred to its first bind. Deferral changes none of this layer's counts:
 * a deferred create counts as found now (n_hit, once per key as pc_make counts), so the new-generation rule (gen_wanted: new > found)
 * decides as it would without deferral (a deferred key not counted would start a generation sooner, and the deferred keys would
 * leave the file: compiled again at the next start); its key stays in `keys` (the file's list). Its make at
 * the first bind comes back through pc_make with vkb_pcache_lazy_making set: counted once (seen), not again in the count mode. */
__thread int vkb_pcache_lazy_making;
unsigned vkb_pcache_save_seq;

int vkb_pcache_lazy_verdict(vkb_srv_table *t, int compute, const void *ci, uint64_t *key)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    *key = 0;
    if (!p || p->warm_role || frozen(p) || p->no_session) return -1;
    uint64_t k = compute ? key_comp(p, (const VkComputePipelineCreateInfo *)ci) : key_gfx(p, (const VkGraphicsPipelineCreateInfo *)ci);
    *key = k;
    if (!k || __atomic_load_n(&p->parked, __ATOMIC_ACQUIRE)) return -1; /* parked: a make would make the cache again first */
    pthread_mutex_lock(&p->klock);
    int found = ks_has(&p->keys, k) || ks_has(&p->fresh, k) || ks_has(&p->sidekeys, k) || ks_has(&p->pkeys, k);
    pthread_mutex_unlock(&p->klock);
    return found;
}

int vkb_pcache_lazy_take(vkb_srv_table *t, uint64_t key, uint64_t standin)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p || !key) return 0;
    pthread_mutex_lock(&p->klock);
    int found = ks_has(&p->keys, key) || ks_has(&p->fresh, key) || ks_has(&p->sidekeys, key) || ks_has(&p->pkeys, key), rep = 0;
    if (found) {
        rep = ks_has(&p->seen, key);
        if (ks_add(&p->seen, key)) p->n_fast++, p->n_hit++; /* as pc_make counts a found one (a find: under the slow line) */
    }
    pthread_mutex_unlock(&p->klock);
    if (!found) return 0;
    __atomic_add_fetch(&p->lazy_hold, 1, __ATOMIC_RELAXED);
    made_now(p); /* part of a create burst: no park now */
    if (p->lz_on) { /* the count mode sees it as what it is: a found create (its binds count on the stand-in) */
        pthread_mutex_lock(&p->lzlock);
        p->lz_c++, p->lz_keyed++, p->lz_found++;
        if (rep) p->lz_rep++;
        lz_put(p, standin, LZ_FOUND);
        lz_line(p, 0);
        pthread_mutex_unlock(&p->lzlock);
    }
    return 1;
}

/* LAZYNEW (server_lazypipe.c VKBRIDGE_LAZY_NEW): a create whose key no cache of the device lists is deferred too. A lazy hold is
 * taken (no park while it waits) and the count mode sees it as what it is, a new create; nothing is marked seen or counted found:
 * its make at the first bind goes through pc_make, which counts it (found by build time or a compile) as any create. 1: taken. */
int vkb_pcache_lazy_take_new(vkb_srv_table *t, uint64_t key, uint64_t standin)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p || !key || p->warm_role || frozen(p) || p->no_session || __atomic_load_n(&p->parked, __ATOMIC_ACQUIRE)) return 0;
    __atomic_add_fetch(&p->lazy_hold, 1, __ATOMIC_RELAXED);
    made_now(p);
    if (p->lz_on) {
        pthread_mutex_lock(&p->klock);
        int rep = ks_has(&p->seen, key);
        pthread_mutex_unlock(&p->klock);
        pthread_mutex_lock(&p->lzlock);
        p->lz_c++, p->lz_keyed++, p->lz_new++;
        if (rep) p->lz_rep++;
        lz_put(p, standin, LZ_NEW);
        lz_line(p, 0);
        pthread_mutex_unlock(&p->lzlock);
    }
    return 1;
}

/* PIPEEVICT (server_lazypipe.c VKBRIDGE_PIPE_EVICT=1): a pipeline of this key is to be destroyed and made again at its bind. 1 when a cache of the
 * device holds the key (the make later is a find: no compile) and is not parked; then a lazy hold is taken (no park while evicted pipelines wait; the
 * caller gives it back with vkb_pcache_lazy_unhold when the pipeline is made again or destroyed). 0: nothing taken. The hold is taken first, the parked
 * state read after it, so a park that starts later sees the hold. */
int vkb_pcache_evict_hold(vkb_srv_table *t, uint64_t key)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p || !key || p->warm_role || frozen(p) || p->no_session) return 0;
    __atomic_add_fetch(&p->lazy_hold, 1, __ATOMIC_RELAXED);
    int ok = !__atomic_load_n(&p->parked, __ATOMIC_ACQUIRE);
    if (ok) {
        pthread_mutex_lock(&p->klock);
        ok = ks_has(&p->keys, key) || ks_has(&p->fresh, key) || ks_has(&p->sidekeys, key) || ks_has(&p->pkeys, key);
        pthread_mutex_unlock(&p->klock);
    }
    if (!ok) __atomic_sub_fetch(&p->lazy_hold, 1, __ATOMIC_RELAXED);
    return ok;
}

void vkb_pcache_lazy_unhold(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (p) __atomic_sub_fetch(&p->lazy_hold, 1, __ATOMIC_RELAXED);
}

void vkb_pcache_stats(uint64_t *pipelines, uint64_t *bytes)
{
    *pipelines = __atomic_load_n(&pc_made, __ATOMIC_RELAXED);
    *bytes = 0;
    pthread_mutex_lock(&pc_lock);
    for (vkb_pcache *p = pc_list; p; p = p->next)
        *bytes += __atomic_load_n(&p->mem_size, __ATOMIC_RELAXED) + __atomic_load_n(&p->aux_size, __ATOMIC_RELAXED) + __atomic_load_n(&p->ov_size, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&pc_lock);
}

/* ------------------------------------------------------------------ the server's own compiles */

/* A cache for compiles the server makes on a device of its own (the startup probe's transcoder
 * builds): <dir>/<vendor>-<device>-<cacheUUID>-<name>.vkpc, loaded here, written back by
 * vkb_pcache_own_close. VK_NULL_HANDLE without a cache directory or with VKBRIDGE_NO_PCACHE. */
VkPipelineCache vkb_pcache_own_open(const vkb_dispatch *r, const VkPhysicalDeviceProperties *gpu, VkDevice d, const char *name, char *path,
                                    size_t cap)
{
    path[0] = 0;
    const char *off = vkb_srv_env("VKBRIDGE_NO_PCACHE");
    if (!pc_dir || (off && *off && strcmp(off, "0")) || !r->vkCreatePipelineCache || !r->vkGetPipelineCacheData) return VK_NULL_HANDLE;
    /* Imagination's driver: no saved data handed back (see the top); here by its vendor (no physical device to ask
     * the driverID of; phones with these GPUs run Imagination's driver), and the build compiles without a cache */
    const char *why = NULL;
    int ro = reload_off_env(&why);
    if (ro > 0 || (ro < 0 && gpu->vendorID == 0x1010)) return VK_NULL_HANDLE;
    const VkPhysicalDeviceProperties props = *gpu;
    char uuid[2 * VK_UUID_SIZE + 1];
    for (int i = 0; i < VK_UUID_SIZE; i++) snprintf(uuid + 2 * i, 3, "%02x", props.pipelineCacheUUID[i]);
    snprintf(path, cap, "%s/%04x-%04x-%s-%s.vkpc", pc_dir, props.vendorID, props.deviceID, uuid, name);
    pc_map m = map_file(path, file_limit(), NULL);
    if (m.data && !header_for(&props, m.data, m.size)) unmap_file(&m);
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, m.size, m.data};
    VkPipelineCache c = VK_NULL_HANDLE;
    if (r->vkCreatePipelineCache(d, &ci, NULL, &c) != VK_SUCCESS && m.data) {
        ci.initialDataSize = 0;
        ci.pInitialData = NULL;
        if (r->vkCreatePipelineCache(d, &ci, NULL, &c) != VK_SUCCESS) c = VK_NULL_HANDLE;
    }
    unmap_file(&m);
    return c;
}

/* Written back when it grew (the build added to it), then destroyed. */
void vkb_pcache_own_close(const vkb_dispatch *r, VkDevice d, VkPipelineCache c, const char *path)
{
    if (!c) return;
    size_t size = 0, had = 0;
    struct stat st;
    if (path[0] && stat(path, &st) == 0) had = (size_t)st.st_size;
    if (path[0] && r->vkGetPipelineCacheData(d, c, &size, NULL) == VK_SUCCESS && size > had) {
        pthread_mutex_lock(&save_lock);
        int rc = save_to(r, d, c, path, file_limit(), &size), e = errno;
        pthread_mutex_unlock(&save_lock);
        if (rc == 0) VKB_INFO("pipeline cache %s saved (%zu KB)", path, size >> 10);
        else if (rc == 1) VKB_WARN("pipeline cache %s would be %zu KB, over the limit for one program (VKBRIDGE_PCACHE_MAX_MB); not saved", path, size >> 10);
        else if (vkb_cache_write_failed("a pipeline cache", e)) VKB_WARN("pipeline cache %s not saved: %s", path, strerror(e));
    }
    r->vkDestroyPipelineCache(d, c, NULL);
}

/* ------------------------------------------------------------------ the converter cache shared by the programs of a driver */

/* The BC converters (server_emu_bcn.c) are game independent: the same SPIR-V and layout in every program. They compiled into
 * each program's own pipeline cache (<vendor>-<device>-<cacheUUID>-<program>.vkpc), so a second game on the phone compiled every
 * one of them again (a Mali takes 1-10 s over each; the biggest were cut by the compile watchdog under load). Here they compile
 * into one cache file for the driver: <dir>/<vendor>-<device>-<cacheUUID>-bcconv-<driver version>-<hash of our converter SPIR-V>.vkpc.
 * The file's name is its key: a driver update (another cache UUID or version) or a converter that changed (another hash) finds no
 * file of its own and starts one, and the files of the same GPU under any other key go (a stale one is never loaded); the driver's
 * own header check still refuses data that is not its build's. Not where the driver cannot reload its caches (memonly: PowerVR
 * keeps today's no-save, no-reload rule, the Pixel's hang history). Saved after each converter that was made (the saver and the
 * build), at the device's end, and when a compile cut at the limit ends (vkb_pcache_late_end); never over PC_CONV_MAX.
 * VKBRIDGE_TEST_BCCONV_SALT / _DRV (host tests) change the converter hash / the driver identity in the key. */
#define PC_CONV_MAX (16u << 20)

static void conv_save(vkb_pcache *p, const char *when)
{
    vkb_srv_table *t = p->t;
    if (!p->conv || !__atomic_exchange_n(&p->conv_dirty, 0, __ATOMIC_RELAXED)) return;
    size_t size = 0;
    if (t->real.vkGetPipelineCacheData(t->device, p->conv, &size, NULL) != VK_SUCCESS || size <= p->conv_saved) return;
    struct stat st;
    if (stat(p->conv_path, &st) == 0 && (size_t)st.st_size >= size) { /* another process saved as much or more */
        p->conv_saved = size;
        return;
    }
    uint64_t t0 = vkb_hitch_now();
    int rc = save_to(&t->real, t->device, p->conv, p->conv_path, PC_CONV_MAX, &size), e = errno;
    if (rc == 0) {
        p->conv_saved = size;
        VKB_INFO("device %u: converter cache %s saved (%zu KB) in %.1f ms, %s", t->id, p->conv_path, size >> 10, (vkb_hitch_now() - t0) / 1e6, when);
        vkb_cache_write_ok();
    } else if (rc == 1) {
        if (!p->conv_told++) VKB_WARN("device %u: converter cache %s would be %zu KB, over its %u MB limit; not saved", t->id, p->conv_path, size >> 10, PC_CONV_MAX >> 20);
    } else if (vkb_cache_write_failed("a converter cache", e)) {
        VKB_WARN("device %u: converter cache %s not saved: %s", t->id, p->conv_path, strerror(e));
    }
}

/* The device's converter cache, opened from its file (or empty): VK_NULL_HANDLE where none is used (no pcache, memonly, a pre-caching
 * device, no cache directory). *loaded: the bytes of data it started with (0: a driver or converter set new to this phone).
 * srchash: the hash of every converter's SPIR-V (vkb_emu_bcn_source_hash). Called again: the same cache. */
VkPipelineCache vkb_pcache_conv_open(vkb_srv_table *t, uint64_t srchash, size_t *loaded)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (loaded) *loaded = 0;
    if (!p || !pc_dir || p->memonly || p->warm_role || p->no_session) return VK_NULL_HANDLE;
    pthread_mutex_lock(&save_lock);
    if (p->conv) {
        pthread_mutex_unlock(&save_lock);
        if (loaded) *loaded = p->conv_loaded;
        return p->conv;
    }
    VkPhysicalDeviceProperties props;
    t->real.vkGetPhysicalDeviceProperties(t->physical, &props);
    const VkPhysicalDeviceProperties real = props;
    const char *salt = getenv("VKBRIDGE_TEST_BCCONV_SALT"), *drv = getenv("VKBRIDGE_TEST_BCCONV_DRV");
    if (salt && *salt && strcmp(salt, "0")) srchash = (srchash ^ (uint64_t)atoi(salt)) * 0x100000001b3ull;
    if (drv && *drv && strcmp(drv, "0")) props.driverVersion ^= 0x5a5a5a5au;
    char uuid[2 * VK_UUID_SIZE + 1], pre[48], name[160];
    for (int i = 0; i < VK_UUID_SIZE; i++) snprintf(uuid + 2 * i, 3, "%02x", props.pipelineCacheUUID[i]);
    snprintf(pre, sizeof(pre), "%04x-%04x-", props.vendorID, props.deviceID);
    snprintf(name, sizeof(name), "%s%s-bcconv-%08x-%016llx.vkpc", pre, uuid, props.driverVersion, (unsigned long long)srchash);
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", pc_dir, name);
    /* this GPU's converter caches under any other key are stale: gone (they were the converters' of an older build or driver) */
    DIR *d = opendir(pc_dir);
    int gone = 0;
    for (struct dirent *de; d && (de = readdir(d));) {
        size_t n = strlen(de->d_name);
        if (strncmp(de->d_name, pre, strlen(pre)) || !strstr(de->d_name, "-bcconv-") || n < 5 || strcmp(de->d_name + n - 5, ".vkpc") ||
            !strcmp(de->d_name, name))
            continue;
        char old[640];
        snprintf(old, sizeof(old), "%s/%s", pc_dir, de->d_name);
        if (unlink(old) == 0) gone++;
        strcat(old, ".bc"); /* its converters' mark line */
        unlink(old);
    }
    if (d) closedir(d);
    pc_map m = map_file(path, PC_CONV_MAX, NULL);
    if (m.data && !header_for(&real, m.data, m.size)) unmap_file(&m);
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, m.size, m.data};
    VkPipelineCache c = VK_NULL_HANDLE;
    if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &c) != VK_SUCCESS && m.data) {
        ci.initialDataSize = 0;
        ci.pInitialData = NULL;
        if (t->real.vkCreatePipelineCache(t->device, &ci, NULL, &c) != VK_SUCCESS) c = VK_NULL_HANDLE;
    }
    size_t got = c ? m.size : 0;
    if (c && !m.data) got = 0;
    unmap_file(&m);
    if (c) {
        snprintf(p->conv_path, sizeof(p->conv_path), "%s", path);
        p->conv_loaded = p->conv_saved = got;
        p->conv_dirty = 0;
        p->conv = c;
        VKB_INFO("device %u: converter cache %s (%zu KB loaded)%s", t->id, path, got >> 10, gone ? "; a stale one of another converter set or driver build removed" : "");
    }
    pthread_mutex_unlock(&save_lock);
    if (loaded) *loaded = got;
    return c;
}

uint64_t vkb_pcache_conv_late(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    return p ? __atomic_load_n(&p->conv_late, __ATOMIC_ACQUIRE) : 0;
}

/* The converter cache's file ("<it>.bc" is the converters' mark file next to it), NULL: none in use. */
const char *vkb_pcache_conv_file(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    return p && p->conv ? p->conv_path : NULL;
}

/* A converter compiled (or was found) through the converter cache: saved now where the saver is not in it, else at its next turn. */
VkResult vkb_pcache_create_compute_conv(vkb_srv_table *t, const VkComputePipelineCreateInfo *ci, VkPipeline *out)
{
    vkb_pcache *p = t->pcache;
    if (!p || !p->conv) return vkb_pcache_create_compute(t, ci, out);
    VkPipelineCache c = p->conv;
    __atomic_add_fetch(&pc_made, 1, __ATOMIC_RELAXED);
    VkResult r = t->real.vkCreateComputePipelines(t->device, c, 1, ci, NULL, out);
    if (r == VK_SUCCESS) {
        __atomic_store_n(&p->conv_dirty, 1, __ATOMIC_RELAXED);
        if (pthread_mutex_trylock(&save_lock) == 0) {
            if (p->conv == c) conv_save(p, "after a converter");
            pthread_mutex_unlock(&save_lock);
        }
    }
    return r;
}

/* Before the device's pipeline cache goes: a last save, then the converter cache goes. */
void vkb_pcache_conv_close(vkb_srv_table *t)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    if (!p) return;
    pthread_mutex_lock(&save_lock);
    VkPipelineCache c = p->conv;
    if (c) {
        if (__atomic_load_n(&p->conv_dirty, __ATOMIC_RELAXED)) conv_save(p, "at the device's end");
        p->conv = VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&save_lock);
    if (c) t->real.vkDestroyPipelineCache(t->device, c, NULL);
}

/* From the compile watchdog (server_guard.c): a compile on t timed out after a contained crash on t
 * (call: the timed-out call). Where t's cache came from its file at this start, the driver is taken as
 * wedged by that data: the file is set aside and nothing of t's cache is saved or merged again (see the
 * top). Said once per device. No lock is taken: the timed-out call's own thread holds the cache's read
 * lock, and the saver may be inside the wedged driver. */
void vkb_pcache_wedged(vkb_srv_table *t, const char *call)
{
    vkb_pcache *p = t ? t->pcache : NULL;
    /* Imagination's driver only (asked at the device's start: no driver call here, the driver may be wedged):
     * on Mali and every other driver a crash followed by a timeout keeps the cache and the stuck-pipeline
     * notes exactly as before (a game's cache is not dropped, a spinning shader still gets its stand-in). */
    if (!p || !p->img) return;
    if (!p || p->warm_role || __atomic_exchange_n(&p->wedged, 1, __ATOMIC_ACQ_REL)) return;
    if (!p->loaded) {
        VKB_WARN("device %u: %s timed out after a contained crash; its pipeline cache started empty, so it is kept (nothing of this run is "
                 "saved)", t->id, call);
        return;
    }
    __atomic_store_n(&p->aside, 1, __ATOMIC_RELEASE);
    char aside[600];
    size_t n = strlen(p->path);
    if (n > 5 && !strcmp(p->path + n - 5, ".vkpc")) snprintf(aside, sizeof(aside), "%.*s.wedged.vkpc", (int)(n - 5), p->path);
    else snprintf(aside, sizeof(aside), "%s.wedged.vkpc", p->path);
    if (rename(p->path, aside) == 0)
        VKB_WARN("device %u: pipeline cache %s set aside as %s: %s timed out after a contained crash with it loaded (the driver "
                 "wedged on that data); the next start compiles without it, and nothing of this run is saved",
                 t->id, p->path, aside, call);
    else
        VKB_WARN("device %u: pipeline cache %s could not be set aside (%s) after %s timed out following a contained crash; nothing of "
                 "this run is saved", t->id, p->path, strerror(errno), call);
}

/* 1 when t's cache wedged the driver and was set aside (vkb_pcache_wedged): the compile watchdog then
 * notes no stuck pipelines for t (they wait on the lock the crash left, not on their own code; a later
 * run without that cache builds them). */
int vkb_pcache_aside(const vkb_srv_table *t)
{
    const vkb_pcache *p = t ? t->pcache : NULL;
    return p && __atomic_load_n(&p->aside, __ATOMIC_ACQUIRE);
}

/* Before the device is destroyed (by the app, or after its process went): what the app's caches
 * hold goes into ours, a last save, then the caches go. */
void vkb_pcache_device_destroy(vkb_srv_table *t)
{
    vkb_pcache *p = t->pcache;
    if (!p) return;
    pthread_mutex_lock(&pc_lock);
    for (vkb_pcache **pp = &pc_list; *pp; pp = &(*pp)->next) {
        if (*pp == p) {
            *pp = p->next; /* p->next is left as it was: the saver may be stepping from p */
            break;
        }
    }
    pthread_mutex_unlock(&pc_lock);
    vkb_pcache_conv_close(t); /* (the emulation closes it first; here for one that did not) */
    pthread_mutex_lock(&save_lock); /* after the saver's save of it, if it is in one */
    /* parked with something to save beside it (the app's caches go into it): made again first; else the file holds all */
    /* (an app's EXTERNALLY_SYNCHRONIZED caches are never merged: no reason to make it again, LAZYLOAD's Zink explorer.exe) */
    if (p->dirty || apps_to_merge(p)) unpark(p, "at the device's end");
    /* lost: nothing merged, nothing saved (said only when there was something to save) */
    if (!(p->dirty || p->apps) || !lost_skip(p, "at the device's end")) {
        if (!p->warm_role) fold(p);
        if (p->warm_role ? p->apps != NULL : merge_apps(p, 1) > 0) p->dirty = 1;
        if (p->dirty) save(p, "at the device's end", 1);
        if (p->ov_on) ov_save(p, "at the device's end");
    }
    if (p->warm_game) /* full, dropped for memory, not written, or the device lost: the file lacks some */
        __atomic_store_n(&warm_all_saved, !p->dirty && !p->nomerge_warned && !p->save_err && !__atomic_load_n(&p->full, __ATOMIC_RELAXED) &&
                         !vkb_lost_is(t) && !__atomic_load_n(&p->aside, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    pthread_mutex_unlock(&save_lock);
    if (p->warm_role)
        VKB_INFO("device %u: Steam's shader pre-caching made %llu pipelines with caches of its own and %llu with ours; %u saves to %s%s", t->id,
                 (unsigned long long)__atomic_load_n(&p->with_app, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&p->with_ours, __ATOMIC_RELAXED),
                 p->warm_saves, p->path, __atomic_load_n(&p->full, __ATOMIC_RELAXED) ? " (full)" : "");
    if (!p->warm_role && !p->memonly) {
        char cs[200];
        VKB_INFO("device %u: pipeline cache %s %s; %u new generation(s)%s; %llu KB of saved cache handed to the driver this session", t->id,
                 p->path, counts_str(p, cs, sizeof(cs)), p->gens, __atomic_load_n(&p->full, __ATOMIC_RELAXED) ? " (full)" : "",
                 (unsigned long long)(__atomic_load_n(&p->handed, __ATOMIC_RELAXED) >> 10));
        if (__atomic_load_n(&p->routes, __ATOMIC_RELAXED))
            VKB_INFO("device %u: %llu pipelines made with %u of the app's caches made empty were made with the program's cache", t->id,
                     (unsigned long long)__atomic_load_n(&p->routed, __ATOMIC_RELAXED), __atomic_load_n(&p->routes, __ATOMIC_RELAXED));
        pthread_mutex_lock(&p->klock);
        uint64_t of = p->ov_found, ob = p->ov_built, on = p->ov_noted;
        pthread_mutex_unlock(&p->klock);
        if (of || ob || on)
            VKB_INFO("device %u: pipeline cache overflow %s: this session %llu found in it, %llu built into it, %llu compiled past the full file noted "
                     "for the next start; %u save(s)%s", t->id, p->ov_path, (unsigned long long)of, (unsigned long long)ob, (unsigned long long)on,
                     p->ov_saves, __atomic_load_n(&p->ov_full, __ATOMIC_RELAXED) ? " (full)" : "");
    }
    t->dt.vkCreateGraphicsPipelines = p->create_gfx;
    t->dt.vkCreateComputePipelines = p->create_compute;
    if (p->sp_on) {
        if (t->dt.vkCmdBindPipeline == pc_CmdBindPipeline) t->dt.vkCmdBindPipeline = p->bind_pipe;
        if (t->dt.vkDestroyPipeline == pc_DestroyPipeline) t->dt.vkDestroyPipeline = p->destroy_pipe;
        pthread_mutex_lock(&p->splock);
        sp_line(p, 1);
        for (uint32_t i = 0; i < p->sp_alias.cap; i++)
            if (p->sp_alias.k[i] && p->sp_alias.k[i] != SP_DEAD) free((void *)(uintptr_t)p->sp_alias.v[i]);
        for (uint32_t i = 0; i < p->sp_byreal.cap; i++)
            if (p->sp_byreal.k[i] && p->sp_byreal.k[i] != SP_DEAD) free((void *)(uintptr_t)p->sp_byreal.v[i]);
        spm_free(&p->sp_alias), spm_free(&p->sp_byreal), spm_free(&p->sp_byhash);
        pthread_mutex_unlock(&p->splock);
    }
    pthread_mutex_destroy(&p->splock);
    t->dt.vkCreatePipelineCache = p->create_cache;
    t->dt.vkDestroyPipelineCache = p->destroy_cache;
    if (t->dt.vkCreateShaderModule == pc_CreateShaderModule) t->dt.vkCreateShaderModule = p->create_module;
    if (t->dt.vkDestroyShaderModule == pc_DestroyShaderModule) t->dt.vkDestroyShaderModule = p->destroy_module;
    for (pc_app *a = p->apps, *next; a; a = next) {
        next = a->next;
        p->destroy_cache(t->device, a->cache, NULL); /* left behind by the app */
        free(a);
    }
    /* a wedged one is left to the device's end: destroying it may wait on the lock the driver kept */
    if (!__atomic_load_n(&p->wedged, __ATOMIC_RELAXED)) {
        t->real.vkDestroyPipelineCache(t->device, p->cache, NULL);
        if (p->rc) t->real.vkDestroyPipelineCache(t->device, p->rc, NULL);
        if (p->side) t->real.vkDestroyPipelineCache(t->device, p->side, NULL);
        if (p->ovc) t->real.vkDestroyPipelineCache(t->device, p->ovc, NULL);
    }
    ks_free(&p->keys);
    ks_free(&p->fresh);
    ks_free(&p->sidekeys);
    ks_free(&p->pkeys);
    ks_free(&p->ckeys);
    ks_free(&p->relist);
    ks_free(&p->seen);
    ks_free(&p->wkeys);
    ks_free(&p->lz_xseen);
    ks_free(&p->ovkeys);
    ks_free(&p->ovwant);
    ks_free(&p->ovpend);
    ks_free(&p->ovmiss);
    pthread_mutex_destroy(&p->ov_mx);
    pthread_mutex_lock(&p->lzlock);
    if (p->lz_on) lz_line(p, 1);
    free(p->lz_h), free(p->lz_f);
    p->lz_h = NULL, p->lz_f = NULL, p->lz_cap = p->lz_n = 0;
    pthread_mutex_unlock(&p->lzlock);
    pthread_mutex_destroy(&p->lzlock);
    free(p->mods.h);
    free(p->mods.v);
    pthread_mutex_destroy(&p->klock);
    pthread_rwlock_destroy(&p->use);
    pthread_mutex_destroy(&p->alock);
    pthread_mutex_destroy(&p->park_mx);
    t->pcache = NULL;
    free(p->warm);
    free(p->warm_id);
    free(p);
}
