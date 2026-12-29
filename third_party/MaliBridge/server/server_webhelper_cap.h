/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * When Steam's web helper is ended for the GPU memory it holds (server_clientwatch.c cap_sample; pure, tests/whcap_unit.c).
 *
 * Its GPU memory grows by itself in some sessions (Chromium keeps empty 2 MB blocks), up to 8.5 GB in player logs; Steam starts a new
 * helper in ~2 s and the old one's memory goes with it. The growth is not explained and not stopped here.
 *   GAME   a game runs and the helper holds cap_mb or more: below 11,000 MB of RAM, or with VKBRIDGE_WEBHELPER_CAP_MB set, whatever is
 *          free; on bigger phones only with less than 1,500 MB free (with much free the memory often came down by itself)
 *   HUGE   11,000 MB of RAM and more, no game needed, whatever is free: 3,000 MB or more in four samples in a row, 2 s apart (player logs,
 *          lines 5 to 10 s apart: two in a row in 20 sessions, in one of them it came down by itself within a minute)
 * Less without a game while memory is short (1,500 MB, under 1,000 MB free) added one session of 3,475 and can take Steam's screen away: left out.
 * Once per server: growing again to gigabytes after falling was not seen in player logs (6 of 78 passed 1,500 MB again, none 1,906 MB). */
#ifndef VKB_SERVER_WEBHELPER_CAP_H
#define VKB_SERVER_WEBHELPER_CAP_H
#include <stdint.h>

#define WHCAP_SMALL_RAM_MB 11000 /* 4, 6, 8 GB phones; 12 GB ones report 11,200 to 11,650 MB */
#define WHCAP_MB 700
#define WHCAP_GAME_FREE_MB 1500
#define WHCAP_HUGE_MB 3000
#define WHCAP_HUGE_SAMPLES 4

enum { WHCAP_NO, WHCAP_GAME, WHCAP_HUGE };

typedef struct whcap {
    int cap_mb;    /* GAME's limit; 0: off, both rules */
    int set;       /* VKBRIDGE_WEBHELPER_CAP_MB is set: GAME alone, whatever the RAM and the free memory */
    int64_t ram_mb;
    int div;       /* 1; host tests divide every limit of a helper's memory */
    int huge_pid;  /* the helper that held HUGE in the sample before */
    int huge_n;    /* in how many samples in a row */
    int done;      /* ended one already */
} whcap;

/* One helper in one sample: which rule ends it, or WHCAP_NO. free_mb < 0: unknown. The caller sets done once it ended one. */
static inline int whcap_judge(whcap *c, int pid, int64_t mb, int game, int64_t free_mb)
{
    if (!c->cap_mb || c->done) return WHCAP_NO;
    const int small = c->ram_mb < WHCAP_SMALL_RAM_MB, div = c->div > 0 ? c->div : 1;
    if (game && mb >= c->cap_mb && (c->set || small || (free_mb >= 0 && free_mb < WHCAP_GAME_FREE_MB))) return WHCAP_GAME;
    if (c->set || small) return WHCAP_NO;
    if (mb >= WHCAP_HUGE_MB / div) {
        c->huge_n = c->huge_pid == pid ? c->huge_n + 1 : 1;
        c->huge_pid = pid;
        if (c->huge_n >= WHCAP_HUGE_SAMPLES) return WHCAP_HUGE;
    } else if (c->huge_pid == pid) c->huge_pid = 0;
    return WHCAP_NO;
}
#endif
