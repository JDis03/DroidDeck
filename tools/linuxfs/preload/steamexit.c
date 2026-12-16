/* The Steam client's crash at its exit: where it is.
 *
 * Valve's arm64 Steam client ends in "free(): invalid size" / "free(): invalid pointer" / "corrupted double-linked
 * list" (rc 134) or a segmentation fault (rc 139) right after its own "[...] Shutdown" line, on the app's Stop
 * (a player log, a player log, a player log and 30+ other uploads since v0.4.0, on Mali and on Adreno/Turnip alike, a player log).
 * Its crash handler writes nothing ("Failed writing minidump") and Android's crash buffer never sees it, so no log
 * says which library frees the bad pointer. Here, in the Steam client only (steamrtarm64/steam or steamrt64/steam,
 * not its -shutdown / steam:// helper calls):
 *   - when the client starts to exit (exit(), or the atexit handler registered at its start when main returns):
 *     one line with the caller of exit() and the threads still running (names and counts);
 *   - a crash signal (SIGSEGV, SIGABRT, SIGBUS), at its exit or before: one line with the signal,
 *     the thread, the fault address, then the frames as library+offset (the frame-pointer chain from the signal's
 *     context, then return addresses found on the stack, marked as a scan). Offsets are file offsets: they resolve
 *     against the same library build offline.
 * The crash lines use only open/read/write, process_vm_readv() and a map table in memory mapped when the handler
 * was installed (no malloc, no locks: the heap is the thing that is broken). The signal then goes on to the handler that was there
 * before (Steam's own) or to the default action, so the exit status is the same as without this.
 * Lines go to stderr (session.log). DD_STEAM_EXIT_DIAG=0 turns it off. */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#define SE_MAPS_BYTES (512 * 1024)
#define SE_MAX_MAPS 4096
#define SE_FP_FRAMES 32
#define SE_SCAN_BYTES 8192
#define SE_SCAN_HITS 24

struct se_map { uintptr_t start, end, offset; const char *name; };

static int se_on;
static int se_armed;
static int se_printed;
static pid_t se_exit_tid;
static char *se_maps_text;
static struct se_map *se_maps;
static int se_nmaps;
/* not SIGILL: libddsession's LSE atomics emulation (lse_atomics.c) owns it on CPUs without atomics */
static const int se_signals[] = { SIGSEGV, SIGABRT, SIGBUS };
#define SE_NSIG (int)(sizeof(se_signals) / sizeof(se_signals[0]))
static struct sigaction se_old[SE_NSIG];
static int se_installed[SE_NSIG];

/* Whether this process is the Steam client, from /proc/self/cmdline. Exposed (hidden) for the host test. */
__attribute__((visibility("hidden"))) int dd_steamexit_is_client(const char *cmdline, size_t len) {
  if (!cmdline || !len) return 0;
  const char *argv0 = cmdline;
  const char *base = strrchr(argv0, '/');
  base = base ? base + 1 : argv0;
  if (strcmp(base, "steam")) return 0;
  if (!strstr(argv0, "/steamrtarm64/") && !strstr(argv0, "/steamrt64/")) return 0;
  for (size_t i = strlen(argv0) + 1; i < len;) {
    const char *arg = cmdline + i;
    if (!strcmp(arg, "-shutdown") || !strncmp(arg, "steam://", 8) || !strcmp(arg, "-child-update-ui")) return 0;
    i += strlen(arg) + 1;
  }
  return 1;
}

/* ---- async-signal-safe output ---- */
struct se_buf { char b[512]; size_t n; };
static void se_s(struct se_buf *o, const char *s) { while (s && *s && o->n < sizeof(o->b) - 1) o->b[o->n++] = *s++; }
static void se_u(struct se_buf *o, unsigned long v, int base) {
  char t[24];
  int i = 0;
  do { t[i++] = "0123456789abcdef"[v % (unsigned)base]; v /= (unsigned)base; } while (v && i < (int)sizeof(t));
  if (base == 16) se_s(o, "0x");
  while (i && o->n < sizeof(o->b) - 1) o->b[o->n++] = t[--i];
}
static void se_d(struct se_buf *o, long v) { if (v < 0) { se_s(o, "-"); v = -v; } se_u(o, (unsigned long)v, 10); }
static void se_flush(struct se_buf *o) {
  o->b[o->n++] = '\n';
  size_t off = 0;
  while (off < o->n) {
    ssize_t w = write(2, o->b + off, o->n - off);
    if (w <= 0) break;
    off += (size_t)w;
  }
  o->n = 0;
}

static const char *se_sig_name(int sig) {
  switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGABRT: return "SIGABRT";
    case SIGBUS: return "SIGBUS";
  }
  return "?";
}

/* ---- the executable mappings, read when the handler is installed ---- */
static void se_read_maps(void) {
  if (!se_maps_text) {
    void *p = mmap(NULL, SE_MAPS_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *q = mmap(NULL, SE_MAX_MAPS * sizeof(struct se_map), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || q == MAP_FAILED) {
      if (p != MAP_FAILED) munmap(p, SE_MAPS_BYTES);
      if (q != MAP_FAILED) munmap(q, SE_MAX_MAPS * sizeof(struct se_map));
      return;
    }
    se_maps_text = p;
    se_maps = q;
  }
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  size_t n = 0;
  for (;;) {
    ssize_t r = read(fd, se_maps_text + n, SE_MAPS_BYTES - 1 - n);
    if (r <= 0) break;
    n += (size_t)r;
    if (n >= SE_MAPS_BYTES - 1) break;
  }
  close(fd);
  se_maps_text[n] = 0;
  int count = 0;
  for (char *line = se_maps_text; line && *line && count < SE_MAX_MAPS;) {
    char *next = strchr(line, '\n');
    if (next) *next++ = 0;
    unsigned long start, end, offset;
    char perms[8];
    int name_at = 0;
    if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %n", &start, &end, perms, &offset, &name_at) >= 4 && perms[2] == 'x') {
      se_maps[count].start = start;
      se_maps[count].end = end;
      se_maps[count].offset = offset;
      se_maps[count].name = name_at > 0 && line[name_at] ? line + name_at : "[anonymous]";
      count++;
    }
    line = next;
  }
  se_nmaps = count;
}

static const struct se_map *se_find(uintptr_t pc) {
  for (int i = 0; i < se_nmaps; i++)
    if (pc >= se_maps[i].start && pc < se_maps[i].end) return &se_maps[i];
  return NULL;
}

static void se_where(struct se_buf *o, uintptr_t pc) {
  const struct se_map *m = se_find(pc);
  if (!m) { se_u(o, pc, 16); se_s(o, " (not in a mapped library)"); return; }
  const char *base = strrchr(m->name, '/');
  se_s(o, base ? base + 1 : m->name);
  se_s(o, "+");
  se_u(o, pc - m->start + m->offset, 16);
}

/* A read that cannot fault: process_vm_readv on ourselves; where that call is missing or refused (qemu-user, a seccomp
 * filter), a plain copy of pages mincore() says are mapped */
static int se_peek(uintptr_t at, void *out, size_t n) {
  struct iovec local = { out, n }, remote = { (void *)at, n };
  ssize_t r = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
  if (r == (ssize_t)n) return 1;
  if (r >= 0 || (errno != ENOSYS && errno != EPERM)) return 0;
  long page = sysconf(_SC_PAGESIZE);
  if (page <= 0) return 0;
  unsigned char vec;
  for (uintptr_t p = at & ~(uintptr_t)(page - 1); p < at + n; p += (uintptr_t)page)
    if (mincore((void *)p, (size_t)page, &vec) != 0) return 0;
  memcpy(out, (const void *)at, n);
  return 1;
}

/* ---- the crash handler ---- */
static void se_context(void *uc_v, uintptr_t *pc, uintptr_t *fp, uintptr_t *sp, uintptr_t *lr) {
  ucontext_t *uc = uc_v;
  *pc = *fp = *sp = *lr = 0;
  if (!uc) return;
#if defined(__aarch64__)
  *pc = uc->uc_mcontext.pc;
  *fp = uc->uc_mcontext.regs[29];
  *lr = uc->uc_mcontext.regs[30];
  *sp = uc->uc_mcontext.sp;
#elif defined(__x86_64__)
  *pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
  *fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
  *sp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
#endif
}

static void se_frames(void *uc) {
  struct se_buf o = { .n = 0 };
  uintptr_t pc, fp, sp, lr;
  se_context(uc, &pc, &fp, &sp, &lr);
  int k = 0;
  if (pc) { se_s(&o, "droiddeck:   #0 "); se_where(&o, pc); se_s(&o, " (pc)"); se_flush(&o); k++; }
  if (lr) { se_s(&o, "droiddeck:   #1 "); se_where(&o, lr); se_s(&o, " (lr)"); se_flush(&o); k++; }
  /* the frame-pointer chain: {previous fp, return address} at fp, on both arm64 and x86-64 */
  for (int i = 0; i < SE_FP_FRAMES && fp && !(fp & 7); i++) {
    uintptr_t rec[2];
    if (!se_peek(fp, rec, sizeof(rec)) || !rec[1]) break;
    se_s(&o, "droiddeck:   #");
    se_d(&o, k++);
    se_s(&o, " ");
    se_where(&o, rec[1]);
    se_flush(&o);
    if (rec[0] <= fp) break;
    fp = rec[0];
  }
  /* return addresses on the stack, for code built without frame pointers (may include stale values) */
  if (!sp) return;
  static uintptr_t words[SE_SCAN_BYTES / sizeof(uintptr_t)];
  size_t got = SE_SCAN_BYTES;
  while (got >= 256 && !se_peek(sp, words, got)) got /= 2;
  if (got < 256) return;
  int hits = 0;
  for (size_t i = 0; i < got / sizeof(uintptr_t) && hits < SE_SCAN_HITS; i++) {
    const struct se_map *m = se_find(words[i]);
    if (!m || !strcmp(m->name, "[anonymous]") || m->name[0] == '[') continue;
    se_s(&o, "droiddeck:   scan sp+");
    se_u(&o, i * sizeof(uintptr_t), 16);
    se_s(&o, " ");
    se_where(&o, words[i]);
    se_flush(&o);
    hits++;
  }
}

static void se_handler(int sig, siginfo_t *info, void *uc) {
  int saved = errno;
  int idx = -1;
  for (int i = 0; i < SE_NSIG; i++) if (se_signals[i] == sig) idx = i;
  if (__atomic_exchange_n(&se_printed, 1, __ATOMIC_ACQ_REL)) {
    /* a second crash, or the handler we passed it to handed it back: the default action, same signal */
    signal(sig, SIG_DFL);
    raise(sig);
    errno = saved;
    return;
  }
  pid_t tid = (pid_t)syscall(SYS_gettid);
  struct se_buf o = { .n = 0 };
  char comm[32] = "?";
  int cfd = open("/proc/thread-self/comm", O_RDONLY | O_CLOEXEC);
  if (cfd >= 0) {
    ssize_t r = read(cfd, comm, sizeof(comm) - 1);
    close(cfd);
    if (r > 0) { comm[r] = 0; char *nl = strchr(comm, '\n'); if (nl) *nl = 0; }
  }
  se_s(&o, "droiddeck: steam client ");
  se_d(&o, getpid());
  se_s(&o, ": ");
  se_s(&o, se_sig_name(sig));
  se_s(&o, se_armed ? " during its exit" : " while running");
  se_s(&o, ", thread ");
  se_d(&o, tid);
  se_s(&o, " (");
  se_s(&o, comm);
  se_s(&o, se_armed && tid == se_exit_tid ? ", the exiting thread)" : se_armed ? ", not the exiting thread)" : ")");
  se_s(&o, ", code ");
  se_d(&o, info ? info->si_code : 0);
  if (info && info->si_code > 0 && sig != SIGABRT) { se_s(&o, ", address "); se_u(&o, (uintptr_t)info->si_addr, 16); }
  se_s(&o, "; frames (library+file offset):");
  se_flush(&o);
  se_read_maps(); /* again: libraries loaded or unloaded since the handler went in */
  se_frames(uc);
  /* on to what was there before (Steam's handler or the default); a signal sent by abort()/raise() is sent again so it
   * reaches that handler when this one returns, a fault happens again at the same instruction */
  if (idx >= 0 && se_installed[idx]) sigaction(sig, &se_old[idx], NULL);
  else signal(sig, SIG_DFL);
  if (!info || info->si_code <= 0) raise(sig);
  errno = saved;
}

static void se_install(void) {
  se_read_maps();
  static char *alt;
  if (!alt) {
    void *p = mmap(NULL, 64 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
      alt = p;
      stack_t st = { .ss_sp = alt, .ss_size = 64 * 1024, .ss_flags = 0 };
      sigaltstack(&st, NULL);
    }
  }
  for (int i = 0; i < SE_NSIG; i++) {
    struct sigaction now;
    if (sigaction(se_signals[i], NULL, &now) == 0 && (now.sa_flags & SA_SIGINFO) && now.sa_sigaction == se_handler) continue;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = se_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(se_signals[i], &sa, &se_old[i]) == 0) se_installed[i] = 1;
    else fprintf(stderr, "droiddeck: steam client %d: could not watch %s for its exit diagnostics (%s)\n", (int)getpid(),
                 se_sig_name(se_signals[i]), strerror(errno));
  }
}

/* The threads still running, as "name xN, ..."; formatted into out (exposed, hidden, for the host test) */
__attribute__((visibility("hidden"))) int dd_steamexit_threads(char *out, size_t size) {
  struct { char name[20]; int n; } names[16];
  int distinct = 0, total = 0, other = 0;
  DIR *d = opendir("/proc/self/task");
  if (!d) return snprintf(out, size, "threads unknown (%s)", strerror(errno));
  struct dirent *e;
  while ((e = readdir(d))) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    total++;
    char path[300], name[20] = "?";
    snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      ssize_t r = read(fd, name, sizeof(name) - 1);
      close(fd);
      if (r > 0) { name[r] = 0; char *nl = strchr(name, '\n'); if (nl) *nl = 0; }
    }
    int j = 0;
    while (j < distinct && strcmp(names[j].name, name)) j++;
    if (j < distinct) names[j].n++;
    else if (distinct < 16) { snprintf(names[distinct].name, sizeof(names[distinct].name), "%s", name); names[distinct++].n = 1; }
    else other++;
  }
  closedir(d);
  int m = snprintf(out, size, "%d thread(s) still running:", total);
  for (int j = 0; j < distinct && m > 0 && (size_t)m < size; j++)
    m += snprintf(out + m, size - (size_t)m, "%s %s x%d", j ? "," : "", names[j].name, names[j].n);
  if (other && m > 0 && (size_t)m < size) m += snprintf(out + m, size - (size_t)m, ", %d more", other);
  return m;
}

/* The client starts to exit: one line, and the crash handler goes in front of Steam's (called from gpuexit.c's exit()
 * and from the atexit handler below; once) */
__attribute__((visibility("hidden"))) void dd_steamexit_arm(const char *how, int status, const void *caller) {
  if (!se_on || __atomic_exchange_n(&se_armed, 1, __ATOMIC_ACQ_REL)) return;
  se_exit_tid = (pid_t)syscall(SYS_gettid);
  char where[256] = "";
  Dl_info info;
  memset(&info, 0, sizeof(info));
  if (caller && dladdr(caller, &info) && info.dli_fname) {
    const char *lib = strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname;
    snprintf(where, sizeof(where), " called from %s+0x%lx%s%s%s", lib, (unsigned long)((const char *)caller - (const char *)info.dli_fbase),
             info.dli_sname ? " (" : "", info.dli_sname ? info.dli_sname : "", info.dli_sname ? ")" : "");
  }
  char threads[400];
  dd_steamexit_threads(threads, sizeof(threads));
  if (status >= 0) fprintf(stderr, "droiddeck: steam client %d is exiting: %s(%d)%s; %s\n", (int)getpid(), how, status, where, threads);
  else fprintf(stderr, "droiddeck: steam client %d is exiting: %s%s; %s\n", (int)getpid(), how, where, threads);
  fflush(stderr);
  se_install();
}

static void se_atexit(void) { dd_steamexit_arm("its exit handlers (main returned or exit() was called elsewhere)", -1, NULL); }

__attribute__((constructor)) static void se_init(void) {
  const char *off = getenv("DD_STEAM_EXIT_DIAG");
  if (off && !strcmp(off, "0")) return;
  char buf[8192];
  int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return;
  buf[n] = 0;
  if (!dd_steamexit_is_client(buf, (size_t)n)) return;
  se_on = 1;
  atexit(se_atexit);
  se_install();
}
