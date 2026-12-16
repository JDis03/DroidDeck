/* Buffer-release bookkeeping for the diagnostics: every wl_buffer.release the
 * compositor sends goes through here with the place that sent it, so a release a client cannot match to an
 * attach is named with its context. Nested gamescope logs "Compositor released us but we were not acquired.
 * Oh no." for exactly that (105 of 258 player sessions, 11-06), with nothing to say which release it was.
 * Two cases are counted and logged (rate-limited):
 *   - a release of a buffer with no attach since its previous release (a second release);
 *   - a paced release sent while the buffer is the surface's current one again (re-attached while its
 *     release waited): the client gets it back while the compositor still shows it.
 * Read-only: it never changes what is sent or when. The compositor's event loop is its only caller (no lock).
 * Pure C without Wayland types, so tools/tests/test_buffer_release.py builds it on the host. */
#ifndef DROIDDECK_BUFFER_RELEASE_H
#define DROIDDECK_BUFFER_RELEASE_H
#include <stddef.h>
#include <stdint.h>

enum brel_site {
    BREL_PACED_TIMER,      /* the paced release's timer (release_buffer -> on_release_timer) */
    BREL_UNPACED,          /* release_buffer without pacing (no limit, no timer) */
    BREL_PACE_NOMEM,       /* release_buffer could not queue it */
    BREL_DROP_DMABUF,      /* drop_dmabuf, unpaced */
    BREL_SHM_COPIED,       /* take_shm: copied at commit */
    BREL_PIXEL_COPIED,     /* take_pixel */
    BREL_CURSOR,           /* a cursor surface's buffer, read at commit */
    BREL_CURSOR_SET,       /* set_cursor took the idle buffer */
    BREL_IDLE_TOO_BIG,     /* a role-less surface's buffer not kept */
    BREL_IDLE_DROPPED,     /* a role-less surface's kept buffer replaced */
    BREL_UNKNOWN_BUFFER,   /* a buffer of no kind the compositor reads */
    BREL_OTHER,            /* any other place (droiddeck_release_buffer callers: the zero-copy layer) */
    BREL_STATE_REPLACED,   /* a commit waiting for its GPU write replaced by a newer one before it applied */
    BREL_SITES
};

enum { BREL_OK = 0, BREL_SECOND = 1, BREL_STILL_SHOWN = 2 };

const char *brel_site_name(int site);
/* A commit attached buf (now: CLOCK_MONOTONIC ns). */
void brel_attached(const void *buf, int64_t now);
/* The same, on a surface of a known kind: main_window = the toplevel (not a subsurface); id = its wl_buffer id; frame_ns =
 * one refresh. A buffer released within frame_ns before this attach to the main window is counted (gamescope's nested
 * backend moves a frame's buffer from a subsurface plane to its toplevel in one frame: a release in between is the
 * early release behind "Compositor released us but we were not acquired"), for brel_take_summary's line. */
void brel_attached_on(const void *buf, unsigned id, int main_window, int64_t now, int64_t frame_ns);
/* The count alone (the compositor calls it right before brel_attached). */
void brel_note_reattach(const void *buf, unsigned id, int main_window, int64_t now, int64_t frame_ns);
/* A release of buf is being sent from site; still_shown: it is its surface's current buffer again. Returns
 * BREL_OK, BREL_SECOND (*prev_site / *ago_ns: the release before and how long ago) or BREL_STILL_SHOWN. */
int brel_release(const void *buf, int site, int still_shown, int64_t now, int *prev_site, int64_t *ago_ns);
/* The buffer is gone (its resource destroyed): forgotten. */
void brel_forget(const void *buf);
/* "buffer releases, last 10 s: ..." when any second release or release while shown happened since the last
 * call (then 1), else 0; the counts start again either way. */
int brel_take_summary(char *out, size_t cap);
/* For the per-event lines: 1 while fewer than the session's limit have been written. */
int brel_line_allowed(void);

#endif
