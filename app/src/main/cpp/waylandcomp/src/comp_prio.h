#ifndef COMP_PRIO_H
#define COMP_PRIO_H
/* The compositor queue's global priority, learned per device (no GPU or Android needed, so
 * the host harness checks it).
 * Why: behind a GPU-bound game the blit of every real frame waits at normal priority; on a Mali-G925 tablet
 * it waited 94-139 ms and a third of the game's frames never reached the screen, and HIGH removed that at no fps cost
 * (test lab: fence wait max 3-5 ms, game fps +0.1%). On a Mali-G57 that never stalls HIGH cost 1.1% fps, so HIGH is
 * only asked where this device was seen stalling (or on a G925-class GPU before anything is known).
 * The priority is fixed when the compositor's device is made (once per app process), so a stall seen now acts at the
 * next app start. */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A fence wait longer than this counts as long. Healthy windows: max p50 8.6 ms (player corpus, 6287 windows). */
#define CPR_LONG_WAIT_NS 25000000LL
/* A 10 s window with at least this many long waits ... */
#define CPR_LONG_WAITS_PER_WINDOW 3
/* ... AND at least this share (percent) of its game frames lost (replaced before drawing or not drawn) is a stalled
 * window. Long waits alone are not enough: a G720 at ~61 fps had 5-7 waits over 25 ms in a window with 1-3% lost and
 * no felt stall (a Mali-G720 tablet), and HIGH then cost it 1.5% fps. Stalled G925 windows lose 3-61% (test lab). */
#define CPR_LOST_PCT 3
/* ... and a session with this many stalled windows is STALLED. */
#define CPR_STALL_WINDOWS 3
/* A session is CLEAN only after this many 10 s windows of play (>= CPR_PLAY_FRAMES game frames each) without
 * the stall, so menus and short starts say nothing. */
#define CPR_CLEAN_PLAY_WINDOWS 6
#define CPR_PLAY_FRAMES 50

enum { CPR_NONE = 0, CPR_CLEAN = 1, CPR_STALLED = 2 };

struct cpr_record {
    char gpu[128];
    char driver[128];
    unsigned normal_clean, normal_stalled, high_clean, high_stalled;
};

/* "key=value" lines. 0 when it is a whole record, -2 when it is a whole record of another format version (version 1
 * counted stalls on long waits alone), -1 otherwise (then *r is empty). */
int cpr_record_parse(const char *text, struct cpr_record *r);
/* The text of a record, or -1 when it does not fit. */
int cpr_record_format(const struct cpr_record *r, char *out, size_t n);

enum { CPR_LOAD_OK = 0, CPR_LOAD_MISSING, CPR_LOAD_CORRUPT, CPR_LOAD_OTHER_DRIVER, CPR_LOAD_OLD_FORMAT };
/* Always leaves *r a usable record for this gpu and driver: the file's when it is OK, else an empty one
 * (missing, damaged, made under another GPU or driver: a driver update starts over, or made by another record
 * format: its verdicts came from another rule). */
int cpr_record_load(const char *path, const char *gpu, const char *driver, struct cpr_record *r);
/* Written to a temporary file and renamed into place. 0 on success. */
int cpr_record_save(const char *path, const struct cpr_record *r);
const char *cpr_load_name(int load);

/* GPUs measured to stall often and to get HIGH for free (G925: 25-38% of player sessions stalled). */
int cpr_gpu_seeded(const char *gpu);

/* Whether the compositor's queue asks for HIGH global priority, and why (`reason`, may be NULL).
 * debug.droiddeck.comp_prio "0" or "1" forces it (tests). Else the record (NULL = none; another GPU/driver's = none):
 *   HIGH sessions stalled more often than not -> NORMAL (HIGH did not help here);
 *   any NORMAL session stalled -> HIGH;
 *   no NORMAL session known and a seeded GPU -> HIGH;
 *   else NORMAL (today's behaviour). */
int cpr_wants_high(const char *prop, const struct cpr_record *rec, const char *gpu, const char *driver, char *reason,
                   size_t reason_n);

/* The device extension that gives the queue HIGH global priority: none unless `want_high` and the driver lists one of the
 * two (KHR is the promoted EXT; both share the create-info struct and its values). */
enum { CPR_PRIO_NONE = 0, CPR_PRIO_KHR = 1, CPR_PRIO_EXT = 2 };
int cpr_priority_ext(int want_high, int has_khr, int has_ext);
const char *cpr_priority_ext_name(int which);

/* One session's verdict from the 10 s windows. */
struct cpr_session {
    int high;
    int verdict;
    unsigned stalled_windows, play_windows;
};
void cpr_session_start(struct cpr_session *s, int high);
/* 1 when this window changed the verdict (NONE -> CLEAN, NONE/CLEAN -> STALLED). `lost_frames` = game frames of the
 * window that never reached the screen (replaced before drawing + not drawn). */
int cpr_session_window(struct cpr_session *s, unsigned long_waits, unsigned game_frames, unsigned lost_frames);
/* Moves the session's count in the record from `old_verdict` to `new_verdict`. */
void cpr_record_count(struct cpr_record *r, int high, int old_verdict, int new_verdict);
const char *cpr_verdict_name(int verdict);

#ifdef __cplusplus
}
#endif
#endif
