/*
 * droiddeck-sehfilter: session.log's Wine +seh filter (LOGFLOOD, a player log, Forza Horizon 6).
 *
 * Under FEX a game can route its own code through an exception handler: a player log had 18,056 c000001d (illegal instruction)
 * exceptions in 0.6 s on one thread, each one handed to the game's vectored handler, which returned CONTINUE_EXECUTION. With
 * +seh Wine writes ~10 lines (~1.75 KB) per exception, so session.log hit its 256 MB cap ~15 s into the launch and everything
 * after it, the real fault included, was never written.
 *
 * Stream mode (stdin -> stdout, droiddeck-session's writer puts it in front of dd):
 *   - every line that is not trace:seh / warn:seh passes byte for byte, in order;
 *   - seh lines are grouped per thread (the pid:tid of Wine's prefix) into one block per exception, from
 *     'dispatch_exception backtrace' / 'dispatch_exception code=' to its vectored handler's 'returned ffffffff' (continued);
 *   - a CONTINUED block of a collapsible code (c000001d) is written in full for the first KEEP_PER_ADDR (3) times its
 *     code+address is seen, then only counted: one '== seh:' line per second per thread and code says how many;
 *   - written in full, always: every block not continued by a vectored handler (another result, unwinding, err:seh, unhandled,
 *     a second chance), every code that is not collapsible, the first FIRST_VERBATIM exceptions of the session, a new
 *     code+address, a block still open when its thread prints a non-seh line, after BLOCK_AGE_MS with nothing closing it, at
 *     BLOCK_MAX bytes, at EOF or SIGTERM. So the first real fault is never hidden.
 *   - Wine's per-exception context noise (RtlInitializeExtendedContext2 / RtlLocateExtendedFeature2) outside a block is
 *     dropped after the first FIRST_VERBATIM exceptions (38 % of a player log's text).
 *   - unwinds (T52 pass, Portal: 22,516 longjmp unwinds = 93 % of a +seh log): a trace that Wine writes for RtlUnwindEx (the
 *     'RtlUnwindEx code=... target_ip=...' line, its register/handler lines, the +unwind lines of the same thread, up to
 *     'RtlRestoreContext returning to') outside an exception block, code 80000026 (STATUS_LONGJUMP), is written in full the first
 *     KEEP_PER_ADDR times its code+target_ip is seen, then only counted ('== seh: <tid> unwind 80000026 xN more ...', one per second
 *     per thread). Any other unwind code (6ba, ...) and every unwind inside an exception block stays in full.
 *   - caught exceptions (T54 pass, Balatro: LuaJIT raises its errors as e24c4a02, ~7/s, 1896 kept whole in 4.5 min): a block no
 *     vectored handler continued but a frame handler caught (its RtlUnwindEx ... 'RtlRestoreContext returning to' the landing
 *     site, inside the block) is written in full the first KEEP_PER_ADDR times its code+address+landing site is seen (and within
 *     the first FIRST_VERBATIM exceptions), then only counted ('== seh: <tid> <code> xN more ... caught by a frame handler').
 *     A block that no frame handler unwound (err:seh, unhandled, a second chance, cut off) is never collapsed.
 * --digest PATH: a small table (counts by code, code+address with the nearest loaded module below it, threads, results, the
 *   first blocks of each code in full, every block not continued in full), rewritten at most once a second (temp + rename).
 * File mode (--range START END FILE, --no-output): the same digest over a part of a file (exit-diag's Proton log, as
 *   steam-compatibility's cap reads it on); --append adds it to PATH (up to DIGEST_APPEND_MAX) instead of replacing it, and
 *   --brief makes that part's text its counts, every exception not continued and the first one of each code, in full.
 *
 * --state PATH (file mode, ledger 341): the repeat counts (how many of each code+address, unwind target and caught landing site were
 *   kept in full, how many exceptions were seen) are read from PATH before and written back after, so a file read part by part
 *   (exit-diag's Proton log, which Proton writes itself and steam-compatibility filters in place every 2 MB) collapses like one
 *   stream: the first ones of each stay whole once, not once per part.
 *
 * Never blocks the session on its own: the reader only waits for input; output is flushed whenever input pauses.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define READ_SIZE (64 * 1024)
#define LINE_MAX_LEN (64 * 1024)
#define OUT_SIZE (64 * 1024)      /* also what a kill -9 of the whole tree can lose mid-flood (input that never pauses) */
#define MAX_THREADS 1024
#define KEY_SLOTS 65536            /* power of two; a full table writes every new block in full (never hides) */
#define KEEP_PER_ADDR 3
#define FIRST_VERBATIM 200
#define BLOCK_AGE_MS 200
#define BLOCK_MAX (16 * 1024)
#define COUNT_EVERY_MS 1000
#define WINDOW_ADDRS 64
#define MAX_CODES 32
#define DIGEST_BLOCKS_PER_CODE 3
#define DIGEST_BLOCK_MAX 4096
#define DIGEST_NOT_CONTINUED 32
#define DIGEST_TOP 64
#define DIGEST_MAX (256 * 1024)
#define DIGEST_APPEND_MAX (1024 * 1024)
#define MAX_MODULES 512

static const uint32_t COLLAPSIBLE[] = { 0xc000001du };
static const uint32_t UNWIND_COLLAPSIBLE[] = { 0x80000026u };   /* STATUS_LONGJUMP */
#define UKEY_SLOTS 4096

static int collapsible(uint32_t code)
{
    for (size_t i = 0; i < sizeof(COLLAPSIBLE) / sizeof(COLLAPSIBLE[0]); i++)
        if (COLLAPSIBLE[i] == code) return 1;
    return 0;
}

static int unwind_collapsible(uint32_t code)
{
    for (size_t i = 0; i < sizeof(UNWIND_COLLAPSIBLE) / sizeof(UNWIND_COLLAPSIBLE[0]); i++)
        if (UNWIND_COLLAPSIBLE[i] == code) return 1;
    return 0;
}

/* ---------- output ---------- */
static int out_fd = 1, no_output;
static char out_buf[OUT_SIZE];
static size_t out_len;
static int out_broken;

static void out_flush(void)
{
    size_t off = 0;
    while (off < out_len && !out_broken) {
        ssize_t n = write(out_fd, out_buf + off, out_len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            out_broken = 1;  /* the writer behind us is gone: nothing left to do but drain */
            break;
        }
        off += (size_t)n;
    }
    out_len = 0;
}

static void out_put(const char *p, size_t n)
{
    if (no_output || out_broken) return;
    if (n > OUT_SIZE) { out_flush(); while (n > 0 && !out_broken) { ssize_t w = write(out_fd, p, n); if (w < 0) { if (errno == EINTR) continue; out_broken = 1; break; } p += w; n -= (size_t)w; } return; }
    if (out_len + n > OUT_SIZE) out_flush();
    memcpy(out_buf + out_len, p, n);
    out_len += n;
}

static void out_printf(const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) out_put(tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* ---------- growable byte buffer ---------- */
struct buf { char *p; size_t len, cap; };

static void buf_add(struct buf *b, const char *p, size_t n)
{
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 1024;
        while (cap < b->len + n) cap *= 2;
        char *q = realloc(b->p, cap);
        if (!q) return;
        b->p = q;
        b->cap = cap;
    }
    memcpy(b->p + b->len, p, n);
    b->len += n;
}

/* ---------- parsed Wine debug line ---------- */
struct wine_line {
    const char *tid; size_t tid_len;    /* "0158:01b4" (pid:tid as printed), may be empty */
    const char *ts; size_t ts_len;      /* "113375.739", may be empty */
    int cls;                            /* 0 none, 1 trace, 2 warn, 3 err, 4 fixme */
    int seh;                            /* channel is seh */
    int unwind;                         /* channel is unwind */
    const char *func; size_t func_len;  /* after "seh:" up to the space */
    const char *msg; size_t msg_len;    /* after the function and its space */
};

static int is_hex(const char *p, size_t n)
{
    if (n == 0 || n > 16) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return 1;
}

static int is_time(const char *p, size_t n)
{
    int dot = 0;
    if (n == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '.') { if (dot++) return 0; }
        else if (p[i] < '0' || p[i] > '9') return 0;
    }
    return dot == 1;
}

/* "[time:][pid:]tid:class:channel:func msg" (Wine's +timestamp,+pid,+tid prefixes, each optional). */
static int parse_wine(const char *line, size_t len, struct wine_line *w)
{
    memset(w, 0, sizeof *w);
    const char *p = line, *end = line + len;
    const char *tid_start = NULL, *tid_end = NULL;
    for (int field = 0; field < 4 && p < end; field++) {
        const char *c = memchr(p, ':', (size_t)(end - p) < 32 ? (size_t)(end - p) : 32);
        if (!c) return 0;
        size_t n = (size_t)(c - p);
        int cls = 0;
        if (n == 5 && !memcmp(p, "trace", 5)) cls = 1;
        else if (n == 4 && !memcmp(p, "warn", 4)) cls = 2;
        else if (n == 3 && !memcmp(p, "err", 3)) cls = 3;
        else if (n == 5 && !memcmp(p, "fixme", 5)) cls = 4;
        if (cls) {
            w->cls = cls;
            p = c + 1;
            const char *c2 = memchr(p, ':', (size_t)(end - p) < 32 ? (size_t)(end - p) : 32);
            if (!c2) return 0;
            w->seh = (c2 - p == 3 && !memcmp(p, "seh", 3));
            w->unwind = (c2 - p == 6 && !memcmp(p, "unwind", 6));
            p = c2 + 1;
            const char *sp = memchr(p, ' ', (size_t)(end - p));
            w->func = p;
            w->func_len = sp ? (size_t)(sp - p) : (size_t)(end - p);
            w->msg = sp ? sp + 1 : end;
            w->msg_len = (size_t)(end - w->msg);
            if (tid_start) { w->tid = tid_start; w->tid_len = (size_t)(tid_end - tid_start); }
            return 1;
        }
        if (field == 0 && is_time(p, n)) { w->ts = p; w->ts_len = n; }
        else if (is_hex(p, n)) { if (!tid_start) tid_start = p; tid_end = c; }
        else return 0;
        p = c + 1;
    }
    return 0;
}

static int starts(const char *p, size_t n, const char *s)
{
    size_t k = strlen(s);
    return n >= k && !memcmp(p, s, k);
}

static const char *find(const char *p, size_t n, const char *s)
{
    return memmem(p, n, s, strlen(s));
}

static uint64_t hex_at(const char *p, const char *end)
{
    uint64_t v = 0;
    while (p < end) {
        char c = *p++;
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = v << 4 | (uint64_t)d;
    }
    return v;
}

/* ---------- modules (from +loaddll), for the digest only ---------- */
struct module { uint64_t base; char name[64]; };
static struct module modules[MAX_MODULES];
static int n_modules;

/* 'trace:loaddll:build_module Loaded L"C:\\windows\\system32\\ntdll.dll" at 000000006FFFDA0000: builtin' */
static void note_module(const char *msg, size_t n)
{
    const char *q = find(msg, n, "Loaded L\"");
    if (!q || n_modules >= MAX_MODULES) return;
    const char *s = q + 9, *end = msg + n;
    const char *close = memchr(s, '"', (size_t)(end - s));
    if (!close) return;
    const char *at = find(close, (size_t)(end - close), "\" at ");
    if (!at) return;
    const char *base = s;
    for (const char *c = s; c < close; c++) if (*c == '\\' || *c == '/') base = c + 1;
    struct module *m = &modules[n_modules++];
    size_t len = (size_t)(close - base) < sizeof m->name - 1 ? (size_t)(close - base) : sizeof m->name - 1;
    memcpy(m->name, base, len);
    m->name[len] = 0;
    m->base = hex_at(at + 5, end);
}

static const struct module *module_of(uint64_t addr)
{
    const struct module *best = NULL;
    for (int i = 0; i < n_modules; i++)
        if (modules[i].base <= addr && (!best || modules[i].base > best->base)) best = &modules[i];
    if (best && addr - best->base > (512u << 20)) return NULL;
    return best;
}

/* ---------- per code+address keys ---------- */
struct key {
    uint32_t code, used;
    uint64_t addr, handler;
    uint64_t count, continued, kept;
    uint32_t threads_seen;        /* distinct threads (the first 8 by id; past 8 approximate) */
    uint32_t tids[8];
    char first_ts[24], last_ts[24];
};
static struct key *keys;
static uint64_t keys_used;

static struct key *key_get(uint32_t code, uint64_t addr, int *fresh)
{
    *fresh = 0;
    if (!keys) return NULL;
    uint64_t h = (addr * 0x9E3779B97F4A7C15ull) ^ code;
    for (uint32_t i = 0; i < KEY_SLOTS; i++) {
        struct key *k = &keys[(h + i) & (KEY_SLOTS - 1)];
        if (!k->used) {
            if (keys_used >= KEY_SLOTS * 3 / 4) return NULL;  /* full: caller writes the block in full */
            k->used = 1; k->code = code; k->addr = addr; keys_used++; *fresh = 1;
            return k;
        }
        if (k->code == code && k->addr == addr) return k;
    }
    return NULL;
}

static void copy_ts(char *dst, size_t cap, const char *ts, size_t n)
{
    if (!ts) { dst[0] = 0; return; }
    if (n >= cap) n = cap - 1;
    memcpy(dst, ts, n);
    dst[n] = 0;
}

/* ---------- per code totals and digest blocks ---------- */
struct code_total {
    uint32_t code;
    uint64_t count, continued, addrs;
    struct buf blocks[DIGEST_BLOCKS_PER_CODE];
    int n_blocks;
};
static struct code_total codes[MAX_CODES];
static int n_codes;
static uint64_t other_codes;  /* exceptions of codes past MAX_CODES */
static struct buf not_continued[DIGEST_NOT_CONTINUED];
static int n_not_continued;
static uint64_t not_continued_total, exceptions_total, collapsed_total, noise_dropped;
static uint64_t prior_exceptions;   /* exceptions of the earlier parts of the same file (--state) */
static int digest_dirty;

static struct code_total *code_get(uint32_t code)
{
    for (int i = 0; i < n_codes; i++) if (codes[i].code == code) return &codes[i];
    if (n_codes >= MAX_CODES) return NULL;
    codes[n_codes].code = code;
    return &codes[n_codes++];
}

static void keep_block(struct buf *dst, const char *p, size_t n)
{
    if (n > DIGEST_BLOCK_MAX) {
        buf_add(dst, p, DIGEST_BLOCK_MAX);
        static const char cut[] = "\n[block cut at 4 KB]\n";
        buf_add(dst, cut, sizeof cut - 1);
    } else buf_add(dst, p, n);
}

/* ---------- threads ---------- */
struct window { int kind; uint32_t code; uint64_t start_ms, count; uint64_t handler; uint64_t addrs[WINDOW_ADDRS]; uint32_t addr_counts[WINDOW_ADDRS]; int n_addrs; int more_addrs; char last_ts[24]; };
struct thread {
    char tid[24]; int used;
    int in_block;
    struct buf block;
    uint32_t code; int have_code;
    uint64_t addr, handler;
    int resolved_other;          /* a vectored handler returned something else: not continued */
    int caught;                  /* a frame handler unwound it: 'RtlRestoreContext returning to' inside the block */
    uint64_t target;             /* that unwind's target_ip (the landing site) */
    uint64_t opened_ms;
    char ts[24];
    struct window win[2];
    int u_open;                  /* an unwind trace is being held (RtlUnwindEx ... RtlRestoreContext) */
    struct buf ublock;
    uint32_t u_code; uint64_t u_addr, u_opened_ms;
    char u_ts[24];
};
static struct thread threads[MAX_THREADS];
enum { WIN_CONTINUED, WIN_UNWIND, WIN_CAUGHT };

/* caught exceptions' repeat keys: code + address + landing site (one table, like the unwinds') */
struct ukey { uint32_t code, used; uint64_t addr, count, kept; };
static struct ukey ckeys[UKEY_SLOTS];
static uint64_t ckeys_used, caught_total;
static struct ukey *ukey_find(struct ukey *table, uint64_t *used, uint32_t code, uint64_t addr);

/* The thread's slot; [create] 0: only one that has printed seh lines (other threads never take a slot). */
static struct thread *thread_slot(const char *tid, size_t n, int create)
{
    if (n >= sizeof threads[0].tid) n = sizeof threads[0].tid - 1;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)tid[i]) * 16777619u;
    for (uint32_t i = 0; i < MAX_THREADS; i++) {
        struct thread *t = &threads[(h + i) % MAX_THREADS];
        if (!t->used) {
            if (!create) return NULL;
            t->used = 1; memcpy(t->tid, tid, n); t->tid[n] = 0;
            return t;
        }
        if (strlen(t->tid) == n && !memcmp(t->tid, tid, n)) return t;
    }
    return NULL;   /* 1024 threads with seh lines: the rest pass as they come */
}
#define thread_get(tid, n) thread_slot(tid, n, 1)

static void window_emit(struct thread *t, struct window *w)
{
    if (!w->count) return;
    uint64_t top = 0; uint32_t topn = 0;
    for (int i = 0; i < w->n_addrs; i++) if (w->addr_counts[i] > topn) { topn = w->addr_counts[i]; top = w->addrs[i]; }
    if (w->kind == WIN_CAUGHT) {
        out_printf("== seh: %s %08x x%llu more, up to %s, each caught by a frame handler and unwound (%d%s address%s, most at %010llX x%u, "
                   "landing at %010llX); the first %d of each are above in full\n",
                   t->tid, w->code, (unsigned long long)w->count, w->last_ts[0] ? w->last_ts : "now", w->n_addrs, w->more_addrs ? "+" : "",
                   w->n_addrs == 1 && !w->more_addrs ? "" : "es", (unsigned long long)top, topn, (unsigned long long)w->handler, KEEP_PER_ADDR);
        w->count = 0; w->n_addrs = 0; w->more_addrs = 0; w->start_ms = 0;
        return;
    }
    if (w->kind == WIN_UNWIND) {
        out_printf("== seh: %s unwind %08x x%llu more, up to %s, to %d%s target%s (most at %010llX x%u); the first %d of each target are above in full\n",
                   t->tid, w->code, (unsigned long long)w->count, w->last_ts[0] ? w->last_ts : "now", w->n_addrs,
                   w->more_addrs ? "+" : "", w->n_addrs == 1 && !w->more_addrs ? "" : "s", (unsigned long long)top, topn, KEEP_PER_ADDR);
        w->count = 0; w->n_addrs = 0; w->more_addrs = 0; w->start_ms = 0;
        return;
    }
    out_printf("== seh: %s %08x x%llu more, up to %s, continued by the vectored handler at %010llX (%d%s address%s, most at %010llX x%u); "
               "the first %d of each address are above in full\n",
               t->tid, w->code, (unsigned long long)w->count, w->last_ts[0] ? w->last_ts : "now",
               (unsigned long long)w->handler, w->n_addrs, w->more_addrs ? "+" : "", w->n_addrs == 1 && !w->more_addrs ? "" : "es",
               (unsigned long long)top, topn, KEEP_PER_ADDR);
    w->count = 0; w->n_addrs = 0; w->more_addrs = 0; w->start_ms = 0;
}

static void window_add(struct thread *t, uint32_t code, uint64_t addr, uint64_t handler, uint64_t now, int kind)
{
    struct window *w = NULL;
    for (int i = 0; i < 2; i++) if (t->win[i].count && t->win[i].code == code && t->win[i].kind == kind) w = &t->win[i];
    if (!w) for (int i = 0; i < 2; i++) if (!t->win[i].count) { w = &t->win[i]; break; }
    if (!w) { window_emit(t, &t->win[0]); w = &t->win[0]; }
    if (!w->count) { w->code = code; w->kind = kind; w->start_ms = now; w->handler = handler; }
    w->count++;
    memcpy(w->last_ts, t->ts, sizeof w->last_ts);
    int i;
    for (i = 0; i < w->n_addrs; i++) if (w->addrs[i] == addr) { w->addr_counts[i]++; break; }
    if (i == w->n_addrs) {
        if (w->n_addrs < WINDOW_ADDRS) { w->addrs[w->n_addrs] = addr; w->addr_counts[w->n_addrs++] = 1; }
        else w->more_addrs = 1;
    }
    if (now - w->start_ms >= COUNT_EVERY_MS) window_emit(t, w);
}

static void windows_emit(struct thread *t, uint64_t now, int all)
{
    for (int i = 0; i < 2; i++)
        if (t->win[i].count && (all || now - t->win[i].start_ms >= COUNT_EVERY_MS)) window_emit(t, &t->win[i]);
}

/* A block is done: [continued] = its vectored handler returned ffffffff. */
static void block_close(struct thread *t, int continued, uint64_t now)
{
    if (!t->in_block) return;
    t->in_block = 0;
    if (!t->have_code) { out_put(t->block.p, t->block.len); t->block.len = 0; return; }  /* a backtrace line alone: as it came */
    exceptions_total++;
    digest_dirty = 1;
    int fresh = 0;
    struct key *k = key_get(t->code, t->addr, &fresh);
    struct code_total *c = code_get(t->code);
    if (!c) other_codes++;
    if (k) {
        k->count++;
        if (continued) k->continued++;
        k->handler = t->handler ? t->handler : k->handler;
        if (fresh) copy_ts(k->first_ts, sizeof k->first_ts, t->ts, strlen(t->ts));
        copy_ts(k->last_ts, sizeof k->last_ts, t->ts, strlen(t->ts));
        const char *part = strrchr(t->tid, ':') ? strrchr(t->tid, ':') + 1 : t->tid;  /* the thread part of pid:tid */
        uint32_t tid = (uint32_t)hex_at(part, part + strlen(part));
        int seen = 0;
        for (uint32_t i = 0; i < k->threads_seen && i < 8; i++) if (k->tids[i] == tid) seen = 1;
        if (!seen && k->threads_seen < 8) k->tids[k->threads_seen] = tid;
        if (!seen) k->threads_seen++;   /* past 8: counted as new each time it is not among the first 8 (shown as 8+) */
    }
    if (c) {
        c->count++;
        if (continued) c->continued++;
        if (fresh) c->addrs++;
        if (c->n_blocks < DIGEST_BLOCKS_PER_CODE) keep_block(&c->blocks[c->n_blocks++], t->block.p, t->block.len);
    }
    int caught = !continued && t->caught;
    int full;
    struct ukey *ck = NULL;
    if (caught) {
        caught_total++;
        /* the landing site is part of the key: the same RaiseException address caught at another place is news */
        ck = ukey_find(ckeys, &ckeys_used, t->code, t->addr ^ (t->target * 0xC2B2AE3D27D4EB4Full));
        if (ck) ck->count++;
        full = prior_exceptions + exceptions_total <= FIRST_VERBATIM || !ck || ck->kept < KEEP_PER_ADDR;
    } else {
        full = !continued || !collapsible(t->code) || prior_exceptions + exceptions_total <= FIRST_VERBATIM || !k || k->kept < KEEP_PER_ADDR;
    }
    if (!continued) {
        not_continued_total++;
        /* the digest's list in full: those no frame handler caught (a caught one's first blocks are under its code) */
        if (!caught && n_not_continued < DIGEST_NOT_CONTINUED) keep_block(&not_continued[n_not_continued++], t->block.p, t->block.len);
    }
    if (full) {
        if (caught) { if (ck) ck->kept++; }
        else if (k) k->kept++;
        out_put(t->block.p, t->block.len);
    } else {
        collapsed_total++;
        window_add(t, t->code, t->addr, caught ? t->target : t->handler, now, caught ? WIN_CAUGHT : WIN_CONTINUED);
    }
    t->block.len = 0;
}

/* ---------- unwind traces ---------- */
static struct ukey ukeys[UKEY_SLOTS];
static uint64_t ukeys_used, unwinds_total, unwinds_collapsed;
static int open_unwinds;

static struct ukey *ukey_find(struct ukey *table, uint64_t *used, uint32_t code, uint64_t addr)
{
    uint64_t h = (addr * 0x9E3779B97F4A7C15ull) ^ code;
    for (uint32_t i = 0; i < UKEY_SLOTS; i++) {
        struct ukey *k = &table[(h + i) & (UKEY_SLOTS - 1)];
        if (!k->used) {
            if (*used >= UKEY_SLOTS * 3 / 4) return NULL;   /* full: the trace goes out in full (never hides) */
            k->used = 1; k->code = code; k->addr = addr; (*used)++;
            return k;
        }
        if (k->code == code && k->addr == addr) return k;
    }
    return NULL;
}

static struct ukey *ukey_get(uint32_t code, uint64_t addr) { return ukey_find(ukeys, &ukeys_used, code, addr); }

static void unwind_close(struct thread *t, uint64_t now)
{
    if (!t->u_open) return;
    t->u_open = 0;
    if (open_unwinds > 0) open_unwinds--;
    unwinds_total++;
    struct ukey *k = ukey_get(t->u_code, t->u_addr);
    if (k) k->count++;
    int full = !unwind_collapsible(t->u_code) || !k || k->kept < KEEP_PER_ADDR;
    if (full) {
        if (k) k->kept++;
        out_put(t->ublock.p, t->ublock.len);
    } else {
        unwinds_collapsed++;
        digest_dirty = 1;
        memcpy(t->ts, t->u_ts, sizeof t->ts);
        window_add(t, t->u_code, t->u_addr, 0, now, WIN_UNWIND);
    }
    t->ublock.len = 0;
}

static void close_unwinds(uint64_t now)
{
    if (!open_unwinds) return;
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].used && threads[i].u_open) unwind_close(&threads[i], now);
}

static void block_open(struct thread *t, uint64_t now)
{
    if (t->in_block) block_close(t, 0, now);
    /* a count line due on this thread goes out before its next full block */
    windows_emit(t, now, 0);
    t->in_block = 1; t->have_code = 0; t->addr = 0; t->handler = 0; t->resolved_other = 0; t->caught = 0; t->target = 0; t->opened_ms = now;
    t->block.len = 0;
}

/* ---------- digest ---------- */
static const char *digest_path;
static int digest_append;
static uint64_t digest_written_ms;
static const char *digest_label = "session.log";
static int digest_brief;   /* a later part of a file already digested: its counts and what was not continued only */

static int cmp_keys(const void *a, const void *b)
{
    const struct key *x = *(const struct key *const *)a, *y = *(const struct key *const *)b;
    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

/* --no-output reads a file that stays as it is (nothing collapsed there): its counts are repeats, not lines taken out */
#define COLLAPSED_WORDS (no_output ? "repeats past the first ones (this file itself is not collapsed)" : "collapsed in the log to count lines")

static void digest_text(struct buf *d)
{
    char line[1024];
    int n;
#define ADD(...) do { n = snprintf(line, sizeof line, __VA_ARGS__); if (n > 0) buf_add(d, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1); } while (0)
    if (digest_brief) {
        ADD("\n== %s: exceptions %llu, not continued %llu (caught %llu); unwinds %llu; %s: %llu;", digest_label,
            (unsigned long long)exceptions_total, (unsigned long long)not_continued_total, (unsigned long long)caught_total,
            (unsigned long long)unwinds_total, COLLAPSED_WORDS, (unsigned long long)(collapsed_total + unwinds_collapsed));
        for (int i = 0; i < n_codes; i++) ADD(" %08x x%llu (%llu addresses)", codes[i].code, (unsigned long long)codes[i].count,
                                                (unsigned long long)codes[i].addrs);
        ADD("\n");
        for (int i = 0; i < n_not_continued && d->len < DIGEST_MAX; i++) { ADD("-- not continued %d\n", i + 1); buf_add(d, not_continued[i].p, not_continued[i].len); }
        if (not_continued_total - caught_total > (uint64_t)n_not_continued)
            ADD("(and %llu more not continued and not caught)\n", (unsigned long long)(not_continued_total - caught_total - n_not_continued));
        for (int i = 0; i < n_codes && d->len < DIGEST_MAX; i++)
            if (codes[i].n_blocks) { ADD("-- first %08x of this part\n", codes[i].code); buf_add(d, codes[i].blocks[0].p, codes[i].blocks[0].len); }
        return;
    }
    ADD("MaliBridge exceptions digest of %s (Wine +seh; droiddeck-sehfilter)\n", digest_label);
    ADD("exceptions: %llu; continued by a vectored handler: %llu; not continued: %llu (caught by a frame handler and unwound: %llu); "
        "%s: %llu; context-noise lines left out: %llu\n", (unsigned long long)exceptions_total,
        (unsigned long long)(exceptions_total - not_continued_total), (unsigned long long)not_continued_total,
        (unsigned long long)caught_total, COLLAPSED_WORDS, (unsigned long long)collapsed_total, (unsigned long long)noise_dropped);
    if (unwinds_total) {
        ADD("unwind traces (RtlUnwindEx): %llu; %s: %llu (kept in full: the first %d of each code+target_ip"
            " of", (unsigned long long)unwinds_total, COLLAPSED_WORDS, (unsigned long long)unwinds_collapsed, KEEP_PER_ADDR);
        for (size_t i = 0; i < sizeof(UNWIND_COLLAPSIBLE) / sizeof(UNWIND_COLLAPSIBLE[0]); i++) ADD(" %08x", UNWIND_COLLAPSIBLE[i]);
        ADD(", every other unwind code in full)\n");
        int shown = 0;
        for (uint32_t i = 0; i < UKEY_SLOTS && shown < 16; i++)
            if (ukeys[i].used && ukeys[i].count && ukeys[i].count > ukeys[i].kept) {
                ADD("  unwind %08x target_ip %010llX  x%llu\n", ukeys[i].code, (unsigned long long)ukeys[i].addr, (unsigned long long)ukeys[i].count);
                shown++;
            }
    }
    ADD("kept in full in the log: the first %d exceptions, the first %d of every code+address, every code but", FIRST_VERBATIM, KEEP_PER_ADDR);
    for (size_t i = 0; i < sizeof(COLLAPSIBLE) / sizeof(COLLAPSIBLE[0]); i++) ADD(" %08x", COLLAPSIBLE[i]);
    ADD(", every exception not continued that no frame handler caught (a caught one: the first %d of each code+address+landing site)"
        "\n\nBy code:\n", KEEP_PER_ADDR);
    for (int i = 0; i < n_codes; i++)
        ADD("  %08x  x%llu  continued %llu  not continued %llu  addresses %llu\n", codes[i].code, (unsigned long long)codes[i].count,
            (unsigned long long)codes[i].continued, (unsigned long long)(codes[i].count - codes[i].continued), (unsigned long long)codes[i].addrs);
    if (other_codes) ADD("  (and %llu exceptions of further codes)\n", (unsigned long long)other_codes);
    if (keys) {
        static struct key *top[KEY_SLOTS];
        size_t m = 0;
        for (uint32_t i = 0; i < KEY_SLOTS; i++) if (keys[i].used && keys[i].count) top[m++] = &keys[i];
        qsort(top, m, sizeof top[0], cmp_keys);
        ADD("\nBy code and address (%zu in all, the %d most frequent; module = the nearest one loaded below it, from +loaddll):\n",
            m, DIGEST_TOP);
        for (size_t i = 0; i < m && i < DIGEST_TOP; i++) {
            struct key *k = top[i];
            const struct module *mod = module_of(k->addr);
            char where[96] = "";
            if (mod) snprintf(where, sizeof where, " %s+0x%llx", mod->name, (unsigned long long)(k->addr - mod->base));
            char tids[110] = "";
            size_t off = 0;
            for (uint32_t j = 0; j < k->threads_seen && j < 8; j++)
                off += (size_t)snprintf(tids + off, sizeof tids - off, "%s%04x", j ? "," : "", k->tids[j]);
            ADD("  %08x %010llX%s  x%llu  %s  threads %u%s (%s)  first %s last %s  handler %010llX\n", k->code,
                (unsigned long long)k->addr, where, (unsigned long long)k->count,
                k->continued == k->count ? "all continued" : k->continued ? "some NOT continued" : "NOT continued",
                k->threads_seen > 8 ? 8 : k->threads_seen, k->threads_seen > 8 ? "+" : "", tids, k->first_ts[0] ? k->first_ts : "-",
                k->last_ts[0] ? k->last_ts : "-", (unsigned long long)k->handler);
        }
    }
    ADD("\nEvery exception neither continued by a vectored handler nor caught by a frame handler (%llu; the first %d in full):\n",
        (unsigned long long)(not_continued_total - caught_total), DIGEST_NOT_CONTINUED);
    for (int i = 0; i < n_not_continued && d->len < DIGEST_MAX; i++) { ADD("-- %d\n", i + 1); buf_add(d, not_continued[i].p, not_continued[i].len); }
    ADD("\nThe first %d exceptions of each code in full:\n", DIGEST_BLOCKS_PER_CODE);
    for (int i = 0; i < n_codes && d->len < DIGEST_MAX; i++)
        for (int j = 0; j < codes[i].n_blocks && d->len < DIGEST_MAX; j++) {
            ADD("-- %08x #%d\n", codes[i].code, j + 1);
            buf_add(d, codes[i].blocks[j].p, codes[i].blocks[j].len);
        }
    if (d->len >= DIGEST_MAX) ADD("[digest cut at %d KB]\n", DIGEST_MAX >> 10);
#undef ADD
}

static void digest_write(void)
{
    if (!digest_path || (!exceptions_total && !unwinds_total)) return;
    struct buf d = {0};
    digest_text(&d);
    if (digest_append) {
        int fd = open(digest_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) {
            off_t size = lseek(fd, 0, SEEK_END);   /* not stat(): GLIBC_2.33; the guest's glibc floor is clipboard's 2.34 */
            if (size >= 0 && size + (off_t)d.len <= DIGEST_APPEND_MAX && write(fd, d.p, d.len) < 0) {}
            close(fd);
        }
    } else {
        /* the temp is a dot-file: Send logs never packs dot-files (SessionLogShare.sessionFiles) */
        char tmp[4096];
        const char *slash = strrchr(digest_path, '/');
        int dirlen = slash ? (int)(slash - digest_path + 1) : 0;
        snprintf(tmp, sizeof tmp, "%.*s.%s.tmp", dirlen, digest_path, slash ? slash + 1 : digest_path);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            size_t off = 0;
            while (off < d.len) { ssize_t w = write(fd, d.p + off, d.len - off); if (w < 0) { if (errno == EINTR) continue; break; } off += (size_t)w; }
            close(fd);
            if (off == d.len) rename(tmp, digest_path); else unlink(tmp);
        }
    }
    free(d.p);
    digest_dirty = 0;
}

/* ---------- line handling ---------- */
static int open_not_continued;   /* blocks whose vectored handler did not continue, still open */

static void close_not_continued(uint64_t now)
{
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i].used && threads[i].in_block && threads[i].resolved_other) block_close(&threads[i], 0, now);
    open_not_continued = 0;
}

static void handle_line(const char *line, size_t len, uint64_t now)
{
    /* len includes the '\n' when there is one */
    struct wine_line w;
    size_t body = len && line[len - 1] == '\n' ? len - 1 : len;
    if (!parse_wine(line, body, &w)) {
        /* 'wine: Unhandled page fault ... (thread 01b4)', FEX's own lines, a crash handler's text: an exception already known not to
         * be continued goes out before it, so the fault reads in order */
        if (open_not_continued) close_not_continued(now);
        close_unwinds(now);
        out_put(line, len);
        return;
    }
    if (!w.seh) {
        if (w.cls == 1 && w.func_len == 12 && !memcmp(w.func, "build_module", 12)) note_module(w.msg, w.msg_len);
        if (w.tid_len) {
            struct thread *t = thread_slot(w.tid, w.tid_len, 0);
            if (t && t->u_open) {
                if (w.unwind && w.cls == 1 && t->ublock.len < BLOCK_MAX) { buf_add(&t->ublock, line, len); return; }   /* its +unwind lines */
                unwind_close(t, now);
            }
            if (t && t->in_block) block_close(t, 0, now);  /* its exception led to something else: in full, before this line */
        }
        out_put(line, len);
        return;
    }
    struct thread *t = thread_get(w.tid ? w.tid : "", w.tid_len);
    if (!t) { out_put(line, len); return; }
    int dispatch = w.func_len == 18 && !memcmp(w.func, "dispatch_exception", 18);
    int uw_func = w.func_len == 11 && !memcmp(w.func, "RtlUnwindEx", 11);
    int uw_start = uw_func && w.cls == 1 && starts(w.msg, w.msg_len, "code=");
    if (t->u_open) {
        int restore = w.cls == 1 && w.func_len == 17 && !memcmp(w.func, "RtlRestoreContext", 17);
        if (w.cls == 1 && ((uw_func && !uw_start) || restore) && t->ublock.len < BLOCK_MAX) {
            buf_add(&t->ublock, line, len);
            if (restore) unwind_close(t, now);   /* the longjmp lands: the trace is complete */
            return;
        }
        unwind_close(t, now);   /* anything else, a new unwind included: the held trace is decided first */
    }
    if (uw_start && !t->in_block) {
        windows_emit(t, now, 0);
        t->u_open = 1; open_unwinds++;
        t->u_opened_ms = now;
        t->ublock.len = 0;
        t->u_code = (uint32_t)hex_at(w.msg + 5, w.msg + w.msg_len);
        const char *a = find(w.msg, w.msg_len, " target_ip=");
        t->u_addr = a ? hex_at(a + 11, w.msg + w.msg_len) : 0;
        copy_ts(t->u_ts, sizeof t->u_ts, w.ts, w.ts_len);
        buf_add(&t->ublock, line, len);
        return;
    }
    if (dispatch && starts(w.msg, w.msg_len, "backtrace: --- Exception")) {
        block_open(t, now);
        copy_ts(t->ts, sizeof t->ts, w.ts, w.ts_len);
    } else if (dispatch && starts(w.msg, w.msg_len, "code=")) {
        if (!t->in_block || t->have_code) { block_open(t, now); copy_ts(t->ts, sizeof t->ts, w.ts, w.ts_len); }
        t->have_code = 1;
        t->code = (uint32_t)hex_at(w.msg + 5, w.msg + w.msg_len);
        const char *a = find(w.msg, w.msg_len, " addr=");
        if (a) t->addr = hex_at(a + 6, w.msg + w.msg_len);
    }
    if (!t->in_block) {
        int noise = (w.func_len == 29 && !memcmp(w.func, "RtlInitializeExtendedContext2", 29)) ||
                    (w.func_len == 25 && !memcmp(w.func, "RtlLocateExtendedFeature2", 25));
        if (noise && prior_exceptions + exceptions_total >= FIRST_VERBATIM) { noise_dropped++; return; }
        out_put(line, len);
        return;
    }
    buf_add(&t->block, line, len);
    if (w.cls != 1 && w.cls != 2) { block_close(t, 0, now); return; }  /* err:seh / fixme:seh: in full */
    if (!dispatch && !(w.func_len == 22 && !memcmp(w.func, "call_vectored_handlers", 22)) &&
        !(w.func_len == 29 && !memcmp(w.func, "RtlInitializeExtendedContext2", 29)) &&
        !(w.func_len == 25 && !memcmp(w.func, "RtlLocateExtendedFeature2", 25))) {
        t->resolved_other = 1;   /* frame handlers, unwinding, a context restore: it went past the vectored handlers */
        open_not_continued = 1;
    }
    if (w.func_len == 22 && !memcmp(w.func, "call_vectored_handlers", 22) && starts(w.msg, w.msg_len, "handler at ")) {
        const char *r = find(w.msg, w.msg_len, " returned ");
        if (r && t->have_code) {
            t->handler = hex_at(w.msg + 11, w.msg + w.msg_len);
            uint64_t ret = hex_at(r + 10, w.msg + w.msg_len);
            if (ret == 0xffffffffull && !t->resolved_other) { block_close(t, 1, now); return; }
            t->resolved_other = 1;   /* CONTINUE_SEARCH: what follows decides; the block goes out in full */
            open_not_continued = 1;
        }
    }
    if (w.cls == 1 && uw_start && t->have_code && !t->target) {
        const char *a = find(w.msg, w.msg_len, " target_ip=");
        if (a) t->target = hex_at(a + 11, w.msg + w.msg_len);
    }
    if (w.cls == 1 && w.func_len == 17 && !memcmp(w.func, "RtlRestoreContext", 17) && t->have_code && t->resolved_other &&
        starts(w.msg, w.msg_len, "returning to ")) {
        t->caught = 1;               /* a frame handler unwound it and the thread goes on at the landing site: the block is complete */
        block_close(t, 0, now);
        return;
    }
    if (t->block.len >= BLOCK_MAX) block_close(t, 0, now);
}

static void sweep(uint64_t now, int all)
{
    for (int i = 0; i < MAX_THREADS; i++) {
        struct thread *t = &threads[i];
        if (!t->used) continue;
        if (t->in_block && (all || now - t->opened_ms >= BLOCK_AGE_MS)) block_close(t, 0, now);
        if (t->u_open && (all || now - t->u_opened_ms >= BLOCK_AGE_MS)) unwind_close(t, now);
        windows_emit(t, now, all);
    }
}

static volatile sig_atomic_t stop;
static void on_term(int sig) { (void)sig; stop = 1; }

static char carry[LINE_MAX_LEN];
static size_t carry_len;

static void feed(const char *p, size_t n, uint64_t now)
{
    while (n > 0) {
        const char *nl = memchr(p, '\n', n);
        if (!nl) {
            if (carry_len + n > sizeof carry) { out_put(carry, carry_len); carry_len = 0; out_put(p, n); return; }  /* a huge line: as it comes */
            memcpy(carry + carry_len, p, n);
            carry_len += n;
            return;
        }
        size_t k = (size_t)(nl - p) + 1;
        if (carry_len) {
            if (carry_len + k > sizeof carry) { out_put(carry, carry_len); out_put(p, k); }
            else { memcpy(carry + carry_len, p, k); handle_line(carry, carry_len + k, now); }
            carry_len = 0;
        } else handle_line(p, k, now);
        p += k;
        n -= k;
    }
}

static void finish(void)
{
    if (carry_len) { handle_line(carry, carry_len, now_ms()); carry_len = 0; }
    sweep(now_ms(), 1);
    out_flush();
    digest_write();
}

/* ---------- --state: repeat counts across the parts of one file ---------- */
static const char *state_path;

static long long dec(const char *p);

/* no fscanf: gcc 13+ binds it to __isoc23_fscanf (GLIBC_2.38), newer than the guest may have */
static const char *state_field(const char *p, const char *end, const char **field)
{
    while (p < end && (*p == ' ' || *p == '\n')) p++;
    *field = p;
    while (p < end && *p != ' ' && *p != '\n') p++;
    return p;
}

static void state_load(void)
{
    int fd = state_path ? open(state_path, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return;
    struct buf b = {0};
    char chunk[65536];
    ssize_t n;
    while ((n = read(fd, chunk, sizeof chunk)) > 0) buf_add(&b, chunk, (size_t)n);
    close(fd);
    static const char magic[] = "sehfilter-state 1 ";
    if (!b.p || b.len < sizeof magic || memcmp(b.p, magic, sizeof magic - 1)) { free(b.p); return; }
    const char *end = b.p + b.len, *p = b.p + sizeof magic - 1, *f;
    char num[24];
    p = state_field(p, end, &f);
    size_t len = (size_t)(p - f) < sizeof num - 1 ? (size_t)(p - f) : sizeof num - 1;
    memcpy(num, f, len); num[len] = 0;
    prior_exceptions = (uint64_t)dec(num);
    for (;;) {
        const char *kind, *code, *addr, *kept, *spare;
        p = state_field(p, end, &kind); if (p == kind) break;
        p = state_field(p, end, &code); p = state_field(p, end, &addr); p = state_field(p, end, &kept); p = state_field(p, end, &spare);
        if (p == spare) break;
        len = (size_t)(spare - kept - 1) < sizeof num - 1 ? (size_t)(spare - kept - 1) : sizeof num - 1;
        memcpy(num, kept, len); num[len] = 0;
        uint32_t c = (uint32_t)hex_at(code, addr);
        uint64_t a = hex_at(addr, kept);
        uint64_t k = (uint64_t)dec(num);
        if (*kind == 'k') { int fresh; struct key *e = key_get(c, a, &fresh); if (e) e->kept = k; }
        else if (*kind == 'u') { struct ukey *e = ukey_find(ukeys, &ukeys_used, c, a); if (e) e->kept = k; }
        else if (*kind == 'c') { struct ukey *e = ukey_find(ckeys, &ckeys_used, c, a); if (e) e->kept = k; }
    }
    free(b.p);
}

static void state_save(void)
{
    if (!state_path) return;
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.tmp", state_path);
    FILE *f = fopen(tmp, "we");
    if (!f) return;
    fprintf(f, "sehfilter-state 1 %llu\n", (unsigned long long)(prior_exceptions + exceptions_total));
    for (uint32_t i = 0; keys && i < KEY_SLOTS; i++)
        if (keys[i].used && keys[i].kept) fprintf(f, "k %x %llx %llu 0\n", keys[i].code, (unsigned long long)keys[i].addr, (unsigned long long)keys[i].kept);
    for (uint32_t i = 0; i < UKEY_SLOTS; i++) {
        if (ukeys[i].used && ukeys[i].kept) fprintf(f, "u %x %llx %llu 0\n", ukeys[i].code, (unsigned long long)ukeys[i].addr, (unsigned long long)ukeys[i].kept);
        if (ckeys[i].used && ckeys[i].kept) fprintf(f, "c %x %llx %llu 0\n", ckeys[i].code, (unsigned long long)ckeys[i].addr, (unsigned long long)ckeys[i].kept);
    }
    if (fclose(f) == 0) rename(tmp, state_path); else unlink(tmp);
}

/* not atoll/strtoll: gcc 13+ binds them to __isoc23_strtoll (GLIBC_2.38), newer than the guest may have */
static long long dec(const char *p)
{
    long long v = 0;
    while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
    return v;
}

static int usage(void)
{
    fprintf(stderr, "usage: droiddeck-sehfilter [--digest PATH [--append] [--brief]] [--label NAME] [--no-output] [--state PATH] [--range START END FILE]\n");
    return 2;
}

int main(int argc, char **argv)
{
    const char *file = NULL;
    long long from = 0, to = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--digest") && i + 1 < argc) digest_path = argv[++i];
        else if (!strcmp(argv[i], "--append")) digest_append = 1;
        else if (!strcmp(argv[i], "--brief")) digest_brief = 1;
        else if (!strcmp(argv[i], "--label") && i + 1 < argc) digest_label = argv[++i];
        else if (!strcmp(argv[i], "--no-output")) no_output = 1;
        else if (!strcmp(argv[i], "--state") && i + 1 < argc) state_path = argv[++i];
        else if (!strcmp(argv[i], "--range") && i + 3 < argc) { from = dec(argv[++i]); to = dec(argv[++i]); file = argv[++i]; }
        else return usage();
    }
    keys = calloc(KEY_SLOTS, sizeof *keys);   /* ~7 MB virtual, pages touched only as keys come (a test log: 253 keys) */
    signal(SIGHUP, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, SIG_IGN);   /* GNU dd prints its counts on USR1; a filter killed by one would end the filtering */
    signal(SIGUSR2, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;   /* no SA_RESTART: read() returns, the open blocks go out in full */
    sigaction(SIGTERM, &sa, NULL);
    static char in[READ_SIZE];
    if (file) {
        int fd = open(file, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 1;
        if (lseek(fd, (off_t)from, SEEK_SET) < 0) return 1;
        state_load();
        long long left = to < 0 ? -1 : to - from;
        while (left != 0) {
            size_t want = left < 0 || left > (long long)sizeof in ? sizeof in : (size_t)left;
            ssize_t n = read(fd, in, want);
            if (n <= 0) break;
            feed(in, (size_t)n, 0);
            if (left > 0) left -= n;
        }
        close(fd);
        finish();
        state_save();
        return 0;
    }
    uint64_t last_sweep = now_ms();
    for (;;) {
        struct pollfd pfd = { .fd = 0, .events = POLLIN };
        int ready = poll(&pfd, 1, 0);
        if (ready == 0) {
            /* input paused: everything so far reaches the log now */
            out_flush();
            ready = poll(&pfd, 1, BLOCK_AGE_MS);
            if (ready == 0) {
                uint64_t now = now_ms();
                sweep(now, 0);
                out_flush();
                last_sweep = now;
                if (digest_dirty && now - digest_written_ms >= 1000) { digest_write(); digest_written_ms = now; }
                if (stop) { stop = 0; sweep(now, 1); out_flush(); digest_write(); }
                continue;
            }
        }
        /* SIGTERM (a teardown): everything open goes out in full now, and the filter goes on draining (exiting would hand
         * the session's writers EPIPE); it ends at EOF like the dd behind it */
        if (stop) { uint64_t t = now_ms(); stop = 0; sweep(t, 1); out_flush(); digest_write(); }
        if (ready < 0) { if (errno == EINTR) continue; break; }
        ssize_t n = read(0, in, sizeof in);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) break;
        uint64_t now = now_ms();
        feed(in, (size_t)n, now);
        if (now - last_sweep >= 100) {
            sweep(now, 0);
            last_sweep = now;
            if (digest_dirty && now - digest_written_ms >= 1000) { digest_write(); digest_written_ms = now; }
        }
        if (out_broken) { /* nobody reads our output any more: keep draining so the session never blocks */ no_output = 1; }
    }
    finish();
    return 0;
}
