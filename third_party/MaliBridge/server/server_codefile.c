/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * LAZY CODE FILE (on wherever VKBRIDGE_LAZY_PIPES defers; VKBRIDGE_LAZY_CODEFILE=0 turns it off): the shader code of deferred pipeline creates kept in a
 * file beside the program's pipeline cache (<name>.code next to <name>.vkpc) instead of in RAM.
 * A deferred create (server_lazypipe.c) keeps its stages' SPIR-V until the pipeline is made at its first bind; vkd3d-proton and
 * DXVK destroy their modules right after the create, so that code is held only for the deferred pipelines, and ~96 % of them are
 * never made. Lies of P, Galaxy Tab S11 Ultra, a learned session ( srv.log): 'shader code held' 546 MB (35688 refs)
 * against 37 MB without deferral, ~260 MB of it resident heap and the rest in zram. Written to this file once per distinct code,
 * it is clean page cache: the first thing the kernel takes back, never swapped. The few made read their code back (pread).
 *
 * Read with pread, not a mapping: a file truncated or replaced under a mapping is SIGBUS (a server crash), a short read is
 * handled; touched mapped pages would count in the server's RSS; the code is wanted only for the vkCreateShaderModule of a make.
 *
 * The file: a 64-byte header ("VKBCODEF", version 1, 'durable up to' offset, crc) and records of a 32-byte header ("VKBCREC1",
 * 64-bit hash, size, crc32 of the code, crc32 of hash + size + crc) and the code, padded to 8 bytes.
 *   - at open the record headers are read (not the code) up to the durable offset; a header that does not check ends the
 *     file there. Records past the durable offset (appended since the last fdatasync: a power loss can leave them zeroed) and a
 *     torn tail are cut off by the first process that opens the file alone (flock: every user holds it shared); a process that
 *     is not alone takes what is whole and appends only if the file ends where the last whole record does;
 *   - a code is found by hash, size and crc32 of the code (computed from the code in hand: no read of the file); the code store's
 *     rule (a hash match alone never makes two codes one) is met by 96 bits plus the size, not a compare, so a second session
 *     reads nothing back at its load ( 12-07: a full compare would read up to ~0.5 GB from an eMMC phone's flash while
 *     the game loads);
 *   - appends under an OFD lock (several processes of one program share the file), one pwrite per record; vkb_codefile_sync
 *     (lazypipe's 30-s history write and the device's end) makes them durable;
 *   - a read back checks the record's header and the crc32 of the code; a mismatch marks the record bad in the file
 *     ("VKBCBAD1": never taken again, the code is appended anew by the next deferral) and the make fails as a failed make.
 * Limits: VKBRIDGE_LAZY_CODEFILE_MB per file (1024); a file grows by the larger of 5 % of the free storage (none under 2 GB free) and what keeps 4 GB free (cf_room). Past any of them, the code stays in RAM as before. Measured (s8c, 12-08): Lies of P on the S11 Ultra, learned
 * session: shader code held 546 MB -> 12 MB, server anon + swap -0.58 GB, zram pool -1.1 GB; Tab S10+ X826B -1.23 GB; the
 * file 528 MB, written once; 0 bad records. The pipeline cache's trim removes a game's .code with its .vkpc.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define CF_HDR 64u
#define CF_REC 32u
#define CF_VERSION 1u
#define CF_KEEP_FREE (4ull << 30) /* storage that stays free after an append (the 12-08 rule) */
#define CF_OLD_FLOOR (2ull << 30) /* the rule before 12-08: no file under 2 GB free, else the file within 5 % of the free storage */
static const char cf_magic[8] = {'V', 'K', 'B', 'C', 'O', 'D', 'E', 'F'};
static const char rec_magic[8] = {'V', 'K', 'B', 'C', 'R', 'E', 'C', '1'};
static const char bad_magic[8] = {'V', 'K', 'B', 'C', 'B', 'A', 'D', '1'};

typedef struct cf_ent {
    uint64_t hash; /* 0: empty slot */
    uint64_t off;  /* of the record's header */
    uint32_t size, crc;
    uint32_t bad;
} cf_ent;

struct vkb_codefile {
    struct vkb_codefile *next;
    char path[600];
    int fd;
    unsigned users;
    int can_append; /* the file ends where its last whole record does */
    pthread_mutex_t lk;
    cf_ent *t;
    uint32_t cap, n;
    uint64_t end;     /* the end of the last whole record known */
    uint64_t durable; /* in the header */
    uint64_t limit;
    uint64_t test_free; /* VKBRIDGE_TEST_CODEFILE_FREE_MB, bytes (0: the real free storage) */
    uint64_t free_seen, cap_seen; /* the free storage and the room left at the last append decision (bytes) */
    const char *rule_seen;        /* the rule that set that room (cf_room) */
    int cap_said;                 /* the 'appends stopped' line is said once per file and process */
    int dirty; /* appended since the last sync */
    /* counted since open, for the line */
    uint64_t open_records, open_bytes, appended, app_bytes, found, readback, rb_bytes, bad, ram, torn;
};

static pthread_mutex_t cf_list_lk = PTHREAD_MUTEX_INITIALIZER;
static struct vkb_codefile *cf_list;

/* ---- crc32 (IEEE, table) and the 64-bit hash (the code store's kind) */
static uint32_t crc_tab[256];
static pthread_once_t crc_once = PTHREAD_ONCE_INIT;
static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_tab[i] = c;
    }
}
static uint32_t crc32_of(const void *p, size_t n)
{
    pthread_once(&crc_once, crc_init);
    const uint8_t *b = p;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = crc_tab[(c ^ b[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static uint64_t hash_of(const uint32_t *code, size_t size)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ size;
    const uint8_t *p = (const uint8_t *)code;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ (w * 0xff51afd7ed558ccdull)) * 0xc4ceb9fe1a85ec53ull;
        h ^= h >> 29;
    }
    for (; i < size; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    h ^= h >> 32;
    return h ? h : 1;
}

typedef struct rec_hdr {
    char magic[8];
    uint64_t hash;
    uint32_t size, crc, hcrc, pad;
} rec_hdr;
typedef struct file_hdr {
    char magic[8];
    uint32_t version, hdr_size;
    uint64_t durable;
    uint8_t reserved[36];
    uint32_t crc; /* of the 60 bytes before it */
} file_hdr;
_Static_assert(sizeof(rec_hdr) == CF_REC, "record header");
_Static_assert(sizeof(file_hdr) == CF_HDR, "file header");

static uint32_t rec_hcrc(const rec_hdr *r) { return crc32_of(&r->hash, 16); }
static uint64_t pad8(uint64_t n) { return (n + 7) & ~7ull; }

/* ---- index (lk held) */
static cf_ent *slot(struct vkb_codefile *f, uint64_t h, uint32_t size, uint32_t crc, int any)
{
    if (!f->cap) return NULL;
    for (uint32_t i = (uint32_t)h & (f->cap - 1);; i = (i + 1) & (f->cap - 1)) {
        cf_ent *e = &f->t[i];
        if (!e->hash) return any ? e : NULL;
        if (e->hash == h && e->size == size && e->crc == crc && !e->bad) return e;
    }
}
static int index_add(struct vkb_codefile *f, uint64_t h, uint64_t off, uint32_t size, uint32_t crc)
{
    if ((f->n + 1) * 2 > f->cap) {
        uint32_t nc = f->cap ? f->cap * 2 : 1024;
        cf_ent *nt = calloc(nc, sizeof(*nt)), *ot = f->t;
        if (!nt) return -1;
        uint32_t oc = f->cap;
        f->t = nt, f->cap = nc;
        for (uint32_t i = 0; i < oc; i++)
            if (ot[i].hash && !ot[i].bad) *slot(f, ot[i].hash, ot[i].size, ot[i].crc, 1) = ot[i];
        free(ot);
    }
    cf_ent *e = slot(f, h, size, crc, 1);
    if (e->hash) return 0; /* there already (another process appended the same code) */
    e->hash = h, e->off = off, e->size = size, e->crc = crc, e->bad = 0;
    f->n++;
    return 0;
}

/* whole records from `from` to `to` into the index; returns where the last whole one ends */
static uint64_t scan(struct vkb_codefile *f, uint64_t from, uint64_t to, uint64_t *count, uint64_t *bytes)
{
    uint64_t at = from;
    while (at + CF_REC <= to) {
        rec_hdr r;
        if (pread(f->fd, &r, sizeof(r), (off_t)at) != (ssize_t)sizeof(r)) break;
        int good = !memcmp(r.magic, rec_magic, 8), bad = !memcmp(r.magic, bad_magic, 8);
        if ((!good && !bad) || rec_hcrc(&r) != r.hcrc || !r.size || r.size & 3 || at + CF_REC + pad8(r.size) > to) break;
        if (good && index_add(f, r.hash, at, r.size, r.crc) == 0 && count) (*count)++, *bytes += r.size;
        at += CF_REC + pad8(r.size);
    }
    return at;
}

static int write_hdr(struct vkb_codefile *f, uint64_t durable)
{
    file_hdr h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, cf_magic, 8);
    h.version = CF_VERSION, h.hdr_size = CF_HDR, h.durable = durable;
    h.crc = crc32_of(&h, 60);
    return pwrite(f->fd, &h, sizeof(h), 0) == (ssize_t)sizeof(h) ? 0 : -1;
}

static int ofd_lock(int fd, int type)
{
    struct flock l;
    memset(&l, 0, sizeof(l));
    l.l_type = (short)type, l.l_whence = SEEK_SET, l.l_start = 0, l.l_len = 1;
#ifdef F_OFD_SETLKW
    return fcntl(fd, F_OFD_SETLKW, &l);
#else
    return fcntl(fd, F_SETLKW, &l);
#endif
}

static struct vkb_codefile *open_file(const char *path)
{
    struct vkb_codefile *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    snprintf(f->path, sizeof(f->path), "%s", path);
    pthread_mutex_init(&f->lk, NULL);
    f->fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (f->fd < 0) {
        VKB_WARN("code file %s: cannot open (%s): deferred code stays in RAM", path, strerror(errno));
        pthread_mutex_destroy(&f->lk);
        free(f);
        return NULL;
    }
    const char *mb = vkb_srv_env("VKBRIDGE_LAZY_CODEFILE_MB");
    f->limit = (uint64_t)(mb && *mb ? strtoull(mb, NULL, 10) : 1024) << 20;
    const char *tf = vkb_srv_env("VKBRIDGE_TEST_CODEFILE_FREE_MB");
    f->test_free = (uint64_t)(tf && *tf ? strtoull(tf, NULL, 10) : 0) << 20;
    int alone = flock(f->fd, LOCK_EX | LOCK_NB) == 0; /* no other process has it open */
    if (!alone) flock(f->fd, LOCK_SH);
    ofd_lock(f->fd, F_WRLCK);
    struct stat st;
    fstat(f->fd, &st);
    file_hdr h;
    int hdr_ok = st.st_size >= (off_t)CF_HDR && pread(f->fd, &h, sizeof(h), 0) == (ssize_t)sizeof(h) && !memcmp(h.magic, cf_magic, 8) &&
                 h.version == CF_VERSION && h.hdr_size == CF_HDR && h.crc == crc32_of(&h, 60) && h.durable >= CF_HDR &&
                 h.durable <= (uint64_t)st.st_size;
    if (!hdr_ok) {
        if (alone || st.st_size == 0) {
            if (ftruncate(f->fd, 0) == 0 && write_hdr(f, CF_HDR) == 0) {
                f->end = f->durable = CF_HDR, f->can_append = 1;
                if (st.st_size) f->torn = (uint64_t)st.st_size;
            }
        } /* else: another process is writing a file whose header we cannot read: nothing taken, nothing appended */
    } else if (alone) {
        f->durable = h.durable;
        f->end = scan(f, CF_HDR, h.durable, &f->open_records, &f->open_bytes);
        if ((uint64_t)st.st_size > f->end) { /* past the durable offset (no fdatasync since) or a torn tail: cut off */
            f->torn = (uint64_t)st.st_size - f->end;
            if (ftruncate(f->fd, (off_t)f->end) != 0) f->end = 0;
        }
        if (f->end && f->end != f->durable) write_hdr(f, f->durable = f->end);
        f->can_append = f->end != 0;
    } else {
        f->durable = h.durable;
        f->end = scan(f, CF_HDR, (uint64_t)st.st_size, &f->open_records, &f->open_bytes);
        f->can_append = f->end == (uint64_t)st.st_size;
    }
    ofd_lock(f->fd, F_UNLCK);
    if (alone) flock(f->fd, LOCK_SH); /* converted: the next process to open is not alone */
    VKB_INFO("code file %s: %llu records (%.1f MB) taken at open%s%s", path, (unsigned long long)f->open_records,
             f->open_bytes / 1048576.0, f->torn ? ", a torn or not-durable tail cut off" : "",
             f->can_append ? "" : "; this process appends nothing (another one is writing it)");
    return f;
}

struct vkb_codefile *vkb_codefile_open(const char *vkpc_path)
{
    char path[600];
    size_t n = strlen(vkpc_path);
    snprintf(path, sizeof(path), "%.*s.code", (int)(n > 5 && !strcmp(vkpc_path + n - 5, ".vkpc") ? n - 5 : n), vkpc_path);
    pthread_mutex_lock(&cf_list_lk);
    struct vkb_codefile *f = cf_list;
    while (f && strcmp(f->path, path)) f = f->next;
    if (!f && (f = open_file(path))) f->next = cf_list, cf_list = f;
    if (f) f->users++;
    pthread_mutex_unlock(&cf_list_lk);
    return f;
}

static void sync_locked(struct vkb_codefile *f)
{
    if (!f->dirty || !f->end) return;
    if (fdatasync(f->fd) == 0 && write_hdr(f, f->end) == 0 && fdatasync(f->fd) == 0) f->durable = f->end, f->dirty = 0;
}

void vkb_codefile_sync(struct vkb_codefile *f)
{
    if (!f) return;
    pthread_mutex_lock(&f->lk);
    ofd_lock(f->fd, F_WRLCK);
    /* the header names the end this process knows of; another process's later records become durable at its own sync */
    struct stat st;
    if (fstat(f->fd, &st) == 0 && (uint64_t)st.st_size > f->end && f->can_append) f->end = scan(f, f->end, (uint64_t)st.st_size, NULL, NULL);
    sync_locked(f);
    ofd_lock(f->fd, F_UNLCK);
    pthread_mutex_unlock(&f->lk);
}

void vkb_codefile_close(struct vkb_codefile *f)
{
    if (!f) return;
    vkb_codefile_sync(f);
    pthread_mutex_lock(&cf_list_lk);
    if (--f->users) {
        pthread_mutex_unlock(&cf_list_lk);
        return;
    }
    for (struct vkb_codefile **pp = &cf_list; *pp; pp = &(*pp)->next)
        if (*pp == f) {
            *pp = f->next;
            break;
        }
    pthread_mutex_unlock(&cf_list_lk);
    /* a file that never took a record (a session that deferred nothing) is not left behind, unless another process has it */
    if (f->end == CF_HDR && !f->n && flock(f->fd, LOCK_EX | LOCK_NB) == 0) {
        struct stat st;
        if (fstat(f->fd, &st) == 0 && st.st_size == (off_t)CF_HDR) unlink(f->path);
    }
    close(f->fd);
    free(f->t);
    pthread_mutex_destroy(&f->lk);
    free(f);
}
/* The room a file may still grow by with [freeb] free: the LARGER of the rule before 12-08 (the file within 5 % of the free storage,
 * none under 2 GB free) and the 12-08 one (4 GB stay free after it), never past the per-file limit ( 12-08: with the 4 GB rule
 * alone a Tab S10+ with 3.6 GB free wrote nothing where s8d wrote 136 MB; a phone with little storage keeps s8d's room, a roomy one
 * gets up to the per-file limit). *rule names what set it (the cap and device-end lines). */
static uint64_t cf_room(uint64_t freeb, uint64_t end, uint64_t limit, const char **rule)
{
    uint64_t pct = freeb < CF_OLD_FLOOR ? 0 : freeb / 20;
    uint64_t old = pct > end ? pct - end : 0;
    uint64_t keep = freeb > CF_KEEP_FREE ? freeb - CF_KEEP_FREE : 0;
    uint64_t room = old > keep ? old : keep;
    uint64_t left = limit > end ? limit - end : 0;
    *rule = old > keep ? "5 % of the free storage" : "4 GB kept free";
    if (room > left) room = left, *rule = "the per-file limit";
    return room;
}


uint64_t vkb_codefile_put(struct vkb_codefile *f, const uint32_t *code, size_t size)
{
    if (!f || !code || !size || size & 3 || size > 0x7fffffffu) return 0;
    uint64_t h = hash_of(code, size);
    uint32_t crc = crc32_of(code, size);
    pthread_mutex_lock(&f->lk);
    cf_ent *e = slot(f, h, (uint32_t)size, crc, 0);
    if (e) {
        f->found++;
        uint64_t off = e->off;
        pthread_mutex_unlock(&f->lk);
        return off;
    }
    if (!f->can_append || f->end + CF_REC + pad8(size) > f->limit) {
        if (f->can_append && !f->cap_said) {
            f->cap_said = 1;
            VKB_INFO("code file %s: appends stopped: per-file limit %llu MB reached (VKBRIDGE_LAZY_CODEFILE_MB); the code that follows "
                     "stays in RAM", f->path, (unsigned long long)(f->limit >> 20));
        }
        f->ram++;
        pthread_mutex_unlock(&f->lk);
        return 0;
    }
    /* the storage: the room of cf_room (the larger of 5 % of the free storage and what keeps 4 GB free); a nearly full phone keeps
     * the code in RAM, as before the file. VKBRIDGE_TEST_CODEFILE_FREE_MB imitates the free storage (host tests) */
    struct statvfs sv;
    uint64_t freeb = f->test_free ? f->test_free : fstatvfs(f->fd, &sv) == 0 ? (uint64_t)sv.f_bavail * sv.f_frsize : 0;
    uint64_t grow = CF_REC + pad8(size);
    f->free_seen = freeb, f->cap_seen = cf_room(freeb, f->end, f->limit, &f->rule_seen); /* what the file may still grow by */
    if (grow > f->cap_seen) {
        if (!f->cap_said) {
            f->cap_said = 1;
            VKB_INFO("code file %s: appends stopped: storage free %llu MB, room %llu MB (set by %s; the larger of 5 %% of the free "
                     "storage and what keeps 4 GB free), per-file limit %llu MB; the file holds %.1f MB, the code that follows stays in RAM",
                     f->path, (unsigned long long)(freeb >> 20), (unsigned long long)(f->cap_seen >> 20), f->rule_seen ? f->rule_seen : "-",
                     (unsigned long long)(f->limit >> 20), (f->end > CF_HDR ? f->end - CF_HDR : 0) / 1048576.0);
        }
        f->ram++;
        pthread_mutex_unlock(&f->lk);
        return 0;
    }
    ofd_lock(f->fd, F_WRLCK);
    struct stat st;
    uint64_t off = 0;
    if (fstat(f->fd, &st) == 0) {
        if ((uint64_t)st.st_size > f->end) { /* another process appended: take its records first */
            f->end = scan(f, f->end, (uint64_t)st.st_size, NULL, NULL);
            if (f->end != (uint64_t)st.st_size) f->can_append = 0;
        }
        e = slot(f, h, (uint32_t)size, crc, 0);
        if (e) {
            f->found++;
            off = e->off;
        } else if (f->can_append && (uint64_t)st.st_size == f->end) {
            size_t len = CF_REC + pad8(size);
            uint8_t *buf = calloc(1, len);
            if (buf) {
                rec_hdr r;
                memset(&r, 0, sizeof(r));
                memcpy(r.magic, rec_magic, 8);
                r.hash = h, r.size = (uint32_t)size, r.crc = crc;
                r.hcrc = rec_hcrc(&r);
                memcpy(buf, &r, sizeof(r));
                memcpy(buf + CF_REC, code, size);
                if (pwrite(f->fd, buf, len, (off_t)f->end) == (ssize_t)len && index_add(f, h, f->end, (uint32_t)size, crc) == 0) {
                    off = f->end;
                    f->end += len, f->dirty = 1, f->appended++, f->app_bytes += len;
                } else {
                    int er = errno;
                    if (ftruncate(f->fd, (off_t)f->end) != 0) f->can_append = 0; /* a part written: never append after it */
                    if (vkb_cache_write_failed("code file", er)) VKB_WARN("code file %s: append failed (%s)", f->path, strerror(er));
                }
                free(buf);
            }
        }
    }
    ofd_lock(f->fd, F_UNLCK);
    if (!off) f->ram++;
    pthread_mutex_unlock(&f->lk);
    return off;
}

int vkb_codefile_read(struct vkb_codefile *f, uint64_t off, uint32_t *buf, size_t size)
{
    if (!f || !off) return -1;
    rec_hdr r;
    int ok = pread(f->fd, &r, sizeof(r), (off_t)off) == (ssize_t)sizeof(r) && !memcmp(r.magic, rec_magic, 8) && rec_hcrc(&r) == r.hcrc &&
             r.size == size && pread(f->fd, buf, size, (off_t)(off + CF_REC)) == (ssize_t)size && crc32_of(buf, size) == r.crc &&
             hash_of(buf, size) == r.hash;
    pthread_mutex_lock(&f->lk);
    if (ok) {
        f->readback++, f->rb_bytes += size;
    } else {
        f->bad++;
        for (uint32_t i = 0; i < f->cap; i++)
            if (f->t[i].hash && f->t[i].off == off) f->t[i].bad = 1; /* never found again in this process */
        ofd_lock(f->fd, F_WRLCK);
        if (pwrite(f->fd, bad_magic, 8, (off_t)off) != 8) { /* nothing more to do: the next open finds its crc wrong */ }
        ofd_lock(f->fd, F_UNLCK);
        VKB_WARN("code file %s: the record at %llu did not check (%zu bytes): marked bad, its pipeline's make fails", f->path,
                 (unsigned long long)off, size);
    }
    pthread_mutex_unlock(&f->lk);
    return ok ? 0 : -1;
}

void vkb_codefile_line(struct vkb_codefile *f, unsigned dev, const char *when)
{
    if (!f) return;
    pthread_mutex_lock(&f->lk);
    struct stat st;
    long long sz = fstat(f->fd, &st) == 0 ? (long long)st.st_size : -1;
    if (!f->free_seen) { /* no append decided this session (every code found): the storage now */
        struct statvfs sv;
        f->free_seen = f->test_free ? f->test_free : fstatvfs(f->fd, &sv) == 0 ? (uint64_t)sv.f_bavail * sv.f_frsize : 0;
        f->cap_seen = cf_room(f->free_seen, f->end, f->limit, &f->rule_seen);
    }
    VKB_INFO("code file, device %u: %s: %llu records (%.1f MB) at open, +%llu appended (%.1f MB written), %llu found, %llu read back "
             "(%.2f MB), %llu bad, %llu kept in RAM, torn tail %llu bytes cut; file %.1f MB, limits: room %llu MB (set by %s; %llu MB free), "
             "per file %llu MB (%s)",
             dev, f->path, (unsigned long long)f->open_records, f->open_bytes / 1048576.0, (unsigned long long)f->appended,
             f->app_bytes / 1048576.0, (unsigned long long)f->found, (unsigned long long)f->readback, f->rb_bytes / 1048576.0,
             (unsigned long long)f->bad, (unsigned long long)f->ram, (unsigned long long)f->torn, sz / 1048576.0,
             (unsigned long long)(f->cap_seen >> 20), f->rule_seen ? f->rule_seen : "-", (unsigned long long)(f->free_seen >> 20),
             (unsigned long long)(f->limit >> 20), when);
    pthread_mutex_unlock(&f->lk);
}
