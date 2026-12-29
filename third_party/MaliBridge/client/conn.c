/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Client transport: one Unix-socket connection per thread (the server mirrors it with one thread),
 * so calls from different threads run in parallel exactly as they would on a local driver.
 */
#define _GNU_SOURCE
#include "vkb_client.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ logging */

static int log_level_v = -1;
static FILE *log_file;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

int vkb_log_level(void)
{
    if (log_level_v < 0) {
        const char *d = getenv("VKBRIDGE_DEBUG");
        log_level_v = d && *d && strcmp(d, "0") ? VKB_LOG_DEBUG : VKB_LOG_WARN;
        const char *v = getenv("VKBRIDGE_LOG_LEVEL");
        if (v) log_level_v = atoi(v);
        const char *f = getenv("VKBRIDGE_CLIENT_LOG");
        if (f && *f) log_file = fopen(f, "ae");
    }
    return log_level_v;
}

static void log_msg(int level, const char *msg);

void vkb_log(int level, const char *fmt, ...)
{
    if (level > vkb_log_level()) return;
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    log_msg(level, msg);
}

/* A line that is informational but always wanted (the default-on statistics: VKBRIDGE_WAIT_STATS):
 * tagged info, written at any log level but VKBRIDGE_LOG_LEVEL below 0 (nothing at all). */
void vkb_log_info_always(const char *fmt, ...)
{
    if (vkb_log_level() < 0) return;
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    log_msg(VKB_LOG_INFO, msg);
}

static void log_msg(int level, const char *msg)
{
    static const char *const tags[] = {"error", "warning", "info", "debug"};
    char comm[32] = "?";
    FILE *cf = fopen("/proc/self/comm", "re");
    if (cf) {
        if (fgets(comm, sizeof(comm), cf)) comm[strcspn(comm, "\n")] = 0;
        fclose(cf);
    }
    pthread_mutex_lock(&log_lock);
    fprintf(stderr, "vkbridge %s [%s %d]: %s\n", tags[level & 3], comm, getpid(), msg);
    if (log_file) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        struct tm tm;
        localtime_r(&ts.tv_sec, &tm);
        fprintf(log_file, "%02d:%02d:%02d.%03ld vkbridge-client %s [%s %d]: %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec,
                ts.tv_nsec / 1000000, tags[level & 3], comm, getpid(), msg);
        fflush(log_file);
    }
    pthread_mutex_unlock(&log_lock);
}

/* The first time each call returns each error, one warning: games often stop on a failed submit,
 * wait or present with a message of their own (Stray's DXGI_ERROR_DEVICE_RESET, #21) or none at
 * all, and until now neither log said which call failed. The line names the call, the result, the
 * frames presented so far and the CLOCK_MONOTONIC time (as in vkbridge-frames-<pid>.txt), so it
 * can be placed against the server's log. Callers test the result first (vkb_note_error); this
 * runs only on an error. */
static const char *result_name(VkResult r)
{
    switch (r) {
#define R(x) case x: return #x;
    R(VK_TIMEOUT) R(VK_NOT_READY) R(VK_ERROR_OUT_OF_HOST_MEMORY) R(VK_ERROR_OUT_OF_DEVICE_MEMORY) R(VK_ERROR_INITIALIZATION_FAILED)
    R(VK_ERROR_DEVICE_LOST) R(VK_ERROR_MEMORY_MAP_FAILED) R(VK_ERROR_LAYER_NOT_PRESENT) R(VK_ERROR_EXTENSION_NOT_PRESENT)
    R(VK_ERROR_FEATURE_NOT_PRESENT) R(VK_ERROR_INCOMPATIBLE_DRIVER) R(VK_ERROR_TOO_MANY_OBJECTS) R(VK_ERROR_FORMAT_NOT_SUPPORTED)
    R(VK_ERROR_FRAGMENTED_POOL) R(VK_ERROR_UNKNOWN) R(VK_ERROR_OUT_OF_POOL_MEMORY) R(VK_ERROR_INVALID_EXTERNAL_HANDLE)
    R(VK_ERROR_FRAGMENTATION) R(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS) R(VK_ERROR_SURFACE_LOST_KHR)
    R(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) R(VK_ERROR_OUT_OF_DATE_KHR) R(VK_ERROR_VALIDATION_FAILED_EXT)
    R(VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT)
#undef R
    default: return "an error";
    }
}

#define FIRST_ERRORS 64
static struct {
    const char *call;
    VkResult r;
} first_errors[FIRST_ERRORS];
static uint32_t first_error_count;
static pthread_mutex_t first_error_lock = PTHREAD_MUTEX_INITIALIZER;

void vkb_first_error(const char *call, VkResult r)
{
    pthread_mutex_lock(&first_error_lock);
    for (uint32_t i = 0; i < first_error_count; i++)
        if (first_errors[i].r == r && !strcmp(first_errors[i].call, call)) {
            pthread_mutex_unlock(&first_error_lock);
            return;
        }
    uint32_t n = first_error_count;
    if (n <= FIRST_ERRORS) first_error_count++;
    if (n < FIRST_ERRORS) {
        first_errors[n].call = call;
        first_errors[n].r = r;
    }
    pthread_mutex_unlock(&first_error_lock);
    if (n == FIRST_ERRORS) VKB_WARN("more Vulkan errors returned to the game; not logged");
    if (n >= FIRST_ERRORS) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    VKB_WARN("%s returned %s (%d) to the game, the first time; %llu frames presented, t=%.3f%s", call, result_name(r), (int)r,
             (unsigned long long)vkb_frames_presented(), ts.tv_sec + ts.tv_nsec / 1e9,
             r == VK_ERROR_DEVICE_LOST ? " (games report this as a lost or reset device)"
             : r > 0 ? " (the driver may not return this here; DXVK reports it as a reset device)" : "");
}

/* ------------------------------------------------------------------ connection */

/* The async-send timer's counts of one thread (see vkb_call_exec): kept in the thread's own connection, so that counting a call
 * touches no thread-local of its own (in the ICD library each costs a __tls_get_addr call). */
typedef struct async_timer {
    uint64_t n;                  /* async requests sent */
    uint64_t tn, tns;            /* the sampled ones and their time, the lock and flush time inside them taken out (the plain append) */
    uint64_t lock_ns, lock_n;    /* waits for the queue's lock (another thread, the flusher, held it): every one timed */
    uint64_t flush_ns, flush_n;  /* flushes this thread did (queue full): every one timed */
    uint64_t max_ns, start;      /* the longest lock wait or flush; the window's start */
    uint64_t kind[4];            /* the calls by kind (async_kind): vkCmd*, descriptor writes, command buffer begin/end/reset, other */
    uint64_t ring_full_ns, ring_full_n; /* VKBRIDGE_AQ_RING: waits for ring space (the server/flusher behind: today's AQ_HARD) */
    uint64_t ring_sync_ns, ring_sync_n; /* VKBRIDGE_AQ_RING: a synchronous call's waits for entries other threads were still writing */
    uint64_t dsc[8];             /* vkUpdateDescriptorSets by shape (vkb_async_note_desc): copies-only calls, copies, copies that continue
                                    the one before (would fold), writes-only calls, writes, mixed calls; merged calls, folded copies */
} async_timer;

typedef struct vkb_conn {
    int sock;
    int spare;              /* a dup of sock at another high number: the connection survives a stray close of sock (conn_stray_closed) */
    dev_t sdev;             /* the socket's identity (fstat at connect): checked only when a send fails (conn_stray_closed) */
    ino_t sino;
    int dead;
    uint32_t epoch;
    vkb_enc enc;            /* reused request buffer */
    uint8_t *in;
    size_t incap;
    vkb_arena arena;
    int busy;
    async_timer at;
} vkb_conn;

static uint64_t process_token;
/* VKBRIDGE_STATS (vkb_stats_count): messages written to the socket and their bytes, headers
 * included - what each side pays a syscall, a header and an ordering step for. */
static int stat_period = -1;
static uint64_t stat_msgs, stat_wire, stat_msgs_total, stat_wire_total;
static void stat_wire_add(uint64_t msgs, uint64_t bytes)
{
    if (stat_period <= 0) return;
    __atomic_add_fetch(&stat_msgs, msgs, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_wire, bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_msgs_total, msgs, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_wire_total, bytes, __ATOMIC_RELAXED);
}
/* The last asynchronous request's sequence number in this process (see vkb_msg_hdr). */
static uint64_t async_seq;
static uint32_t fork_epoch;
static pthread_key_t conn_key;
static pthread_once_t conn_once = PTHREAD_ONCE_INIT;
static __thread vkb_conn *tls_conn;

/* Is fd still the socket this connection made? (fstat: only on the error path and at thread exit, never per message.) */
static int conn_is_ours(const vkb_conn *c, int fd)
{
    struct stat st;
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_ino == c->sino && st.st_dev == c->sdev;
}

static void conn_free(vkb_conn *c)
{
    if (!c) return;
    /* a number a stray close freed and something else took is not ours to close */
    if (conn_is_ours(c, c->sock)) close(c->sock);
    if (conn_is_ours(c, c->spare)) close(c->spare);
    vkb_enc_free(&c->enc);
    free(c->in);
    vkb_arena_free(&c->arena);
    free(c);
}

static void async_note_flush(vkb_conn *c);

static void conn_thread_exit(void *p)
{
    async_note_flush(p); /* the thread's last async-send line */
    conn_free(p);
}

/* Asynchronous requests of the whole process wait here and are written out in one go, ahead of
 * the next synchronous request any thread makes (or when the queue grows large). They carry their
 * sequence numbers, so whichever connection carries them, the server runs them in order.
 *
 * Normally the queue is one vkbBatch message (server_conn.c run_batch): the first request opens
 * it with the next sequence number and every request until the flush is appended to it as a u32
 * (command | table << 16), a u32 size and its payload padded to 8 bytes. DXVK sends ~100k small
 * requests a second (a descriptor set allocation and an update per draw, Subnautica 2026-10-12);
 * as messages of their own, each cost both sides a header, an ordering wait and a wake-up.
 * On by default (vkb_desc_batch); VKBRIDGE_DESC_BATCH=0, VKBRIDGE_NO_DESC_BATCH=1 or
 * VKBRIDGE_DESC_BATCH_NOFRAME=1 send one message per request, as before v0.5.5. */
static pthread_mutex_t aq_lock = PTHREAD_MUTEX_INITIALIZER;
/* VKBRIDGE_AQ_ADAPTIVE=1 (11-21, off by default until measured on a device): the queue's lock spins a little before it
 * sleeps (glibc's adaptive mutex). The appends it guards are short (~0.7 us); Elden Ring's 7 GXWorkers each waited 1.16-1.32 s
 * per 10 s on it in ~180-205k waits (~6.5 us each: a futex sleep and wake-up per wait, Mali-G925 tablet). Same lock, same order. */
static int aq_adaptive;
static void aq_lock_init(void)
{
    const char *e = getenv("VKBRIDGE_AQ_ADAPTIVE");
    aq_adaptive = 0;
#if defined(__GLIBC__) /* PTHREAD_MUTEX_ADAPTIVE_NP is an enum value in glibc, not a macro (an #ifdef on it is always false) */
    if (e && !strcmp(e, "1")) {
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        aq_adaptive = pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ADAPTIVE_NP) == 0 && pthread_mutex_init(&aq_lock, &a) == 0;
        pthread_mutexattr_destroy(&a);
        if (aq_adaptive) return;
    }
#else
    (void)e;
#endif
    pthread_mutex_init(&aq_lock, NULL);
}
__attribute__((constructor)) static void aq_lock_ctor(void) { aq_lock_init(); }
static uint8_t *aq_buf;
static size_t aq_len, aq_cap;
/* VKBRIDGE_DESC_MERGE: the copies-only vkUpdateDescriptorSets queued last (its sub-entry's offset in aq_buf), valid while aq_len is
 * still its end: the next such call of the same device is merged into it (aq_merge_copies) */
static size_t aq_uds_off = (size_t)-1, aq_uds_end;
#define AQ_FLUSH (256u << 10)
/* The queue's socket writes happen OUTSIDE aq_lock (2026-11-10, RE3 / Tomb Raider / BL2: dxvk-cs waited 1.1-1.4 s of every 10 s
 * on this lock, ~91 us a wait, max 3.8-7.2 ms, while its holder - mostly the flusher, else a synchronous caller - was inside
 * send(), which blocks when the server's thread is behind and keeps the lock while its thread is preempted). Under the lock a
 * writer only takes what is queued (aq_take_locked: the buffer swapped for a spare) and reads the sequence numbers; it writes
 * after unlocking. Two batches can then reach the server on two connections in either order: the server runs requests by
 * sequence number whatever connection carries them (server_conn.c order_wait), as it does for any two threads' messages.
 * At AQ_FLUSH the appending thread hands the write to the flusher instead of doing it itself; only at AQ_HARD (the flusher
 * behind too) does it write itself: the old backpressure, without holding the lock. VKBRIDGE_AQ_LOCKED_WRITES=1: every write
 * under the lock as before (the A/B arm). */
#define AQ_HARD (4u * AQ_FLUSH)
#define AQ_SPARES 2
static uint8_t *aq_spare[AQ_SPARES];
static size_t aq_spare_cap[AQ_SPARES];
static int aq_inflight; /* batches taken out of the queue and not yet written (under aq_lock) */
static pthread_cond_t aq_idle = PTHREAD_COND_INITIALIZER;
typedef struct aq_taken {
    uint8_t *buf;
    size_t len, cap;
} aq_taken;

/*
 * VKBRIDGE_AQ_RING=1 (Elden Ring piece 3, default off until a device ABAB): the async queue as a
 * lock-free byte ring, many writers and one reader at a time. Elden Ring's 7 GXWorkers each queue ~650k async calls per 10 s and
 * waited ~1.6 s of it for aq_lock (s43); merging under that lock (DESC_MERGE) made every hold longer and lost 40 %. Here an async call
 * takes NO lock: one atomic add on ring_rsv reserves its bytes (its place in the one total order, as the lock order was), it copies
 * today's vkbBatch sub-entry (u32 cmd | table << 16, u32 size, payload padded to 8) into the ring, and sets the done flag of the
 * entry's first 8-byte slot. Consumers (the flusher, a synchronous call, a writer waiting for space, exit) take aq_lock, walk the
 * done prefix from ring_taken, give it the next seq as one vkbBatch and write it (header + one or two ring pieces) after unlocking;
 * the server sees the same bytes. A synchronous call (or one with fds, or past RING_BIG) first has every entry reserved before it
 * sent (waiting for writers still copying: short), then goes as before with barrier = async_seq. A full ring makes the writer a
 * consumer (today's AQ_HARD backpressure). Positions are absolute (u64); vkb_async_seq_last/vkb_async_ran use them while the ring is
 * on (synced_pos: what finished synchronous calls covered). DESC_MERGE is ignored (nothing is patched). Memory: 1 MB + 128 KB, made
 * at the first async call with the switch on.
 */
#define RING_SZ (1u << 20)
#define RING_MASK ((uint64_t)RING_SZ - 1)
#define RING_BIG (RING_SZ / 4)
#define RING_INFLIGHT 8
typedef struct ring_cursor {
    uint64_t v;
} __attribute__((aligned(64))) ring_cursor;
static ring_cursor ring_rsv, ring_freed; /* atomic: reserved up to; sent up to (writers may reuse below it) */
static uint64_t ring_taken;              /* under aq_lock: taken by consumers up to */
static uint8_t *ring_buf, *ring_done;    /* the bytes; one flag per 8-byte slot (1: an entry starting here is written) */
static struct {
    uint64_t start, end;
    int sent;
} ring_fl[RING_INFLIGHT];               /* under aq_lock: batches taken and not yet written, oldest first */
static int ring_fl_n;
static int ring_ready;                  /* atomic: the ring serves async calls (the legacy queue flushed, flusher started) */
static int ring_sleeping;               /* atomic: the flusher waits on aq_cond for an entry */
static int ring_due;                    /* atomic: a fast create / sync-fd export waits for the flusher to take what is reserved */
static int ring_failed;                 /* the ring could not be made: the old queue */
static uint64_t synced_pos;             /* atomic: the ring position finished synchronous calls covered */
static int ring_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_AQ_RING");
        v = e && atoi(e) > 0;
    }
    return v;
}
static inline int ring_active(void) { return __atomic_load_n(&ring_ready, __ATOMIC_ACQUIRE); }

static int aq_locked_writes(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_AQ_LOCKED_WRITES");
        v = e && *e && strcmp(e, "0") != 0;
    }
    return v;
}

static int write_all(int sock, const void *p, size_t n, size_t *sent)
{
    const uint8_t *b = p;
    *sent = 0;
    while (n) {
        ssize_t r = send(sock, b, n, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        b += r;
        n -= (size_t)r;
        *sent += (size_t)r;
    }
    return 0;
}

static int move_high(int s);
static int dup_cloexec(int s);

/* A library that closes fds it does not own (Mesa 26.0.8's DRI3 error path in loader_dri3_helper.c closes fds an X request
 * already took, and one it never set) can close our socket, and the number then is a pipe or a dma-buf: the next send or
 * receive says ENOTSOCK / EBADF. Every connection keeps a second number for its socket (a dup, also high). A failed call
 * with one of those errors, on a number that is no longer the socket we made, goes on the spare: the same connection, so
 * the server's state, the order of the requests and a reply not read yet all stay; then a new spare is made. The old
 * number is not closed: it is not ours any more. With both numbers gone nothing is changed from before: the call fails and
 * the device is lost. (Not a new connection: the server ends a program's objects when its last connection ends.) */
static int conn_stray_closed(vkb_conn *c, int err)
{
    if ((err != ENOTSOCK && err != EBADF) || conn_is_ours(c, c->sock)) return 0;
    if (!conn_is_ours(c, c->spare)) return 0;
    int old = c->sock;
    c->sock = c->spare;
    c->spare = move_high(dup_cloexec(c->sock));
    VKB_WARN("bridge socket fd %d was closed or reused by the program (%s); went on with its spare fd %d (spare now %d)", old, strerror(err), c->sock, c->spare);
    return 1;
}

/* A transfer is tried again on the spare only when it moved nothing: after a partial send the server has part of the message
 * (resending would send the bytes and the fds twice), after a partial receive part of the reply is gone (reading on would take
 * payload for a header). Then it fails as it did before: the device is lost, the stream is not desynchronised. */
static int conn_write_all(vkb_conn *c, const void *p, size_t n)
{
    size_t done;
    int r = write_all(c->sock, p, n, &done);
    if (r < 0) {
        int e = errno;
        if (done == 0 && conn_stray_closed(c, e)) return write_all(c->sock, p, n, &done);
        errno = e;
    }
    return r;
}

static int conn_send_msg(vkb_conn *c, const vkb_msg_hdr *h, const void *payload, const int *fds, int nfds)
{
    size_t done;
    int r = vkb_send_msg_p(c->sock, h, payload, fds, nfds, &done);
    if (r < 0) {
        int e = errno;
        if (done == 0 && conn_stray_closed(c, e)) return vkb_send_msg(c->sock, h, payload, fds, nfds);
        errno = e;
    }
    return r;
}

static int conn_recv_msg(vkb_conn *c, vkb_msg_hdr *h, uint8_t **buf, size_t *cap, int *fds, int *nfds)
{
    size_t done;
    int r = vkb_recv_msg_p(c->sock, h, buf, cap, fds, nfds, &done);
    if (r < 0) {
        int e = errno;
        if (done == 0 && conn_stray_closed(c, e)) return vkb_recv_msg(c->sock, h, buf, cap, fds, nfds);
        errno = e;
    }
    return r;
}

static int aq_flush_locked(vkb_conn *conn)
{
    if (!aq_len) return 0;
    int r = conn_write_all(conn, aq_buf, aq_len);
    aq_len = 0;
    aq_uds_off = (size_t)-1;
    if (aq_cap > (4u << 20)) {
        free(aq_buf);
        aq_buf = NULL;
        aq_cap = 0;
    }
    return r;
}

/* Under aq_lock: what is queued leaves the queue (a spare buffer, or none, takes its place); the caller writes it with
 * aq_write_taken after unlocking, then gives the buffer back with aq_give_back. Nothing queued: t->len 0, nothing to do. */
static void aq_take_locked(aq_taken *t)
{
    t->buf = aq_buf;
    t->len = aq_len;
    t->cap = aq_cap;
    if (!aq_len) return;
    aq_buf = NULL;
    aq_cap = 0;
    aq_len = 0;
    aq_uds_off = (size_t)-1; /* what it pointed into left with the queue */
    for (int i = 0; i < AQ_SPARES; i++)
        if (aq_spare[i]) {
            aq_buf = aq_spare[i];
            aq_cap = aq_spare_cap[i];
            aq_spare[i] = NULL;
            break;
        }
    aq_inflight++;
}

/* Not under aq_lock. */
static int aq_write_taken(vkb_conn *conn, const aq_taken *t)
{
    return t->len ? conn_write_all(conn, t->buf, t->len) : 0;
}

/* Under aq_lock: the written buffer back to the spares (one above 4 MB, or with the spares full, is freed). */
static void aq_give_back_locked(aq_taken *t)
{
    if (!t->len) return;
    int kept = 0;
    for (int i = 0; i < AQ_SPARES && !kept && t->cap <= (4u << 20); i++)
        if (!aq_spare[i]) {
            aq_spare[i] = t->buf;
            aq_spare_cap[i] = t->cap;
            kept = 1;
        }
    if (!kept) free(t->buf);
    t->buf = NULL;
    t->len = 0;
    if (--aq_inflight == 0) pthread_cond_broadcast(&aq_idle);
}

/* The flusher's own counts ("async flusher" line, every WAIT_STATS period when its writes took >= 1 % of it): the time it spent
 * writing the queue to the socket - before 2026-11-10 with aq_lock held, i.e. what the other threads' "lock wait" waited for. */
static struct {
    uint64_t start, n, bytes, ns, max_ns;
} aq_fstat;
static void aq_flusher_note(uint64_t t0, uint64_t t1, size_t bytes);

/* The flusher: asynchronous requests do not wait for the next synchronous one forever - another
 * thread may be blocked in the server on work they would start (a submit that signals what it is
 * waiting for). It sends what is queued ~100 us after it was queued, batching what follows. */
static pthread_cond_t aq_cond = PTHREAD_COND_INITIALIZER;
static int aq_flusher_started;
static int aq_flusher_gone; /* it could not connect, or lost its connection */
static uint64_t aq_first_ns;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static vkb_conn *get_conn(void);
static void ring_flusher(vkb_conn *conn);
static int syncfd_side(void);

static void *aq_flusher(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "vkb-flush", 0, 0, 0); /* else it carries the name of the thread that started it (often dxvk-cs) */
    vkb_conn *conn = get_conn();
    pthread_mutex_lock(&aq_lock);
    if (!conn) {
        aq_flusher_gone = 1;
        pthread_mutex_unlock(&aq_lock);
        return NULL;
    }
    for (;;) {
        while (!aq_len && !ring_active()) pthread_cond_wait(&aq_cond, &aq_lock);
        if (ring_active() && !aq_len) {
            pthread_mutex_unlock(&aq_lock);
            ring_flusher(conn);
            return NULL;
        }
        uint64_t due = aq_first_ns + 100000, now = now_ns();
        if (now < due && aq_len < AQ_FLUSH / 4) {
            pthread_mutex_unlock(&aq_lock);
            struct timespec ts = {0, (long)(due - now)};
            nanosleep(&ts, NULL);
            pthread_mutex_lock(&aq_lock);
            continue;
        }
        size_t bytes = aq_len;
        uint64_t t0 = now_ns();
        int r;
        if (aq_locked_writes()) {
            r = aq_flush_locked(conn);
        } else {
            aq_taken t;
            aq_take_locked(&t);
            pthread_mutex_unlock(&aq_lock);
            r = aq_write_taken(conn, &t);
            pthread_mutex_lock(&aq_lock);
            aq_give_back_locked(&t);
        }
        aq_flusher_note(t0, now_ns(), bytes);
        if (r < 0) {
            conn->dead = 1;
            aq_flusher_gone = 1;
            break;
        }
    }
    pthread_mutex_unlock(&aq_lock);
    return NULL;
}

/* Under aq_lock. */
static int aq_grow(size_t need)
{
    size_t nc = aq_cap ? aq_cap : 65536;
    while (nc < need) nc *= 2;
    uint8_t *nb = realloc(aq_buf, nc);
    if (!nb) return -1;
    aq_buf = nb;
    aq_cap = nc;
    return 0;
}

/* Under aq_lock. */
static void aq_start_flusher(void)
{
    if (aq_flusher_started) return;
    aq_flusher_started = 1;
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, aq_flusher, NULL) != 0) aq_flusher_started = 0;
    pthread_attr_destroy(&a);
}

static int ring_drain(vkb_conn *conn, uint64_t target, async_timer *at);
static void aq_exit_flush(void)
{
    vkb_conn *c = tls_conn;
    if (!c || c->dead) return;
    if (ring_active()) ring_drain(c, __atomic_load_n(&ring_rsv.v, __ATOMIC_ACQUIRE), NULL);
    pthread_mutex_lock(&aq_lock);
    aq_flush_locked(c);
    /* batches other threads took out of the queue and are still writing (at most 200 ms): exit must not cut one */
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 200000000L;
    if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
    while ((aq_inflight > 0 || ring_fl_n > 0) && pthread_cond_timedwait(&aq_idle, &aq_lock, &until) == 0) {}
    pthread_mutex_unlock(&aq_lock);
}

static void atfork_child(void)
{
    aq_len = 0;
    aq_uds_off = (size_t)-1;
    aq_flusher_started = 0;
    aq_flusher_gone = 0;
    aq_inflight = 0; /* the parent's writers are not in the child; their buffers stay with the parent */
    for (int i = 0; i < AQ_SPARES; i++) aq_spare[i] = NULL;
    memset(&aq_fstat, 0, sizeof(aq_fstat));
    /* the ring (VKBRIDGE_AQ_RING): empty again; the parent's buffers are the child's copies, reused */
    ring_rsv.v = ring_freed.v = ring_taken = 0;
    ring_fl_n = 0;
    ring_ready = ring_sleeping = ring_due = 0;
    synced_pos = 0;
    if (ring_done) memset(ring_done, 0, RING_SZ / 8);
    pthread_cond_init(&aq_cond, NULL);
    pthread_cond_init(&aq_idle, NULL);
    aq_lock_init();
    /* The child must not talk on the parent's sockets: new token, new connections. */
    fork_epoch++;
    process_token = 0;
    async_seq = 0;
    tls_conn = NULL; /* the old one is leaked deliberately: its socket belongs to the parent too */
}

static void conn_init_once(void)
{
    pthread_key_create(&conn_key, conn_thread_exit);
    pthread_atfork(NULL, NULL, atfork_child);
    atexit(aq_exit_flush);
}

void vkb_conn_after_fork(void) { atfork_child(); }

static uint64_t make_token(void)
{
    uint64_t t = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, &t, sizeof(t)) != sizeof(t)) t = 0;
        close(fd);
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    t ^= ((uint64_t)getpid() << 32) ^ (uint64_t)ts.tv_nsec ^ (uint64_t)ts.tv_sec * 1000003u;
    return t ? t : 1;
}

/* Where the socket and the memfd fallback go without XDG_RUNTIME_DIR: /tmp (glibc, unchanged). Android has no
 * /tmp; the DroidDeck-Bionic launcher sets TMPDIR (the guest root's tmp), so that comes first there. */
#ifdef __ANDROID__
static const char *vkb_fallback_dir(void)
{
    const char *t = getenv("TMPDIR");
    return t && *t ? t : "/data/local/tmp";
}
#define VKB_FALLBACK_DIR() vkb_fallback_dir()
#else
#define VKB_FALLBACK_DIR() "/tmp"
#endif

static const char *socket_path(void)
{
    const char *p = getenv(VKB_DEFAULT_SOCKET_ENV);
    if (p && *p) return p;
    static char buf[256];
    const char *rd = getenv("XDG_RUNTIME_DIR");
    snprintf(buf, sizeof(buf), "%s/vkbridge.sock", rd && *rd ? rd : VKB_FALLBACK_DIR());
    return buf;
}

/* Which persistent pipeline cache the server should give this process, appended to the process
 * name in the hello ("name@key"; servers without the convention just see a longer name).
 *   steam<id>       a Steam game (SteamAppId, else SteamGameId, as Steam and Proton set them);
 *   steam<id>.run   Steam's shader pre-caching (fossilize_replay) replaying what this device
 *                   recorded of the game (an archive under shadercache/<id>/steamapprun_...);
 *   steam<id>.dl    the same for the collections Steam downloaded (shadercache/<id>/...).
 * The game merges the two pre-caching files into its own when it starts, so "Processing Vulkan
 * shaders" warms the cache the game loads (it used to fill a fossilize_repla cache nothing read).
 * VKBRIDGE_PCACHE_KEY=<name> overrides (letters, digits, '-', '_', '.'). Empty: none known. */
static int all_digits(const char *s, size_t n)
{
    if (!n || n > 20) return 0;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9') return 0;
    return !(n == 1 && s[0] == '0');
}

static void pcache_key(const char *comm, char *out, size_t cap)
{
    out[0] = 0;
    const char *k = getenv("VKBRIDGE_PCACHE_KEY");
    if (k && *k) {
        snprintf(out, cap, "%s", k);
        return;
    }
    char id[24] = "";
    int fossilize = !strncmp(comm, "fossilize", 9), run = 0;
    if (fossilize) {
        /* Steam runs it on the archives in steamapps/shadercache/<appid>/fozpipelinesv6/; the
         * replayer's own child processes get the same arguments. */
        enum { CMD_MAX = 65536 };
        char *cmd = malloc(CMD_MAX);
        int fd = cmd ? open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC) : -1;
        ssize_t n = 0;
        while (fd >= 0 && n < CMD_MAX - 1) {
            ssize_t r = read(fd, cmd + n, (size_t)(CMD_MAX - 1 - n));
            if (r <= 0) break;
            n += r;
        }
        if (fd >= 0) close(fd);
        if (cmd) cmd[n] = 0;
        for (ssize_t i = 0; n > 0 && i < n;) {
            const char *arg = cmd + i;
            size_t len = strnlen(arg, (size_t)(n - i));
            const char *sc = memmem(arg, len, "shadercache/", 12);
            if (sc) {
                const char *d = sc + 12;
                size_t dn = strspn(d, "0123456789");
                if (d[dn] == '/' && all_digits(d, dn) && !id[0]) snprintf(id, sizeof(id), "%.*s", (int)dn, d);
                if (strstr(arg, "/steamapprun_pipeline_cache")) run = 1;
            }
            i += (ssize_t)len + 1;
        }
        free(cmd);
    }
    if (!id[0]) {
        const char *names[2] = {"SteamAppId", "SteamGameId"};
        for (int i = 0; i < 2 && !id[0]; i++) {
            const char *v = getenv(names[i]);
            if (v && all_digits(v, strlen(v))) snprintf(id, sizeof(id), "%s", v);
        }
    }
    if (id[0]) snprintf(out, cap, "steam%s%s", id, fossilize ? (run ? ".run" : ".dl") : "");
}

/* Which translator build this process runs (12-01), for the server's pipeline recipes (server_recipe_layer.c): a recipe
 * holds the create infos one DXVK / vkd3d-proton build made, and another build makes other SPIR-V for every shader
 * (Overwatch, a Mali-G925 tablet: DXVK 3.2-nightly matched 0 of 346 pipelines of a seed recorded with Proton's 3.1.1).
 * Their engine name and version are the same across those builds, so the DLLs the game loads are hashed: Wine maps
 * PE images through its server's temp files (not the DLL's path in /proc/self/maps, G720 tablet 12-01), so the files are read
 * where Proton puts them: $WINEPREFIX/drive_c/windows/system32 holds the picked package's DLLs byte for byte (G720 tablet 12-01:
 * d3d11.dll there = the picked DD-dxvk 3.2+11 package's). dxvk: d3d11 + dxgi (one package: every DLL of a build changes
 * with it), vkd3d: d3d12 + d3d12core; 0 when none is there (not Wine, no prefix). Once per process (the hello), ~15 MB
 * read. The same hash: tools/recipe_xlid.py. */
static uint64_t fnv_file(uint64_t h, const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return h;
    static __thread unsigned char buf[65536];
    ssize_t n;
    uint64_t size = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) h = (h ^ buf[i]) * 0x100000001b3ull;
        size += (uint64_t)n;
    }
    close(fd);
    for (int b = 0; b < 8; b++) h = (h ^ (uint8_t)(size >> (8 * b))) * 0x100000001b3ull;
    return h;
}

static uint64_t translator_hash(const char *prefix, const char *const *names)
{
    uint64_t h = 0xcbf29ce484222325ull;
    int found = 0;
    for (int i = 0; names[i]; i++) {
        char path[1024];
        struct stat st;
        snprintf(path, sizeof(path), "%s/drive_c/windows/system32/%s", prefix, names[i]);
        if (stat(path, &st) || !S_ISREG(st.st_mode)) continue;
        for (const char *q = names[i]; *q; q++) h = (h ^ (uint8_t)*q) * 0x100000001b3ull;
        h = fnv_file(h, path);
        found = 1;
    }
    return found ? (h | 1) : 0;
}

static void translator_ids(uint64_t *dxvk, uint64_t *vkd3d)
{
    static const char *const dx[] = {"d3d11.dll", "dxgi.dll", NULL};
    static const char *const vk[] = {"d3d12.dll", "d3d12core.dll", NULL};
    *dxvk = *vkd3d = 0;
    const char *pfx = getenv("WINEPREFIX");
    if (!pfx || !*pfx) return;
    *dxvk = translator_hash(pfx, dx);
    *vkd3d = translator_hash(pfx, vk);
}

/* The socket's number is moved up to 256 or above (F_DUPFD_CLOEXEC): a stray close() of a low number (a freshly received
 * dma-buf fd, an X request's buffer fd) does not reach it. No room (a low RLIMIT_NOFILE): it stays where it is. */
static int dup_cloexec(int s)
{
    return s < 0 ? -1 : fcntl(s, F_DUPFD_CLOEXEC, 0);
}

static int move_high(int s)
{
    if (s < 0) return -1;
    static const int bases[] = {256, 128};
    for (unsigned i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
        if (s >= bases[i]) return s;
        int h = fcntl(s, F_DUPFD_CLOEXEC, bases[i]);
        if (h >= 0) {
            close(s);
            return h;
        }
    }
    return s;
}

static int do_connect(vkb_conn *c)
{
    const char *path = socket_path();
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(a.sun_path)) {
        VKB_ERR("socket path too long: %s", path);
        return -1;
    }
    strcpy(a.sun_path, path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
        VKB_ONCE(VKB_LOG_ERROR, "cannot reach the Vulkan bridge server at %s: %s", path, strerror(errno));
        close(s);
        return -1;
    }
    s = move_high(s);
    c->sock = s;
    struct stat sst;
    if (fstat(s, &sst) == 0) {
        c->sdev = sst.st_dev;
        c->sino = sst.st_ino;
    }
    c->spare = move_high(dup_cloexec(s));
    /* Hello: protocol check and which process this thread belongs to. */
    /* Two threads making their first call at once must not each pick a token: the server would
     * take them for two processes, with separate objects and separate async orders. */
    uint64_t token = __atomic_load_n(&process_token, __ATOMIC_ACQUIRE);
    if (!token) {
        uint64_t mine = make_token();
        token = __atomic_compare_exchange_n(&process_token, &token, mine, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? mine : token;
    }
    vkb_enc e;
    vkb_enc_init(&e);
    vkb_enc_u64(&e, VKB_PROTOCOL_HASH);
    vkb_enc_u64(&e, token);
    vkb_enc_u32(&e, (uint32_t)getpid());
    char comm[64] = "?";
    FILE *f = fopen("/proc/self/comm", "re");
    if (f) {
        if (fgets(comm, sizeof(comm), f)) comm[strcspn(comm, "\n")] = 0;
        fclose(f);
    }
    char key[64], hello[200];
    pcache_key(comm, key, sizeof(key));
    /* "name@key#x<dxvk>.<vkd3d>": the translator builds (translator_ids), once per process */
    static uint64_t xl_dxvk, xl_vkd3d;
    static int xl_done;
    if (!__atomic_load_n(&xl_done, __ATOMIC_ACQUIRE)) {
        uint64_t a, b;
        translator_ids(&a, &b);
        xl_dxvk = a, xl_vkd3d = b;
        __atomic_store_n(&xl_done, 1, __ATOMIC_RELEASE);
    }
    char xl[48] = "";
    if (xl_dxvk || xl_vkd3d) snprintf(xl, sizeof(xl), "#x%016llx.%016llx", (unsigned long long)xl_dxvk, (unsigned long long)xl_vkd3d);
    /* "!bg=<thread>": this thread compiles ahead in the background - our DXVK state cache's replay threads (mb-statecache-<n>,
     * dxvk_mb_state_cache.cpp) - so the server lets the game's own compiles go first (server_compile_gate.c vkb_compile_gate_enter_bg) */
    char tname[17] = "", bgm[24] = "";
    prctl(PR_GET_NAME, tname, 0, 0, 0);
    if (!strncmp(tname, "mb-statecache", 13)) snprintf(bgm, sizeof(bgm), "!bg=%s", tname);
    snprintf(hello, sizeof(hello), "%s%s%s%s%s", comm, key[0] ? "@" : "", key, xl, bgm);
    vkb_enc_str(&e, hello);
    vkb_msg_hdr h = {VKB_MAGIC, (uint32_t)e.len, VKB_CMD_vkbHello, 0, 0, 0, 0, 0};
    int ok = vkb_send_msg(s, &h, e.buf, NULL, 0) == 0;
    vkb_enc_free(&e);
    int fds[VKB_MAX_FDS], nfds = 0;
    vkb_msg_hdr rh;
    if (ok) ok = vkb_recv_msg(s, &rh, &c->in, &c->incap, fds, &nfds) == 0 && rh.cmd == VKB_ST_OK && rh.size >= 12;
    if (ok) {
        uint64_t sh;
        uint32_t accepted;
        memcpy(&sh, c->in, 8);
        memcpy(&accepted, c->in + 8, 4);
        if (!accepted) {
            VKB_ONCE(VKB_LOG_ERROR, "the bridge server speaks protocol %016llx, this driver %016llx; update the client ICD",
                     (unsigned long long)sh, (unsigned long long)VKB_PROTOCOL_HASH);
            ok = 0;
        }
    }
    if (!ok) {
        close(s);
        if (c->spare >= 0) close(c->spare);
        c->sock = c->spare = -1;
        return -1;
    }
    return 0;
}

static vkb_conn *get_conn(void)
{
    pthread_once(&conn_once, conn_init_once);
    vkb_conn *c = tls_conn;
    if (c && c->epoch != fork_epoch) c = tls_conn = NULL;
    if (c) return c->dead ? NULL : c;
    c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->sock = c->spare = -1;
    c->epoch = fork_epoch;
    vkb_enc_init(&c->enc);
    if (do_connect(c) < 0) {
        c->dead = 1;
    }
    tls_conn = c;
    pthread_setspecific(conn_key, c);
    return c->dead ? NULL : c;
}

int vkb_connected(void)
{
    return get_conn() != NULL;
}

/* Status polls (vkb_call_poll_next): sent with no barrier and without flushing the queue first.
 * synced_seq: the highest barrier a finished synchronous call carried (every async request up to
 * it has run); last_async_seq: the seq this thread's last async request went out under. */
static __thread int poll_next;
static __thread uint64_t last_async_seq;
static uint64_t synced_seq;
static __thread uint64_t last_call_barrier; /* vkb_call_last_barrier */

void vkb_call_poll_next(void) { poll_next = 1; }

/* VKB_F_FAST_CREATE / VKB_F_CREATE_REQS on this thread's next call (vkb_call_fast_next), and the requirements its vkCreateImage
 * reply carried */
static __thread uint32_t fast_next;
static __thread vkb_fast_reqs fast_got;
void vkb_call_fast_next(uint32_t flags) { fast_next = flags; }
void vkb_fast_reqs_take(vkb_fast_reqs *q)
{
    *q = fast_got;
    fast_got.have = 0;
}
uint64_t vkb_async_seq_last(void) { return last_async_seq; } /* with VKBRIDGE_AQ_RING: the ring position after the thread's last entry */
uint64_t vkb_call_last_barrier(void) { return last_call_barrier; } /* in vkb_async_seq_last's units (ring position with the ring) */
int vkb_async_ran(uint64_t seq)
{
    if (ring_active()) return __atomic_load_n(&synced_pos, __ATOMIC_ACQUIRE) >= seq;
    return __atomic_load_n(&synced_seq, __ATOMIC_ACQUIRE) >= seq;
}

void vkb_call_begin(vkb_call *c, uint32_t cmd, uint32_t table)
{
    /* Not a memset of the whole call plus a copy of the connection's encoder in and out (176 + 2 x 96 bytes per
     * request; ~5% of the client's own CPU in a DXVK frame on the host): the decoder is cleared, and of the encoder
     * only what lives between calls (the buffer and its capacity) moves; its fds[] is read only below nfds. */
    c->d = (vkb_dec){0};
    c->cmd = cmd;
    c->table = table;
    c->flags = 0;
    if (poll_next) c->flags |= VKB_CALL_POLL, poll_next = 0;
    if (fast_next) c->flags |= fast_next, fast_next = 0;
    c->conn = get_conn();
    if (c->conn && !c->conn->busy) {
        c->conn->busy = 1;
        c->e.buf = c->conn->enc.buf;
        c->e.cap = c->conn->enc.cap;
        c->e.len = 0;
        c->e.nfds = 0;
        c->e.oom = 0;
    } else {
        /* No connection, or a nested call: encode into a private buffer. */
        if (c->conn && c->conn->busy) VKB_ERR("internal: nested bridge call (%s)", vkb_cmd_names[cmd]);
        vkb_enc_init(&c->e);
        c->flags |= 0x80000000u;
    }
}

static void release_enc(vkb_call *c)
{
    if (c->flags & 0x80000000u) {
        vkb_enc_free(&c->e);
    } else if (c->conn) {
        c->conn->enc.buf = c->e.buf;
        c->conn->enc.cap = c->e.cap;
        c->conn->busy = 0;
        /* Don't keep a huge buffer around after one big message. */
        if (c->conn->enc.cap > (16u << 20)) {
            vkb_enc_free(&c->conn->enc);
            vkb_enc_init(&c->conn->enc);
        }
    }
}

static int trace_on(void)
{
    static int v = -1;
    if (v < 0) {
        v = getenv("VKBRIDGE_TRACE") && strcmp(getenv("VKBRIDGE_TRACE"), "0");
        /* VKBRIDGE_TRACE_COMM=name: only processes whose name starts so (the whole session shares
         * one environment; Steam's browser GPU process was the one to watch, not gamescope). */
        const char *want = getenv("VKBRIDGE_TRACE_COMM");
        if (v && want && *want) {
            char comm[32] = "";
            FILE *cf = fopen("/proc/self/comm", "re");
            if (cf) {
                if (!fgets(comm, sizeof(comm), cf)) comm[0] = 0;
                fclose(cf);
            }
            v = strncmp(comm, want, strlen(want)) == 0;
        }
    }
    return v;
}

static int knob(int shift, int *known);

/* The server's VKB_KNOB_SYNCFD_SIDE_SHIFT; VKBRIDGE_SYNCFD_SIDE in the guest wins (0 off, else on). */
static int syncfd_side(void)
{
    static int env = -2;
    if (env == -2) {
        const char *v = getenv("VKBRIDGE_SYNCFD_SIDE");
        env = v && *v ? strcmp(v, "0") != 0 : -1;
    }
    if (env >= 0) return env;
    int known;
    return knob(VKB_KNOB_SYNCFD_SIDE_SHIFT, &known) == 1;
}

/* VKBRIDGE_SLOW_MS=<ms>: a round trip that kept its thread longer than that is logged with the
 * command and the thread, for finding what a game waits on when its frames stall. */
static int slow_ms = -1;

static int exec(vkb_call *c);

/* VKBRIDGE_WAIT_STATS=<seconds>: each thread logs, that often, the time it spent in round trips
 * (waiting for the server's reply, ordering included) by command, under its own name (DXVK names
 * its threads), to tell which thread pays for the bridge's waits. On by default since 2026-11-04,
 * every WAIT_STATS_DEFAULT s (0 turns it off): a player's log then says it without a switch. A
 * thread's line is written only when its round trips took at least WAIT_STATS_MIN_PERMILLE of the
 * period (a thread that hardly waits says nothing), at most WAIT_STATS_LINES lines a process; the
 * lines are informational (tagged info at any log level). The round trip is timed once for this
 * and the per-hitch sums (hitch.c): two clock reads. */
#define WAIT_STATS_DEFAULT 10
#define WAIT_STATS_MIN_PERMILLE 10 /* 1 %: 100 ms in 10 s */
#define WAIT_STATS_LINES 2000
static int wait_period = -1, wait_explicit;
static uint32_t wait_lines;
static __thread struct {
    uint64_t ns[VKB_CMD_COUNT];
    uint32_t n[VKB_CMD_COUNT];
    uint64_t start;
} *tw;

static void wait_note(uint32_t cmd, uint64_t ns, uint64_t now)
{
    if (!tw && !(tw = calloc(1, sizeof(*tw)))) return;
    if (!tw->start) tw->start = now;
    tw->ns[cmd] += ns;
    tw->n[cmd]++;
    uint64_t period = (uint64_t)wait_period * 1000000000ull;
    if (now - tw->start < period) return;
    uint64_t total = 0, n = 0;
    for (uint32_t i = 0; i < VKB_CMD_COUNT; i++) total += tw->ns[i], n += tw->n[i];
    /* explicitly asked for (VKBRIDGE_WAIT_STATS set): every thread's line, as before */
    int quiet = !wait_explicit && total * 1000 < (now - tw->start) * WAIT_STATS_MIN_PERMILLE;
    uint32_t no = quiet ? 0 : __atomic_fetch_add(&wait_lines, 1, __ATOMIC_RELAXED);
    if (!quiet && no < WAIT_STATS_LINES) {
        char name[17] = "";
        prctl(PR_GET_NAME, name, 0, 0, 0);
        char line[512];
        int o = snprintf(line, sizeof(line), "waits over %.1fs, thread %s (%ld): %.1f ms in %llu round trips;", (now - tw->start) / 1e9,
                         name, (long)syscall(SYS_gettid), total / 1e6, (unsigned long long)n);
        for (int k = 0; k < 5; k++) {
            uint32_t best = 0;
            for (uint32_t i = 1; i < VKB_CMD_COUNT; i++)
                if (tw->ns[i] > tw->ns[best]) best = i;
            if (!tw->ns[best] || o >= (int)sizeof(line) - 64) break;
            o += snprintf(line + o, sizeof(line) - (size_t)o, " %s %.1f ms (%u)", vkb_cmd_names[best], tw->ns[best] / 1e6, tw->n[best]);
            tw->ns[best] = 0;
        }
        if (no + 1 == WAIT_STATS_LINES)
            snprintf(line + o, sizeof(line) - (size_t)o, " (the last of %u wait lines for this process)", WAIT_STATS_LINES);
        vkb_log_info_always("%s", line);
    }
    memset(tw, 0, sizeof(*tw));
    tw->start = now;
}

/* VKBRIDGE_ASYNC_TIMER: the time each thread spends queuing asynchronous requests (the NOREPLY path of exec(): the wait for the queue's
 * lock, the copy into the batch, a flush when the queue is full) - not covered by "waits over" (those are the round trips), so a
 * thread's idle time could not be told from time spent in the bridge's queue. Every call is counted; one in ASYNC_SAMPLE is timed (two
 * clock reads) and scaled (the plain append), while every wait for the lock and every flush this thread does is timed exactly (rare,
 * and what stalls a thread: a sampled call could miss them). Cost to a game thread: a counter, ~1 ns a call. VKBRIDGE_ASYNC_TIMER=1
 * times every call, 0 turns it off, any other number: sampled, and every thread says its line. A line a WAIT_STATS period for a
 * thread with >= ASYNC_MIN_CALLS calls whose queuing took >= 1 % of the period (no line: less), and one when the thread ends (a
 * window of a second or more):
 *   async sends over 10.0s, thread NAME (tid): N calls, queuing ~X ms (append ~A ms sampled, lock wait L ms in LN, flush F ms in FN, max_us=M)
 * X = A + L + F; max_us is the longest single lock wait or flush, i.e. a stall in the queue shows there. */
#define ASYNC_SAMPLE 64
#define ASYNC_MIN_CALLS 100
#define ASYNC_LINES 1000
static int async_explicit; /* VKBRIDGE_ASYNC_TIMER set (not 0): every thread with calls gets its line */
static int async_mask = -1; /* -1 off; else a call is timed when (count & mask) == 0 (63: one in 64) */
static uint32_t async_lines;
static void async_note_line(async_timer *ta, uint64_t now)
{
    if (!ta->n) return;
    /* what queuing cost: the plain appends (sampled, scaled to all calls) + every lock wait + every flush */
    double append_ms = ta->tn ? ta->tns / 1e6 * (double)ta->n / (double)ta->tn : 0;
    double est_ms = append_ms + (ta->lock_ns + ta->flush_ns + ta->ring_full_ns + ta->ring_sync_ns) / 1e6;
    /* a thread says something only when queuing took >= 1 % of a window of at least a second (as the waits-over lines do), unless asked for all */
    uint64_t win = ta->start && now > ta->start ? now - ta->start : 0;
    int quiet = !async_explicit && (win < 1000000000ull || est_ms * 1e6 * 100 < (double)win);
    if (!quiet && ta->n >= ASYNC_MIN_CALLS && __atomic_fetch_add(&async_lines, 1, __ATOMIC_RELAXED) < ASYNC_LINES) {
        char ring_line[160] = "";
        if (ring_active())
            snprintf(ring_line, sizeof(ring_line), "; ring (VKBRIDGE_AQ_RING=1): full waits %.1f ms in %llu, sync waits %.1f ms in %llu",
                     ta->ring_full_ns / 1e6, (unsigned long long)ta->ring_full_n, ta->ring_sync_ns / 1e6, (unsigned long long)ta->ring_sync_n);
        char name[17] = "";
        prctl(PR_GET_NAME, name, 0, 0, 0);
        vkb_log_info_always("async sends over %.1fs, thread %s (%ld): %llu calls, queuing ~%.1f ms (append ~%.1f ms sampled, lock wait %.1f ms in %llu, "
                            "flush %.1f ms in %llu, max_us=%llu); kinds: vkCmd %llu, descriptor writes %llu, command buffer begin/end/reset %llu, "
                            "other %llu%s; desc: copies-only %llu (copies %llu, would fold %llu), writes-only %llu (writes %llu), mixed %llu, "
                            "merged %llu, folded %llu",
                            win / 1e9, name, (long)syscall(SYS_gettid), (unsigned long long)ta->n, est_ms, append_ms, ta->lock_ns / 1e6,
                            (unsigned long long)ta->lock_n, ta->flush_ns / 1e6, (unsigned long long)ta->flush_n, (unsigned long long)(ta->max_ns / 1000),
                            (unsigned long long)ta->kind[0], (unsigned long long)ta->kind[1], (unsigned long long)ta->kind[2],
                            (unsigned long long)ta->kind[3], aq_adaptive ? "; lock adaptive (VKBRIDGE_AQ_ADAPTIVE=1)" : ring_line,
                            (unsigned long long)ta->dsc[0], (unsigned long long)ta->dsc[1], (unsigned long long)ta->dsc[2], (unsigned long long)ta->dsc[3],
                            (unsigned long long)ta->dsc[4], (unsigned long long)ta->dsc[5], (unsigned long long)ta->dsc[6], (unsigned long long)ta->dsc[7]);
    }
    memset(ta, 0, sizeof(*ta));
    ta->start = now;
}

static void async_note_flush(vkb_conn *c)
{
    if (async_mask >= 0 && c) async_note_line(&c->at, now_ns());
}

/* Under aq_lock (the flusher's loop holds it here). */
static void aq_flusher_note(uint64_t t0, uint64_t t1, size_t bytes)
{
    if (async_mask < 0) return;
    if (!aq_fstat.start) aq_fstat.start = t0;
    uint64_t d = t1 - t0;
    aq_fstat.n++, aq_fstat.bytes += bytes, aq_fstat.ns += d;
    if (d > aq_fstat.max_ns) aq_fstat.max_ns = d;
    uint64_t win = t1 - aq_fstat.start;
    if (wait_period <= 0 || win < (uint64_t)wait_period * 1000000000ull) return;
    if ((async_explicit || aq_fstat.ns * 100 >= win) && __atomic_fetch_add(&async_lines, 1, __ATOMIC_RELAXED) < ASYNC_LINES)
        vkb_log_info_always("async flusher over %.1fs, thread vkb-flush (%ld): %llu writes, %.1f KB, writing %.1f ms (max_us=%llu), %s",
                            win / 1e9, (long)syscall(SYS_gettid), (unsigned long long)aq_fstat.n, aq_fstat.bytes / 1024.0, aq_fstat.ns / 1e6,
                            (unsigned long long)(aq_fstat.max_ns / 1000),
                            aq_locked_writes() ? "the queue's lock held while writing (VKBRIDGE_AQ_LOCKED_WRITES=1)" : "the queue's lock not held while writing");
    memset(&aq_fstat, 0, sizeof(aq_fstat));
    aq_fstat.start = t1;
}

/* A request's kind for the async line (11-21, the aq_lock staging question: what share of a thread's async calls only
 * records into its own command buffer): 0 vkCmd*, 1 a descriptor write (update/copy/allocate/template), 2 a command buffer's
 * begin/end/reset, 3 other. From the command's name, once. */
static uint8_t async_kinds[VKB_CMD_COUNT];
static pthread_once_t async_kinds_once = PTHREAD_ONCE_INIT;
static void async_kinds_init(void)
{
    for (uint32_t i = 0; i < VKB_CMD_COUNT; i++) {
        const char *n = vkb_cmd_names[i];
        uint8_t k = 3;
        if (n && !strncmp(n, "vkCmd", 5)) k = 0;
        else if (n && (strstr(n, "DescriptorSet") || strstr(n, "DescSet"))) k = 1;
        else if (n && (!strcmp(n, "vkBeginCommandBuffer") || !strcmp(n, "vkEndCommandBuffer") || !strcmp(n, "vkResetCommandBuffer")))
            k = 2;
        async_kinds[i] = k;
    }
}

/* client/descriptor.c, before each vkUpdateDescriptorSets: its shape for the async line (11-21, the descriptor-merge question) */
void vkb_async_note_desc(uint32_t nw, uint32_t nc, uint32_t fold)
{
    vkb_conn *c = tls_conn;
    if (!c) return;
    async_timer *t = &c->at;
    if (nw && nc) t->dsc[5]++;
    else if (nc) t->dsc[0]++, t->dsc[1] += nc, t->dsc[2] += fold;
    else if (nw) t->dsc[3]++, t->dsc[4] += nw;
}

/* an async request through exec(), timed when it is the thread's turn; wait_period (the WAIT_STATS period) paces the lines */
static int async_exec(vkb_call *c)
{
    async_timer *ta = &c->conn->at;
    pthread_once(&async_kinds_once, async_kinds_init);
    if (c->cmd < VKB_CMD_COUNT) ta->kind[async_kinds[c->cmd]]++;
    if ((++ta->n & (uint64_t)async_mask) != 0) return exec(c);
    uint64_t t0 = now_ns(), stall0 = ta->lock_ns + ta->flush_ns + ta->ring_full_ns + ta->ring_sync_ns;
    if (!ta->start) ta->start = t0;
    int r = exec(c);
    uint64_t t1 = now_ns(), d = t1 - t0, stall = ta->lock_ns + ta->flush_ns + ta->ring_full_ns + ta->ring_sync_ns - stall0;
    ta->tn++, ta->tns += d > stall ? d - stall : 0;
    if (wait_period > 0 && t1 - ta->start >= (uint64_t)wait_period * 1000000000ull) async_note_line(ta, t1);
    return r;
}

int vkb_call_exec(vkb_call *c)
{
    if (slow_ms < 0) {
        const char *v = getenv("VKBRIDGE_SLOW_MS");
        slow_ms = v ? atoi(v) : 0;
        v = getenv("VKBRIDGE_WAIT_STATS");
        wait_explicit = v && *v;
        wait_period = wait_explicit ? atoi(v) : WAIT_STATS_DEFAULT;
        v = getenv("VKBRIDGE_ASYNC_TIMER");
        async_mask = v && *v ? (atoi(v) == 0 ? -1 : atoi(v) == 1 ? 0 : ASYNC_SAMPLE - 1) : ASYNC_SAMPLE - 1;
        async_explicit = v && *v && atoi(v) != 0;
    }
    int hitch = __atomic_load_n(&vkb_hitch_active, __ATOMIC_RELAXED);
    if (c->flags & VKB_F_NOREPLY) return async_mask >= 0 && c->conn ? async_exec(c) : exec(c);
    if (!slow_ms && wait_period <= 0 && !hitch) return exec(c);
    if (hitch && vkb_hitch_in_present) c->flags |= VKB_F_PRESENT_WAIT; /* the server times it for the present wait split */
    uint64_t t0 = now_ns();
    int r = exec(c);
    uint64_t t1 = now_ns(), ns = t1 - t0, us = ns / 1000;
    if (hitch && r) vkb_hitch_rt(c->cmd, ns); /* the per-hitch sums (hitch.c) */
    if (wait_period > 0) wait_note(c->cmd, ns, t1);
    if (slow_ms && us >= (uint64_t)slow_ms * 1000) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        vkb_log(VKB_LOG_ERROR, "slow %ld.%03ld: %s %llu us (thread %ld)", (long)ts.tv_sec, ts.tv_nsec / 1000000, vkb_cmd_names[c->cmd],
                (unsigned long long)us, (long)syscall(SYS_gettid));
    }
    return r;
}

/* VKBRIDGE_TEST_DROP_ASYNC=<command> (host tests only, asyncgap_test.sh): the first asynchronous request of that
 * command takes its sequence number and is never sent, as one a thread took with it when it ended would be: the
 * server's order wait then has a request that never arrives. */
static int test_drop(uint32_t cmd)
{
    static int want = -2;
    if (want == -2) {
        const char *n = getenv("VKBRIDGE_TEST_DROP_ASYNC");
        int w = -1;
        for (uint32_t i = 0; n && *n && i < VKB_CMD_COUNT; i++)
            if (vkb_cmd_names[i] && !strcmp(vkb_cmd_names[i], n)) w = (int)i;
        want = w;
    }
    if (want < 0 || cmd != (uint32_t)want) return 0;
    want = -1; /* once (under aq_lock) */
    return 1;
}
/* the same without taking it (the ring's lock-free path leaves such a call to the locked one) */
static int test_drop_peek(uint32_t cmd)
{
    if (!getenv("VKBRIDGE_TEST_DROP_ASYNC")) return 0;
    return 1; /* any call while the switch is set: the locked path decides (host tests only) */
}

/* VKBRIDGE_DESC_MERGE=1 (11-21; off by default until a device ABAB): vkd3d-proton without descriptor buffers sends every
 * D3D12 descriptor copy as its own vkUpdateDescriptorSets(0 writes, n copies) (Elden Ring: ~650k descriptor calls per GXWorker per
 * 10 s on a Mali-G925 tablet), each an entry the server decodes and hands the driver alone. A copies-only call whose device matches the
 * copies-only call queued right before it (nothing in between) is merged into that one, and a copy that continues the one before
 * it (same sets and bindings, both element ranges right after) is folded into it (descriptorCount += n). Order is exact: copies in
 * one call run in array order, and nothing sat between the two calls in the one global queue. Never folded inside one set and
 * binding (an overlap would change what is read). The wire format is the one vkUpdateDescriptorSets always had: the server sees a
 * longer copy array. */
static int desc_merge_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_DESC_MERGE");
        v = e && !strcmp(e, "1");
    }
    return v;
}

#define UDS_COPY_RAW sizeof(VkCopyDescriptorSet)
#define UDS_MERGE_MAX 4096
/* a copies-only vkUpdateDescriptorSets payload: its copies (raw structs, pNext NULL each) in *out (up to max); -1 when not of that shape */
static int uds_copies(const uint8_t *p, size_t len, uint64_t *dev, VkCopyDescriptorSet *out, int max)
{
    size_t o = 0;
    uint32_t nw, nc, n;
    if (len < 22) return -1;
    memcpy(dev, p, 8), o = 8;
    memcpy(&nw, p + o, 4), o += 4;
    if (nw) return -1;
    if (p[o++]) { /* a non-NULL pDescriptorWrites with no writes: its count follows */
        if (o + 4 > len) return -1;
        memcpy(&n, p + o, 4), o += 4;
        if (n) return -1;
    }
    if (o + 9 > len) return -1;
    memcpy(&nc, p + o, 4), o += 4;
    if (p[o++] != 1) return -1;
    memcpy(&n, p + o, 4), o += 4;
    if (!n || n != nc || (int)n > max) return -1;
    for (uint32_t i = 0; i < n; i++) {
        o = (o + 7) & ~(size_t)7;
        if (o + UDS_COPY_RAW + 4 > len) return -1;
        memcpy(&out[i], p + o, UDS_COPY_RAW), o += UDS_COPY_RAW;
        uint32_t chain;
        memcpy(&chain, p + o, 4), o += 4;
        if (chain != VKB_CHAIN_END) return -1;
        out[i].pNext = NULL;
    }
    return (int)n;
}

static int uds_continues(const VkCopyDescriptorSet *a, const VkCopyDescriptorSet *b)
{
    return a->srcSet == b->srcSet && a->srcBinding == b->srcBinding && a->dstSet == b->dstSet && a->dstBinding == b->dstBinding &&
           !(a->srcSet == a->dstSet && a->srcBinding == a->dstBinding) && b->srcArrayElement == a->srcArrayElement + a->descriptorCount &&
           b->dstArrayElement == a->dstArrayElement + a->descriptorCount && a->descriptorCount + b->descriptorCount < 65536;
}

/* Under aq_lock, an open vkbBatch: merges this copies-only call into the one queued last; 1 done (nothing else to append), 0 not. */
static int aq_merge_copies(vkb_call *c, async_timer *at)
{
    static VkCopyDescriptorSet a[UDS_MERGE_MAX], b[UDS_MERGE_MAX]; /* under aq_lock */
    if (aq_uds_off == (size_t)-1 || aq_uds_end != aq_len || aq_uds_off + 8 > aq_len) return 0;
    uint32_t sub[2];
    memcpy(sub, aq_buf + aq_uds_off, 8);
    if (sub[0] != (c->cmd | c->table << 16)) return 0;
    uint64_t d1, d2;
    int na = uds_copies(aq_buf + aq_uds_off + 8, sub[1], &d1, a, UDS_MERGE_MAX);
    int nb = na > 0 ? uds_copies(c->e.buf, c->e.len, &d2, b, UDS_MERGE_MAX) : -1;
    if (na <= 0 || nb <= 0 || d1 != d2 || na + nb > UDS_MERGE_MAX) return 0;
    int folded = 0;
    for (int i = 0; i < nb; i++) {
        if (uds_continues(&a[na - 1], &b[i])) a[na - 1].descriptorCount += b[i].descriptorCount, folded++;
        else a[na++] = b[i];
    }
    vkb_enc e;
    vkb_enc_init(&e);
    vkb_enc_u64(&e, d1);
    uint32_t zero = 0, n = (uint32_t)na;
    vkb_enc_bytes(&e, &zero, 4);
    vkb_enc_u8(&e, 0);
    vkb_enc_bytes(&e, &n, 4);
    vkb_enc_u8(&e, 1);
    vkb_enc_u32(&e, n);
    for (int i = 0; i < na; i++) vkb_enc_VkCopyDescriptorSet(&e, &a[i]);
    size_t pad = (8 - (e.len & 7)) & 7, need = aq_uds_off + 8 + e.len + pad;
    if (e.oom || (need > aq_cap && aq_grow(need) < 0)) {
        vkb_enc_free(&e);
        return 0;
    }
    sub[1] = (uint32_t)e.len;
    memcpy(aq_buf + aq_uds_off, sub, 8);
    memcpy(aq_buf + aq_uds_off + 8, e.buf, e.len);
    memset(aq_buf + aq_uds_off + 8 + e.len, 0, pad);
    stat_wire_add(0, 0);
    aq_len = aq_uds_end = need;
    ((vkb_msg_hdr *)aq_buf)->size = (uint32_t)(aq_len - sizeof(vkb_msg_hdr));
    vkb_enc_free(&e);
    if (at) at->dsc[6]++, at->dsc[7] += (uint64_t)folded;
    return 1;
}

/* The queue's lock for an async request: a wait is timed (the try costs what the lock does), and a flush this thread does under
 * it (the queue is full, or the socket is) - the parts of queuing that stall a thread; the append itself is sampled (async_exec). */
static void aq_lock_timed(async_timer *at)
{
    if (!pthread_mutex_trylock(&aq_lock)) return;
    uint64_t t0 = now_ns();
    pthread_mutex_lock(&aq_lock);
    uint64_t d = now_ns() - t0;
    at->lock_ns += d, at->lock_n++;
    if (d > at->max_ns) at->max_ns = d;
}

/* Called with aq_lock held, returns with it held: the full queue written by this thread (outside the lock unless
 * VKBRIDGE_AQ_LOCKED_WRITES=1), timed for the async-send line. */
static int aq_flush_timed(vkb_conn *conn, async_timer *at)
{
    uint64_t t0 = at ? now_ns() : 0;
    int r;
    if (aq_locked_writes()) {
        r = aq_flush_locked(conn);
    } else {
        aq_taken t;
        aq_take_locked(&t);
        pthread_mutex_unlock(&aq_lock);
        r = aq_write_taken(conn, &t);
        pthread_mutex_lock(&aq_lock);
        aq_give_back_locked(&t);
    }
    if (at) {
        uint64_t d = now_ns() - t0;
        at->flush_ns += d, at->flush_n++;
        if (d > at->max_ns) at->max_ns = d;
    }
    return r;
}

/* Under aq_lock, after an append: a queue at AQ_FLUSH goes to the flusher (due now); this thread writes it itself only at
 * AQ_HARD, or when there is no flusher, or with VKBRIDGE_AQ_LOCKED_WRITES=1 (then at AQ_FLUSH, as before). */
static int aq_full(vkb_conn *conn, async_timer *at)
{
    if (aq_len < AQ_FLUSH) return 0;
    if (!aq_locked_writes() && aq_len < AQ_HARD && aq_flusher_started && !aq_flusher_gone) {
        aq_first_ns = 0; /* due now */
        pthread_cond_signal(&aq_cond);
        return 0;
    }
    return aq_flush_timed(conn, at);
}

/* ---- VKBRIDGE_AQ_RING (see ring_rsv above) ---- */

/* Under aq_lock: the done prefix from ring_taken as one batch with the next seq; 0: none (an entry still being written, or 8
 * batches in flight). */
static int ring_take_locked(uint64_t *start, uint64_t *end, uint64_t *seq)
{
    if (ring_fl_n == RING_INFLIGHT) return 0;
    uint64_t t = ring_taken, lim = __atomic_load_n(&ring_rsv.v, __ATOMIC_ACQUIRE);
    while (t < lim && t - ring_taken < RING_SZ / 2) {
        uint8_t *f = &ring_done[(t & RING_MASK) >> 3];
        if (!__atomic_load_n(f, __ATOMIC_ACQUIRE)) break;
        uint32_t sz;
        memcpy(&sz, ring_buf + ((t + 4) & RING_MASK), 4); /* an entry's 8-byte head never wraps: RING_SZ is a multiple of 8 */
        __atomic_store_n(f, 0, __ATOMIC_RELAXED);
        t += 8 + (uint64_t)sz + ((8 - (sz & 7)) & 7);
    }
    if (t == ring_taken) return 0;
    *start = ring_taken, *end = t, *seq = ++async_seq;
    ring_fl[ring_fl_n].start = ring_taken, ring_fl[ring_fl_n].end = t, ring_fl[ring_fl_n].sent = 0;
    ring_fl_n++;
    ring_taken = t;
    return 1;
}

/* Under aq_lock: the batch from `start` is written; space below the oldest batch still being written goes back to the writers. */
static void ring_sent_locked(uint64_t start)
{
    for (int i = 0; i < ring_fl_n; i++)
        if (ring_fl[i].start == start) ring_fl[i].sent = 1;
    int k = 0;
    while (k < ring_fl_n && ring_fl[k].sent) k++;
    if (k) {
        memmove(ring_fl, ring_fl + k, (size_t)(ring_fl_n - k) * sizeof(ring_fl[0]));
        ring_fl_n -= k;
    }
    __atomic_store_n(&ring_freed.v, ring_fl_n ? ring_fl[0].start : ring_taken, __ATOMIC_RELEASE);
    if (!ring_fl_n) pthread_cond_broadcast(&aq_idle);
}

/* Not under aq_lock: one batch (header + the ring's one or two pieces) on conn; the stray-fd retry of conn_write_all. */
static int ring_write(vkb_conn *conn, uint64_t start, uint64_t end, uint64_t seq)
{
    vkb_msg_hdr bh = {VKB_MAGIC, (uint32_t)(end - start), VKB_CMD_vkbBatch, 0, 0, VKB_F_NOREPLY, seq, seq - 1};
    struct iovec iov[3];
    int n = 0;
    iov[n++] = (struct iovec){&bh, sizeof(bh)};
    uint64_t s = start & RING_MASK, len = end - start;
    if (s + len <= RING_SZ) {
        iov[n++] = (struct iovec){ring_buf + s, (size_t)len};
    } else {
        iov[n++] = (struct iovec){ring_buf + s, (size_t)(RING_SZ - s)};
        iov[n++] = (struct iovec){ring_buf, (size_t)(len - (RING_SZ - s))};
    }
    stat_wire_add(1, sizeof(bh) + len);
    size_t total = sizeof(bh) + len, sent = 0;
    int first = 1;
    while (sent < total) {
        struct msghdr m = {0};
        m.msg_iov = iov;
        m.msg_iovlen = (size_t)n;
        ssize_t r = sendmsg(conn->sock, &m, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (first && sent == 0 && conn_stray_closed(conn, errno)) continue;
            return -1;
        }
        first = 0;
        sent += (size_t)r;
        while (n && (size_t)r >= iov[0].iov_len) r -= (ssize_t)iov[0].iov_len, memmove(iov, iov + 1, (size_t)(--n) * sizeof(iov[0]));
        if (n && r) iov[0].iov_base = (uint8_t *)iov[0].iov_base + r, iov[0].iov_len -= (size_t)r;
    }
    return 0;
}

/* Not under aq_lock: one batch taken and written by this thread; 1 done, 0 nothing to take, -1 the connection failed. */
static int ring_send_one(vkb_conn *conn)
{
    uint64_t a, b, q;
    pthread_mutex_lock(&aq_lock);
    int got = ring_take_locked(&a, &b, &q);
    pthread_mutex_unlock(&aq_lock);
    if (!got) return 0;
    int r = ring_write(conn, a, b, q);
    pthread_mutex_lock(&aq_lock);
    ring_sent_locked(a);
    pthread_mutex_unlock(&aq_lock);
    return r < 0 ? -1 : 1;
}

static void ring_pause(unsigned *spins)
{
    if (++*spins < 64) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    } else {
        sched_yield();
    }
}

/* Not under aq_lock: every entry reserved before `target` taken and written (some may go on other threads' connections). */
static int ring_drain(vkb_conn *conn, uint64_t target, async_timer *at)
{
    uint64_t t0 = 0;
    unsigned spins = 0;
    for (;;) {
        pthread_mutex_lock(&aq_lock);
        int covered = ring_taken >= target;
        pthread_mutex_unlock(&aq_lock);
        if (covered) break;
        int r = ring_send_one(conn);
        if (r < 0) return -1;
        if (r == 0) {
            if (at && !t0) t0 = now_ns();
            ring_pause(&spins); /* an entry still being copied by its writer, or 8 batches in flight */
        }
    }
    if (at && t0) {
        uint64_t d = now_ns() - t0;
        at->ring_sync_ns += d, at->ring_sync_n++;
    }
    return 0;
}

/* Not under aq_lock: every entry reserved before `target` taken (its seq given) by the FLUSHER, which writes it on its own connection;
 * this thread does not write it. For a fast create (the server may run it ahead of the queue) and a sync-fd export with the server's
 * order deadline on (it must not sit unread behind a held submit on this connection): the old queue's 'due now' hand-off. The
 * request's barrier then covers them (async_seq), as before. 0: taken; -1: no flusher (the caller drains itself). */
static int ring_handoff(uint64_t target, async_timer *at)
{
    uint64_t t0 = 0;
    unsigned spins = 0;
    for (;;) {
        pthread_mutex_lock(&aq_lock);
        int covered = ring_taken >= target, gone = aq_flusher_gone || !aq_flusher_started;
        if (!covered && !gone) {
            __atomic_store_n(&ring_due, 1, __ATOMIC_RELEASE);
            pthread_cond_signal(&aq_cond);
        }
        pthread_mutex_unlock(&aq_lock);
        if (covered) break;
        if (gone) return -1;
        if (at && !t0) t0 = now_ns();
        ring_pause(&spins);
    }
    if (at && t0) {
        uint64_t d = now_ns() - t0;
        at->ring_sync_ns += d, at->ring_sync_n++;
    }
    return 0;
}

/* The ring made and put in service (first async call with the switch on): what the old queue holds goes first. 0: not usable. */
static int ring_start(vkb_conn *conn)
{
    if (ring_active()) return 1;
    if (ring_failed) return 0;
    pthread_mutex_lock(&aq_lock);
    if (!__atomic_load_n(&ring_ready, __ATOMIC_RELAXED) && !ring_failed) {
        if (!ring_buf) ring_buf = malloc(RING_SZ);
        if (!ring_done) ring_done = calloc(RING_SZ / 8, 1);
        if (!ring_buf || !ring_done) {
            ring_failed = 1;
            VKB_WARN("VKBRIDGE_AQ_RING=1: no memory for the ring; the queue as before");
        } else {
            if (aq_len && aq_flush_locked(conn) < 0) conn->dead = 1; /* requests queued before it, in order */
            aq_start_flusher();
            __atomic_store_n(&ring_ready, 1, __ATOMIC_RELEASE);
            pthread_cond_broadcast(&aq_cond); /* a flusher waiting on the old queue moves to the ring */
            vkb_log_info_always("async queue: lock-free ring (VKBRIDGE_AQ_RING=1), %u KB%s", RING_SZ >> 10,
                     desc_merge_on() ? "; VKBRIDGE_DESC_MERGE ignored with it" : "");
        }
    }
    pthread_mutex_unlock(&aq_lock);
    return ring_active();
}

static void ring_put(uint64_t pos, const void *src, size_t len)
{
    uint64_t s = pos & RING_MASK;
    if (s + len <= RING_SZ) {
        memcpy(ring_buf + s, src, len);
    } else {
        size_t a = (size_t)(RING_SZ - s);
        memcpy(ring_buf + s, src, a);
        memcpy(ring_buf, (const uint8_t *)src + a, len - a);
    }
}

/* An async call into the ring, no lock. 1 queued; 0 the connection failed. */
static int ring_append(vkb_call *c, async_timer *at)
{
    vkb_conn *conn = c->conn;
    size_t len = c->e.len, pad = (8 - (len & 7)) & 7;
    uint64_t n = 8 + len + pad;
    uint64_t p = __atomic_fetch_add(&ring_rsv.v, n, __ATOMIC_ACQ_REL);
    if (p + n - __atomic_load_n(&ring_freed.v, __ATOMIC_ACQUIRE) > RING_SZ) {
        /* full: the server (or the flusher's writes) is behind; this thread writes what is done until its own entry fits */
        uint64_t t0 = at ? now_ns() : 0;
        unsigned spins = 0;
        while (p + n - __atomic_load_n(&ring_freed.v, __ATOMIC_ACQUIRE) > RING_SZ) {
            int r = ring_send_one(conn);
            if (r < 0) {
                conn->dead = 1;
                break;
            }
            if (r == 0) ring_pause(&spins);
        }
        if (at) {
            uint64_t d = now_ns() - t0;
            at->ring_full_ns += d, at->ring_full_n++;
            if (d > at->max_ns) at->max_ns = d;
        }
    }
    uint32_t sub[2] = {c->cmd | c->table << 16, (uint32_t)len};
    static const uint8_t zeros[8];
    ring_put(p, sub, 8);
    ring_put(p + 8, c->e.buf, len);
    if (pad) ring_put(p + 8 + len, zeros, pad);
    __atomic_store_n(&ring_done[(p & RING_MASK) >> 3], 1, __ATOMIC_RELEASE);
    last_async_seq = p + n;
    stat_wire_add(0, n);
    release_enc(c);
    c->conn = NULL;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* the done flag before the flusher's sleep flag (ring_flusher: the same, mirrored) */
    if (__atomic_load_n(&ring_sleeping, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&aq_lock);
        pthread_cond_signal(&aq_cond);
        pthread_mutex_unlock(&aq_lock);
    }
    if (__atomic_load_n(&aq_flusher_gone, __ATOMIC_RELAXED) && ring_drain(conn, p + n, at) < 0) conn->dead = 1;
    if (conn->dead) {
        VKB_ERR("lost the bridge server (%s)", strerror(errno));
        return 0;
    }
    return 1;
}

/* The flusher with the ring: what is done goes out ~100 us after it was queued, batched; a full quarter goes at once. */
static void ring_flusher(vkb_conn *conn)
{
    for (;;) {
        pthread_mutex_lock(&aq_lock);
        while (ring_taken == __atomic_load_n(&ring_rsv.v, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&ring_sleeping, 1, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (ring_taken != __atomic_load_n(&ring_rsv.v, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&ring_sleeping, 0, __ATOMIC_RELAXED);
                break;
            }
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 5000000L; /* a safety net only: a writer wakes it */
            if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
            pthread_cond_timedwait(&aq_cond, &aq_lock, &until);
            __atomic_store_n(&ring_sleeping, 0, __ATOMIC_RELAXED);
        }
        uint64_t backlog = __atomic_load_n(&ring_rsv.v, __ATOMIC_ACQUIRE) - ring_taken;
        pthread_mutex_unlock(&aq_lock);
        if (backlog < AQ_FLUSH / 4 && !__atomic_exchange_n(&ring_due, 0, __ATOMIC_ACQ_REL)) {
            struct timespec ts = {0, 100000};
            nanosleep(&ts, NULL);
        }
        uint64_t a, b, q, t0 = now_ns();
        pthread_mutex_lock(&aq_lock);
        int got = ring_take_locked(&a, &b, &q);
        pthread_mutex_unlock(&aq_lock);
        if (!got) {
            sched_yield();
            continue;
        }
        int r = ring_write(conn, a, b, q);
        pthread_mutex_lock(&aq_lock);
        ring_sent_locked(a);
        aq_flusher_note(t0, now_ns(), (size_t)(b - a));
        if (r < 0) {
            conn->dead = 1;
            __atomic_store_n(&aq_flusher_gone, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&aq_lock);
            return;
        }
        pthread_mutex_unlock(&aq_lock);
    }
}

static int exec(vkb_call *c)
{
    vkb_conn *conn = c->conn;
    async_timer *at = (c->flags & VKB_F_NOREPLY) && async_mask >= 0 && conn ? &conn->at : NULL;
    if (trace_on()) {
        /* VkResult-returning calls put it first in the reply; peeked after the round trip. */
        vkb_log(VKB_LOG_ERROR, "trace: %s", vkb_cmd_names[c->cmd]);
    }
    if (!conn || conn->dead || (c->flags & 0x80000000u)) {
        release_enc(c);
        c->conn = NULL;
        return 0;
    }
    if (c->e.oom) {
        VKB_ERR("%s: request could not be encoded", vkb_cmd_names[c->cmd]);
        release_enc(c);
        c->conn = NULL;
        return 0;
    }
    vkb_msg_hdr h = {VKB_MAGIC, (uint32_t)c->e.len, c->cmd, c->table, (uint32_t)c->e.nfds,
                     c->flags & (VKB_F_NOREPLY | VKB_F_PRESENT_WAIT | VKB_F_FAST_CREATE | VKB_F_CREATE_REQS), 0, 0};
    vkb_stats_count(c->cmd, (c->flags & VKB_F_NOREPLY) != 0, c->e.len);
    /* VKBRIDGE_AQ_RING: an async call goes into the ring with no lock; anything else first has every entry reserved before it
     * sent (a poll overtakes, as before), then takes the old path below with the old queue empty */
    int rmode = 0;
    uint64_t rtarget = 0;
    if (ring_on() && !ring_failed && vkb_async_framed() && ring_start(conn)) {
        rmode = 1;
        if ((c->flags & VKB_F_NOREPLY) && !c->e.nfds && c->e.len + 16 <= RING_BIG && !test_drop_peek(c->cmd)) return ring_append(c, at);
        if (!(c->flags & VKB_CALL_POLL)) {
            rtarget = __atomic_load_n(&ring_rsv.v, __ATOMIC_ACQUIRE);
            /* the old queue's two hand-offs to the flusher's connection (below): the fast create and the sync-fd export */
            int handoff = (c->flags & VKB_F_FAST_CREATE) ||
                          ((c->cmd == VKB_CMD_vkGetSemaphoreFdKHR || c->cmd == VKB_CMD_vkGetFenceFdKHR) && syncfd_side());
            if (handoff && ring_handoff(rtarget, at) == 0) {
                /* taken by the flusher: nothing for this thread to write */
            } else if (ring_drain(conn, rtarget, at) < 0) {
                VKB_ERR("%s: lost the bridge server (%s)", vkb_cmd_names[c->cmd], strerror(errno));
                conn->dead = 1;
                release_enc(c);
                c->conn = NULL;
                return 0;
            }
        }
    }
    if (at) aq_lock_timed(at);
    else pthread_mutex_lock(&aq_lock);
    if ((c->flags & VKB_F_NOREPLY) && test_drop(c->cmd)) {
        /* what is queued goes out first, so that the dropped one's number is a gap of its own */
        int r = aq_flush_locked(conn);
        last_async_seq = ++async_seq;
        pthread_mutex_unlock(&aq_lock);
        VKB_WARN("VKBRIDGE_TEST_DROP_ASYNC: %s (request %llu) not sent", vkb_cmd_names[c->cmd], (unsigned long long)last_async_seq);
        release_enc(c);
        c->conn = NULL;
        return r < 0 ? 0 : 1;
    }
    if ((c->flags & VKB_F_NOREPLY) && !c->e.nfds && vkb_async_framed() && !rmode) {
        /* Appended to the open vkbBatch (or opening it) under the lock that orders the seqs. Requests
         * queued as messages of their own before the server's switches came in (the first
         * vkbQueryServer) go out first: appending to them would rewrite the first one's header. */
        if (aq_len && ((const vkb_msg_hdr *)aq_buf)->cmd != VKB_CMD_vkbBatch && aq_flush_locked(conn) < 0) {
            pthread_mutex_unlock(&aq_lock);
            VKB_ERR("lost the bridge server (%s)", strerror(errno));
            conn->dead = 1;
            release_enc(c);
            c->conn = NULL;
            return 0;
        }
        int uds = c->cmd == VKB_CMD_vkUpdateDescriptorSets && desc_merge_on();
        if (uds && aq_len && aq_merge_copies(c, at)) {
            last_async_seq = ((vkb_msg_hdr *)aq_buf)->seq;
            int r = aq_full(conn, at);
            pthread_mutex_unlock(&aq_lock);
            release_enc(c);
            c->conn = NULL;
            if (r < 0) {
                VKB_ERR("lost the bridge server (%s)", strerror(errno));
                conn->dead = 1;
                return 0;
            }
            return 1;
        }
        size_t pad = (8 - (c->e.len & 7)) & 7;
        size_t need = (aq_len ? aq_len : sizeof(h)) + 8 + c->e.len + pad;
        if (need > aq_cap && aq_grow(need) < 0) {
            pthread_mutex_unlock(&aq_lock);
            release_enc(c);
            c->conn = NULL;
            return 0;
        }
        int opened = !aq_len;
        if (opened) {
            vkb_msg_hdr bh = {VKB_MAGIC, 0, VKB_CMD_vkbBatch, 0, 0, VKB_F_NOREPLY, ++async_seq, 0};
            bh.barrier = bh.seq - 1;
            memcpy(aq_buf, &bh, sizeof(bh));
            aq_len = sizeof(bh);
            aq_first_ns = now_ns();
            stat_wire_add(1, sizeof(bh));
        }
        last_async_seq = ((vkb_msg_hdr *)aq_buf)->seq;
        uint32_t sub[2] = {c->cmd | c->table << 16, (uint32_t)c->e.len};
        aq_uds_off = uds ? aq_len : (size_t)-1; /* the next copies-only call may merge into this one */
        memcpy(aq_buf + aq_len, sub, 8);
        memcpy(aq_buf + aq_len + 8, c->e.buf, c->e.len);
        memset(aq_buf + aq_len + 8 + c->e.len, 0, pad);
        aq_len = need;
        aq_uds_end = need;
        stat_wire_add(0, 8 + c->e.len + pad);
        ((vkb_msg_hdr *)aq_buf)->size = (uint32_t)(aq_len - sizeof(h));
        aq_start_flusher();
        if (opened) pthread_cond_signal(&aq_cond); /* the flusher waits only on an empty queue */
        int r = aq_full(conn, at);
        pthread_mutex_unlock(&aq_lock);
        release_enc(c);
        c->conn = NULL;
        if (r < 0) {
            VKB_ERR("lost the bridge server (%s)", strerror(errno));
            conn->dead = 1;
            return 0;
        }
        return 1;
    }
    if ((c->flags & VKB_F_NOREPLY) && !c->e.nfds && !rmode) {
        /* Queued as a message of its own: header and payload appended. */
        h.seq = last_async_seq = ++async_seq;
        h.barrier = h.seq - 1;
        size_t need = aq_len + sizeof(h) + c->e.len;
        if (need > aq_cap && aq_grow(need) < 0) {
            pthread_mutex_unlock(&aq_lock);
            release_enc(c);
            c->conn = NULL;
            return 0;
        }
        if (!aq_len) aq_first_ns = now_ns();
        stat_wire_add(1, sizeof(h) + c->e.len);
        memcpy(aq_buf + aq_len, &h, sizeof(h));
        memcpy(aq_buf + aq_len + sizeof(h), c->e.buf, c->e.len);
        aq_len = need;
        aq_start_flusher();
        pthread_cond_signal(&aq_cond);
        int r = aq_full(conn, at);
        pthread_mutex_unlock(&aq_lock);
        release_enc(c);
        c->conn = NULL;
        if (r < 0) {
            VKB_ERR("lost the bridge server (%s)", strerror(errno));
            conn->dead = 1;
            return 0;
        }
        return 1;
    }
    /* Everything queued goes first, on this connection; a poll leaves it to the flusher and
     * overtakes it (its answer may be one the GPU had a little earlier). Ahead of a sync-fd export
     * with the server's order deadline on (Samsung's driver), on the flusher's instead: there a
     * submit the driver holds does not keep the export unread behind it (a player log), and the server's
     * deadline applies. (A round trip is timed around this, in vkb_call_exec.) */
    int qr = 0;
    aq_taken taken = {0};
    if (c->flags & VKB_CALL_POLL) {
        /* the poll overtakes the queue */
    } else if ((c->flags & VKB_F_FAST_CREATE) && aq_len && aq_flusher_started && !aq_flusher_gone) {
        /* a create the server may run ahead of the queue (vkb_fast_create): the queue still goes out now, as it would have, but
         * on the flusher's connection - this thread does not write it out under the queue's lock first */
        aq_first_ns = 0; /* due now */
        pthread_cond_signal(&aq_cond);
    } else if (aq_len && aq_flusher_started && !aq_flusher_gone &&
               (c->cmd == VKB_CMD_vkGetSemaphoreFdKHR || c->cmd == VKB_CMD_vkGetFenceFdKHR) && syncfd_side()) {
        aq_first_ns = 0; /* due now */
        pthread_cond_signal(&aq_cond);
    } else if (aq_locked_writes()) {
        qr = aq_flush_locked(conn);
    } else {
        aq_take_locked(&taken); /* written below, after the unlock, ahead of this request on this connection */
    }
    stat_wire_add(1, sizeof(h) + c->e.len);
    if (c->flags & VKB_F_NOREPLY) {
        h.seq = last_async_seq = ++async_seq;
        h.barrier = h.seq - 1;
    } else {
        h.barrier = c->flags & VKB_CALL_POLL ? 0 : async_seq;
    }
    pthread_mutex_unlock(&aq_lock);
    if (taken.len) {
        qr = aq_write_taken(conn, &taken);
        pthread_mutex_lock(&aq_lock);
        aq_give_back_locked(&taken);
        pthread_mutex_unlock(&aq_lock);
    }
    if (qr < 0 || conn_send_msg(conn, &h, c->e.buf, c->e.fds, c->e.nfds) < 0) {
        VKB_ERR("%s: lost the bridge server (%s)", vkb_cmd_names[c->cmd], strerror(errno));
        conn->dead = 1;
        release_enc(c);
        c->conn = NULL;
        return 0;
    }
    release_enc(c);
    if (c->flags & VKB_F_NOREPLY) {
        c->conn = NULL;
        return 1;
    }
    int fds[VKB_MAX_FDS], nfds = 0;
    vkb_msg_hdr rh;
    if (conn_recv_msg(conn, &rh, &conn->in, &conn->incap, fds, &nfds) < 0) {
        VKB_ERR("%s: lost the bridge server while waiting for the reply", vkb_cmd_names[c->cmd]);
        conn->dead = 1;
        c->conn = NULL;
        return 0;
    }
    /* (a fast create's barrier proves nothing: the server may have run it ahead of the queue) */
    last_call_barrier = (c->flags & VKB_F_FAST_CREATE) ? 0 : rmode ? ((c->flags & VKB_CALL_POLL) ? 0 : rtarget) : h.barrier;
    for (uint64_t o = __atomic_load_n(&synced_seq, __ATOMIC_RELAXED);
         !(c->flags & VKB_F_FAST_CREATE) && o < h.barrier && !__atomic_compare_exchange_n(&synced_seq, &o, h.barrier, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);) {}
    for (uint64_t o = __atomic_load_n(&synced_pos, __ATOMIC_RELAXED);
         rmode && !(c->flags & (VKB_F_FAST_CREATE | VKB_CALL_POLL)) && o < rtarget &&
         !__atomic_compare_exchange_n(&synced_pos, &o, rtarget, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);) {}
    if (rh.cmd != VKB_ST_OK) {
        static const char *const why[] = {"ok", "malformed request", "the driver lacks this command", "unknown object"};
        VKB_ERR("%s: the server refused the call (%s)", vkb_cmd_names[c->cmd], rh.cmd < 4 ? why[rh.cmd] : "?");
        for (int i = 0; i < nfds; i++) close(fds[i]);
        c->conn = NULL;
        return 0;
    }
    /* The decoder keeps fds in a per-call array. */
    static __thread int call_fds[VKB_MAX_FDS];
    memcpy(call_fds, fds, sizeof(int) * (size_t)nfds);
    vkb_dec_init(&c->d, conn->in, rh.size, &conn->arena, call_fds, nfds);
    return 1;
}

void vkb_call_end(vkb_call *c)
{
    if (!c->conn) return;
    if ((c->flags & VKB_F_CREATE_REQS) && (c->cmd == VKB_CMD_vkCreateImage || c->cmd == VKB_CMD_vkCreateBuffer)) {
        /* the reply's tail after the generated outputs (server_conn.c vkb_srv_fast_create_reply) */
        fast_got.have = 0;
        if (vkb_dec_u8(&c->d)) {
            vkb_dec_bytes(&c->d, &fast_got.req, sizeof(fast_got.req));
            fast_got.prefers = vkb_dec_u32(&c->d);
            fast_got.requires = vkb_dec_u32(&c->d);
            fast_got.have = !c->d.err;
        }
    }
    if (c->d.err) VKB_ERR("%s: malformed reply", vkb_cmd_names[c->cmd]);
    vkb_dec_close_untaken(&c->d);
    vkb_arena_reset(&c->conn->arena);
    c->conn = NULL;
}

/* VkResult commands treated as asynchronous (ASYNC_RESULT in the generator): on unless
 * VKBRIDGE_SYNC is set. */
int vkb_async_results(void)
{
    static int v = -1;
    if (v < 0) v = getenv("VKBRIDGE_SYNC") == NULL;
    return v;
}

/* The mode, from the guest's VKBRIDGE_MODE (DroidDeck passes Setup's "Safe mode" switch;
 * /root/.vkbridge-env can override it): safe (the default) or performance. The server reads its
 * own (server_mode.c); here it only picks the client's defaults by mode. */
int vkb_client_mode(void)
{
    static int v = -1;
    if (v < 0) {
        const char *m = getenv("VKBRIDGE_MODE");
        v = m && (!strcmp(m, "performance") || !strcmp(m, "perf")) ? VKB_CLIENT_MODE_PERFORMANCE : VKB_CLIENT_MODE_SAFE;
        if (m && *m && strcmp(m, "safe") && v == VKB_CLIENT_MODE_SAFE) VKB_WARN("VKBRIDGE_MODE=%s is neither safe nor performance; safe", m);
        VKB_DBG("mode: %s", v == VKB_CLIENT_MODE_PERFORMANCE ? "performance" : "safe");
    }
    return v;
}

/* The client's switches the server sent (vkb_server_pd_info.client_knobs, at the first
 * vkbQueryServer): the game's preset file, <cache dir>/env, the server's environment, the game's
 * built-in preset. The guest's own environment beats them; an older server sends none. */
static uint32_t knobs_word;
static int knobs_known;

void vkb_client_knobs_set(uint32_t w)
{
    if (__atomic_exchange_n(&knobs_known, 1, __ATOMIC_ACQ_REL)) return;
    __atomic_store_n(&knobs_word, w, __ATOMIC_RELEASE);
    uint32_t db = VKB_KNOB_GET(w, VKB_KNOB_DESC_BATCH_SHIFT), qm = VKB_KNOB_GET(w, VKB_KNOB_QUERY_MIRROR_SHIFT);
    if (db || qm)
        VKB_INFO("switches from the server (the game's preset or <cache dir>/env):%s%s%s%s", db ? " descriptor batching " : "",
                 db ? (db == VKB_KNOB_ON ? "on" : "off") : "", qm ? " query mirror " : "", qm ? (qm == VKB_KNOB_ON ? "on" : "off") : "");
}

/* 1 on, 0 off, -1 nothing from the server (yet: *known 0) */
static int knob(int shift, int *known)
{
    *known = __atomic_load_n(&knobs_known, __ATOMIC_ACQUIRE);
    uint32_t k = *known ? VKB_KNOB_GET(__atomic_load_n(&knobs_word, __ATOMIC_ACQUIRE), shift) : 0;
    return k == VKB_KNOB_ON ? 1 : k == VKB_KNOB_OFF ? 0 : -1;
}

int vkb_client_knob(int shift, int *known)
{
    return knob(shift, known);
}

/* VKBRIDGE_FAST_CREATE: image and buffer creates sent with VKB_F_FAST_CREATE (the server runs them ahead of the process's queued
 * work where nothing queued can change them; server_conn.c). Only to a server that said it takes them (its knob ON: the game's
 * preset, <cache dir>/env or its environment, VKBRIDGE_FAST_CREATE=0 there turns it off); the guest's VKBRIDGE_FAST_CREATE=0 also
 * turns it off. Off: the requests and replies are the ones before it. */
int vkb_fast_create(void)
{
    static int v = -1;
    int c = __atomic_load_n(&v, __ATOMIC_RELAXED);
    if (c >= 0) return c;
    int known, k = knob(VKB_KNOB_FAST_CREATE_SHIFT, &known);
    if (!known) return 0; /* nothing from the server yet: as before, asked again next time */
    const char *e = getenv("VKBRIDGE_FAST_CREATE");
    int on = k == 1 && !(e && !strcmp(e, "0"));
    /* 3: BC images too (no BC rule that weighs bytes alive asked for on the server) */
    if (on && knob(VKB_KNOB_FAST_CREATE_BC_SHIFT, &known) == 1) on = 3;
    /* VKBRIDGE_TEST_FAST_CREATE_ALL=1 (host tests): every image and buffer create sent to run ahead, for the server's own check */
    const char *all = getenv("VKBRIDGE_TEST_FAST_CREATE_ALL");
    if (on && all && !strcmp(all, "1")) on = 7;
    __atomic_store_n(&v, on, __ATOMIC_RELAXED);
    VKB_INFO("fast create: %s%s", on ? "on (image and buffer creates may run ahead of queued work; requirements come with the image)"
                                     : k == 1 ? "off (the guest's VKBRIDGE_FAST_CREATE=0)" : k == 0 ? "off (the server's VKBRIDGE_FAST_CREATE=0)"
                                                                                               : "off (the server does not take it)",
             on == 1 ? "; BC images as before (a BC rule weighing bytes alive is on)" : on == 7 ? "; VKBRIDGE_TEST_FAST_CREATE_ALL" : "");
    return on;
}

/* VKB_KNOB_BUF_REQS_SHIFT: the server puts a buffer's requirements in its create's reply (VKBRIDGE_BUF_REQS=0 in the guest: not
 * asked). 0 until the server said so: an older server never does, and then vkCreateBuffer is sent as before. */
int vkb_buf_reqs(void)
{
    static int v = -1;
    int c = __atomic_load_n(&v, __ATOMIC_RELAXED);
    if (c >= 0) return c;
    int known, k = knob(VKB_KNOB_BUF_REQS_SHIFT, &known);
    if (!known) return 0;
    const char *e = getenv("VKBRIDGE_BUF_REQS");
    int on = k == 1 && !(e && !strcmp(e, "0"));
    __atomic_store_n(&v, on, __ATOMIC_RELAXED);
    VKB_INFO("buffer requirements with the create: %s", on ? "on" : k == 1 ? "off (the guest's VKBRIDGE_BUF_REQS=0)" : k == 0 ? "off (the server's VKBRIDGE_BUF_REQS=0)" : "off (the server does not add them)");
    return on;
}

/* vkb_fast_create's on/off without its line (the client's 'perf-switches:' line): *from 0 the guest's VKBRIDGE_FAST_CREATE=0,
 * 1 the server's switch, 2 nothing from the server */
int vkb_fast_create_setting(int *from)
{
    int known, k = knob(VKB_KNOB_FAST_CREATE_SHIFT, &known);
    const char *e = getenv("VKBRIDGE_FAST_CREATE");
    if (k == 1 && e && !strcmp(e, "0")) return *from = 0, 0;
    *from = k >= 0 ? 1 : 2;
    return k == 1;
}

/* *final: 0 while the server's switches are not in yet (the answer may change once) */
static int desc_batch(int *final)
{
    static int v = -1;
    *final = 1;
    if (v >= 0) return v;
    /* On by default in both modes, for the framing only (vkb_desc_packed keeps the packing off
     * unless asked). Risk of Rain 2's black flickering (2026-10-14, Mali-G720, v0.2) and Elden
     * Ring's garbage textures (2026-10-28, Mali-G925 tablet) followed the packing; the framing alone was
     * clean in Elden Ring, DS3, Balatro, Celeste, Resident Evil 2 and Bright Memory: Infinite
     * (2026-10-28, both tablets) and gave Elden Ring +27%, RE2 +6%, Bright Memory +5%.
     * VKBRIDGE_DESC_BATCH=1 turns it on, =0 off; VKBRIDGE_NO_DESC_BATCH=1 still wins. Neither in
     * the guest: the server's switch (a game's preset, <cache dir>/env), else the mode's. Until
     * the server's switches come in (the first vkbQueryServer) the mode's default is used; a later
     * "off" from the server only sends what follows as messages of their own. */
    static const int by_mode[2] = {[VKB_CLIENT_MODE_SAFE] = 1, [VKB_CLIENT_MODE_PERFORMANCE] = 1};
    const char *on = getenv("VKBRIDGE_DESC_BATCH"), *off = getenv("VKBRIDGE_NO_DESC_BATCH");
    int r, known = 1;
    if (on && *on) r = strcmp(on, "0") != 0;
    else if ((r = knob(VKB_KNOB_DESC_BATCH_SHIFT, &known)) < 0) r = by_mode[vkb_client_mode()];
    if (off && *off && strcmp(off, "0")) r = 0, known = 1;
    if (known) v = r;
    *final = known;
    return r;
}

int vkb_desc_batch(void)
{
    int final;
    return desc_batch(&final);
}

static int env_set(const char *name)
{
    const char *e = getenv(name);
    return e && *e && strcmp(e, "0");
}

/* The two halves of descriptor batching. Framing (vkbBatch) is on with it;
 * VKBRIDGE_DESC_BATCH_NOFRAME=1 sends every asynchronous request as a message of its own.
 * Packing (vkbUpdateDescSets) is off unless VKBRIDGE_DESC_PACK=1 in the guest (it needs batching
 * on too); VKBRIDGE_DESC_BATCH_NOPACK=1 still turns it off. */
int vkb_async_framed(void)
{
    static int v = -1;
    if (v >= 0) return v;
    int final, r = desc_batch(&final) && !env_set("VKBRIDGE_DESC_BATCH_NOFRAME");
    if (final) v = r;
    return r;
}

int vkb_desc_packed(void)
{
    static int v = -1;
    if (v >= 0) return v;
    int final, r = desc_batch(&final) && env_set("VKBRIDGE_DESC_PACK") && !env_set("VKBRIDGE_DESC_BATCH_NOPACK");
    if (final) v = r;
    return r;
}

/* VKBRIDGE_QUERY_MIRROR in the guest, else the server's switch; on by default (query.c) */
int vkb_query_mirror_wanted(void)
{
    const char *e = getenv("VKBRIDGE_QUERY_MIRROR");
    if (e && *e) return strcmp(e, "0") != 0;
    int known, k = knob(VKB_KNOB_QUERY_MIRROR_SHIFT, &known);
    return k < 0 ? 1 : k;
}

int vkb_sync_mirror_wanted(void)
{
    const char *e = getenv("VKBRIDGE_SYNC_MIRROR");
    if (e && *e) return strcmp(e, "0") != 0;
    int known, k = knob(VKB_KNOB_SYNC_MIRROR_SHIFT, &known);
    return k < 0 ? 1 : k;
}

/* Asynchronous variant: no reply is awaited (void commands without outputs). */
int vkb_call_exec_async(vkb_call *c)
{
    if (!vkb_async_results()) return vkb_call_exec(c) ? (vkb_call_end(c), 1) : 0;
    c->flags |= VKB_F_NOREPLY;
    return vkb_call_exec(c);
}

/* VKBRIDGE_STATS=<seconds>: per-command counts of round trips and async sends, logged, and a
 * summary of the whole run at exit (with a long period, only that: tests/desc_traffic_check). */
static uint32_t stat_sync[VKB_CMD_COUNT], stat_async[VKB_CMD_COUNT];
static uint64_t stat_bytes, stat_cmd_bytes[VKB_CMD_COUNT];
static uint64_t stat_total_sync[VKB_CMD_COUNT], stat_total_async[VKB_CMD_COUNT], stat_total_bytes;
uint32_t vkb_stat_refused; /* descriptor.c */
static uint64_t stat_last, stat_total_refused, stat_total_full; /* descriptor counts, the whole run */

static void stats_exit(void)
{
    uint64_t s = 0, a = 0;
    for (uint32_t i = 0; i < VKB_CMD_COUNT; i++) {
        s += stat_total_sync[i];
        a += stat_total_async[i];
    }
    vkb_log(VKB_LOG_ERROR, "stats at exit: %llu round trips, %llu async, %llu KB encoded; %llu messages, %llu KB on the wire",
            (unsigned long long)s, (unsigned long long)a, (unsigned long long)(stat_total_bytes >> 10),
            (unsigned long long)stat_msgs_total, (unsigned long long)(stat_wire_total >> 10));
    vkb_bs_stats_log();
    uint64_t refused = stat_total_refused + __atomic_exchange_n(&vkb_stat_refused, 0, __ATOMIC_RELAXED);
    uint64_t full = stat_total_full + __atomic_exchange_n(&vkb_stat_pool_full, 0, __ATOMIC_RELAXED);
    if (refused || full)
        vkb_log(VKB_LOG_ERROR, "  descriptor set allocations refused: %llu; descriptor pools handed back full: %llu", (unsigned long long)refused,
                (unsigned long long)full);
    const char *smin = getenv("VKBRIDGE_STATS_MIN"); /* tests: list the commands with fewer calls too (default 100) */
    uint64_t min_calls = smin && atoi(smin) > 0 ? (uint64_t)atoi(smin) : 100;
    for (uint32_t i = 0; i < VKB_CMD_COUNT; i++)
        if (stat_total_sync[i] + stat_total_async[i] >= min_calls)
            vkb_log(VKB_LOG_ERROR, "  %-40s %8llu sync %8llu async", vkb_cmd_names[i], (unsigned long long)stat_total_sync[i],
                    (unsigned long long)stat_total_async[i]);
}

void vkb_stats_count(uint32_t cmd, int async, size_t bytes)
{
    if (stat_period < 0) {
        const char *v = getenv("VKBRIDGE_STATS");
        int p = v ? atoi(v) : 0;
        if (p > 0) atexit(stats_exit);
        stat_period = p > 0 ? p : 0;
    }
    int period = stat_period;
    if (!period) return;
    __atomic_add_fetch(async ? &stat_async[cmd] : &stat_sync[cmd], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(async ? &stat_total_async[cmd] : &stat_total_sync[cmd], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_total_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_cmd_bytes[cmd], bytes, __ATOMIC_RELAXED);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec;
    uint64_t last = __atomic_load_n(&stat_last, __ATOMIC_RELAXED);
    if (!last) {
        __atomic_store_n(&stat_last, now, __ATOMIC_RELAXED);
        return;
    }
    if (now - last < (uint64_t)period || !__atomic_compare_exchange_n(&stat_last, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    uint32_t tot_s = 0, tot_a = 0;
    for (uint32_t i = 0; i < VKB_CMD_COUNT; i++) {
        tot_s += stat_sync[i];
        tot_a += stat_async[i];
    }
    vkb_log(VKB_LOG_ERROR, "stats over %us: %u round trips, %u async, %llu KB encoded; %llu messages, %llu KB on the wire", period,
            tot_s, tot_a, (unsigned long long)(stat_bytes >> 10),
            (unsigned long long)__atomic_exchange_n(&stat_msgs, 0, __ATOMIC_RELAXED),
            (unsigned long long)(__atomic_exchange_n(&stat_wire, 0, __ATOMIC_RELAXED) >> 10));
    for (int k = 0; k < 8; k++) {
        uint32_t best = 0, bi = 0;
        for (uint32_t i = 0; i < VKB_CMD_COUNT; i++)
            if (stat_sync[i] + stat_async[i] > best) {
                best = stat_sync[i] + stat_async[i];
                bi = i;
            }
        if (!best) break;
        vkb_log(VKB_LOG_ERROR, "  %-40s %6u sync %6u async %7llu KB", vkb_cmd_names[bi], stat_sync[bi], stat_async[bi],
                (unsigned long long)(stat_cmd_bytes[bi] >> 10));
        stat_sync[bi] = stat_async[bi] = 0;
    }
    /* Round trips are what cost: the rest of them too, from one a second. */
    for (uint32_t i = 0; i < VKB_CMD_COUNT; i++)
        if (stat_sync[i] >= (uint32_t)period)
            vkb_log(VKB_LOG_ERROR, "  %-40s %6u sync %6u async", vkb_cmd_names[i], stat_sync[i], stat_async[i]);
    uint32_t refused = __atomic_exchange_n(&vkb_stat_refused, 0, __ATOMIC_RELAXED);
    if (refused) vkb_log(VKB_LOG_ERROR, "  descriptor set allocations refused: %u", refused);
    uint32_t full = __atomic_exchange_n(&vkb_stat_pool_full, 0, __ATOMIC_RELAXED);
    if (full) vkb_log(VKB_LOG_ERROR, "  descriptor pools handed back full: %u", full);
    stat_total_refused += refused, stat_total_full += full;
    memset(stat_sync, 0, sizeof(stat_sync));
    memset(stat_async, 0, sizeof(stat_async));
    memset(stat_cmd_bytes, 0, sizeof(stat_cmd_bytes));
    stat_bytes = 0;
}

uint32_t vkb_table_of(const void *h)
{
    return h ? ((const vkb_object *)h)->table : 0;
}

uint64_t vkb_remote(const void *h)
{
    return h ? ((const vkb_object *)h)->remote : 0;
}

int vkb_memfd(const char *name, size_t size)
{
    int fd = (int)syscall(SYS_memfd_create, name, 1u /* MFD_CLOEXEC */);
    if (fd < 0) {
        /* No memfd (old kernel or a filter): an unlinked file in the runtime dir. */
        char path[256];
        const char *rd = getenv("XDG_RUNTIME_DIR");
        snprintf(path, sizeof(path), "%s/vkbridge-XXXXXX", rd && *rd ? rd : VKB_FALLBACK_DIR());
        fd = mkostemp(path, O_CLOEXEC);
        if (fd < 0) return -1;
        unlink(path);
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------------------ hash map */

void vkb_map_init(vkb_map *m)
{
    memset(m, 0, sizeof(*m));
    pthread_mutex_init(&m->lock, NULL);
}

void vkb_map_destroy(vkb_map *m)
{
    free(m->keys);
    free(m->vals);
    pthread_mutex_destroy(&m->lock);
    memset(m, 0, sizeof(*m));
}

static uint32_t hash64(uint64_t k)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (uint32_t)k;
}

/* Keys are never 0 (VK_NULL_HANDLE); 0 marks an empty slot, ~0 a deleted one. */
#define TOMB (~(uint64_t)0)

static void map_rehash(vkb_map *m, uint32_t ncap)
{
    uint64_t *ok = m->keys;
    void **ov = m->vals;
    uint32_t oc = m->cap;
    m->keys = calloc(ncap, sizeof(uint64_t));
    m->vals = calloc(ncap, sizeof(void *));
    m->cap = ncap;
    m->count = 0;
    for (uint32_t i = 0; i < oc; i++) {
        if (ok[i] && ok[i] != TOMB) {
            uint32_t j = hash64(ok[i]) & (ncap - 1);
            while (m->keys[j]) j = (j + 1) & (ncap - 1);
            m->keys[j] = ok[i];
            m->vals[j] = ov[i];
            m->count++;
        }
    }
    free(ok);
    free(ov);
}

void vkb_map_put(vkb_map *m, uint64_t k, void *v)
{
    if (!k) return;
    pthread_mutex_lock(&m->lock);
    if (!m->cap || (m->count + 1) * 2 > m->cap) map_rehash(m, m->cap ? m->cap * 2 : 64);
    uint32_t j = hash64(k) & (m->cap - 1);
    int64_t tomb = -1;
    while (m->keys[j]) {
        if (m->keys[j] == k) {
            m->vals[j] = v;
            pthread_mutex_unlock(&m->lock);
            return;
        }
        if (m->keys[j] == TOMB && tomb < 0) tomb = j;
        j = (j + 1) & (m->cap - 1);
    }
    if (tomb >= 0) j = (uint32_t)tomb;
    m->keys[j] = k;
    m->vals[j] = v;
    m->count++;
    pthread_mutex_unlock(&m->lock);
}

static int64_t map_find(vkb_map *m, uint64_t k)
{
    if (!m->cap || !k) return -1;
    uint32_t j = hash64(k) & (m->cap - 1);
    for (uint32_t n = 0; n < m->cap && m->keys[j]; n++) {
        if (m->keys[j] == k) return j;
        j = (j + 1) & (m->cap - 1);
    }
    return -1;
}

void *vkb_map_get(vkb_map *m, uint64_t k)
{
    pthread_mutex_lock(&m->lock);
    int64_t j = map_find(m, k);
    void *v = j >= 0 ? m->vals[j] : NULL;
    pthread_mutex_unlock(&m->lock);
    return v;
}

void *vkb_map_remove(vkb_map *m, uint64_t k)
{
    pthread_mutex_lock(&m->lock);
    int64_t j = map_find(m, k);
    void *v = NULL;
    if (j >= 0) {
        v = m->vals[j];
        m->keys[j] = TOMB;
        m->vals[j] = NULL;
        /* count keeps tombstones, so the table rehashes before it fills with them */
    }
    pthread_mutex_unlock(&m->lock);
    return v;
}
