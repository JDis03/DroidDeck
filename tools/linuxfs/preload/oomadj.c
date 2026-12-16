#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Android's activity manager owns every score; Steam's launch wrapper runs each game (and its install scripts) with
   --oom-score-adjust 900, which Android's lmkd reads as CACHED_APP_MIN_ADJ: the game and its helpers become the first thing a
   memory killer takes (on Linux 6.1 the raise also becomes the process's permanent minimum). An app's processes cannot go below
   the score they inherit, so the only writes that succeed from in here are raises.
   dd_oom_adj_redirect sends every write-open of a score file to /dev/null. The open hooks go through dd_oomadj_path, which does
   that only with DD_OOM_ADJ set (the app sets DD_OOM_ADJ=1 for every session; DD_OOM_ADJ=0 in droiddeck-env turns it off).
   v0.5.4.2 shipped the same drop; v0.5.5 lost it (Mad Max, player logs). Upstream DroidDeck 0.7.0 added the same drop
   (dd_oom_adj_redirect); both names live here so there is one copy. */

static int enabled(void) {
  static int state = -1;
  if (state < 0) {
    const char *value = getenv("DD_OOM_ADJ");
    state = value && *value && strcmp(value, "0") ? 1 : 0;
  }
  return state;
}

static int all_digits(const char *s, size_t n) {
  if (!n) return 0;
  for (size_t i = 0; i < n; i++)
    if (s[i] < '0' || s[i] > '9') return 0;
  return 1;
}

/* /proc/{self,thread-self,<pid>}[/task/<tid>]/{oom_score_adj,oom_adj} */
static int score_file(const char *path) {
  if (path == NULL || strncmp(path, "/proc/", 6)) return 0;
  const char *p = path + 6;
  size_t len = strcspn(p, "/");
  if (!(len == 4 && !strncmp(p, "self", 4)) && !(len == 11 && !strncmp(p, "thread-self", 11)) && !all_digits(p, len)) return 0;
  p += len;
  if (!strncmp(p, "/task/", 6)) {
    p += 6;
    len = strcspn(p, "/");
    if (!all_digits(p, len)) return 0;
    p += len;
  }
  return !strcmp(p, "/oom_score_adj") || !strcmp(p, "/oom_adj");
}

static void say_once(void) {
  static int said;
  if (__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) return;
  static const char text[] = "droiddeck: an oom_score_adj raise was dropped (Steam asks for 900, which Android treats as a cached app): "
                             "the write to oom_score_adj was dropped and the process keeps the app's score\n";
  int saved = errno;
  ssize_t ignored = write(STDERR_FILENO, text, sizeof text - 1);
  (void)ignored;
  errno = saved;
}

__attribute__((visibility("hidden"))) const char *dd_oom_adj_redirect(const char *path, int writing);
__attribute__((visibility("hidden"))) const char *dd_oom_adj_redirect(const char *path, int writing) {
  if (!writing || !score_file(path)) return path;
  say_once();
  return "/dev/null";
}

__attribute__((visibility("hidden"))) const char *dd_oomadj_path(const char *path, int writable);
__attribute__((visibility("hidden"))) const char *dd_oomadj_path(const char *path, int writable) {
  if (!writable || !path || path[0] != '/' || !enabled()) return path;
  return dd_oom_adj_redirect(path, writable);
}
