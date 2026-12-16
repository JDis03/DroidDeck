/* Host harness for comp_prio.c (the compositor queue's priority learned per device), driven by test_comp_prio.py.
 * Each case prints PASS or FAIL <why>. */
#include "comp_prio.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>

static int failed;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failed = 1; return; } } while (0)

static char dir[256];

static int leftovers(void) {
    DIR *d = opendir(dir);
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d)))
        if (strstr(e->d_name, ".tmp")) n++;
    if (d) closedir(d);
    return n;
}

static void case_priority(void) {
    /* No HIGH wanted: no extension, whatever the driver lists. */
    CHECK(cpr_priority_ext(0, 1, 1) == CPR_PRIO_NONE);
    /* HIGH wanted: the KHR name first, the EXT one on older drivers, none when the driver has neither. */
    CHECK(cpr_priority_ext(1, 1, 1) == CPR_PRIO_KHR);
    CHECK(cpr_priority_ext(1, 0, 1) == CPR_PRIO_EXT);
    CHECK(cpr_priority_ext(1, 0, 0) == CPR_PRIO_NONE);
    CHECK(strcmp(cpr_priority_ext_name(CPR_PRIO_KHR), "VK_KHR_global_priority") == 0);
    CHECK(strcmp(cpr_priority_ext_name(CPR_PRIO_EXT), "VK_EXT_global_priority") == 0);
    CHECK(cpr_priority_ext_name(CPR_PRIO_NONE) == NULL);
}

/* ---- the compositor's priority learned per device (comp_prio.c) ---- */

#define G925 "Mali-G925-Immortalis MC12"
#define G57 "Mali-G57 MC2"
#define G720 "Mali-G720-Immortalis MC12"

static struct cpr_record rec(const char *gpu, const char *driver, unsigned nc, unsigned ns, unsigned hc, unsigned hs) {
    struct cpr_record r;
    memset(&r, 0, sizeof(r));
    snprintf(r.gpu, sizeof(r.gpu), "%s", gpu);
    snprintf(r.driver, sizeof(r.driver), "%s", driver);
    r.normal_clean = nc; r.normal_stalled = ns; r.high_clean = hc; r.high_stalled = hs;
    return r;
}

static void case_comp_decision(void) {
    char why[160];
    struct cpr_record r;
    /* Nothing known: G925 class starts HIGH (measured free, stalls in 25-38% of player sessions); others NORMAL as today. */
    CHECK(cpr_gpu_seeded(G925) && !cpr_gpu_seeded(G57) && !cpr_gpu_seeded(G720) && !cpr_gpu_seeded("PowerVR D-Series DXT-48-1536")
          && !cpr_gpu_seeded(NULL) && !cpr_gpu_seeded(""));
    CHECK(cpr_wants_high(NULL, NULL, G925, "D1", why, sizeof(why)) == 1);
    CHECK(strstr(why, "G925"));
    CHECK(cpr_wants_high(NULL, NULL, G57, "D1", why, sizeof(why)) == 0);
    CHECK(strstr(why, "no stall recorded"));
    CHECK(cpr_wants_high("", NULL, G720, "D1", why, sizeof(why)) == 0);
    CHECK(cpr_wants_high(NULL, NULL, NULL, NULL, why, sizeof(why)) == 0);
    /* A NORMAL session stalled on this GPU and driver: HIGH, on any GPU. */
    r = rec(G720, "D1", 4, 1, 0, 0);
    CHECK(cpr_wants_high(NULL, &r, G720, "D1", why, sizeof(why)) == 1);
    CHECK(strstr(why, "stalled"));
    /* ... but not when that record is another driver's: a driver update starts over. */
    CHECK(cpr_wants_high(NULL, &r, G720, "D2", why, sizeof(why)) == 0);
    r = rec(G925, "D1", 0, 0, 0, 3);
    CHECK(cpr_wants_high(NULL, &r, G925, "D2", why, sizeof(why)) == 1);   /* fresh record -> the seed again */
    /* Clean NORMAL sessions only: NORMAL, also on a G925 (one that never stalled). */
    r = rec(G57, "D1", 7, 0, 0, 0);
    CHECK(cpr_wants_high(NULL, &r, G57, "D1", why, sizeof(why)) == 0);
    r = rec(G925, "D1", 2, 0, 0, 0);
    CHECK(cpr_wants_high(NULL, &r, G925, "D1", why, sizeof(why)) == 0);
    /* Clean HIGH sessions keep HIGH (no NORMAL probe sessions). */
    r = rec(G925, "D1", 0, 0, 12, 0);
    CHECK(cpr_wants_high(NULL, &r, G925, "D1", why, sizeof(why)) == 1);
    r = rec(G720, "D1", 3, 1, 12, 1);
    CHECK(cpr_wants_high(NULL, &r, G720, "D1", why, sizeof(why)) == 1);
    /* HIGH did not help (its sessions stalled more often than not): back to NORMAL, and it stays there. */
    r = rec(G925, "D1", 0, 0, 0, 1);
    CHECK(cpr_wants_high(NULL, &r, G925, "D1", why, sizeof(why)) == 0);
    CHECK(strstr(why, "did not help"));
    r = rec(G720, "D1", 0, 4, 1, 2);
    CHECK(cpr_wants_high(NULL, &r, G720, "D1", why, sizeof(why)) == 0);
    /* The test switch wins over the record and the seed. */
    r = rec(G925, "D1", 0, 5, 0, 0);
    CHECK(cpr_wants_high("0", &r, G925, "D1", why, sizeof(why)) == 0);
    CHECK(strstr(why, "comp_prio=0"));
    CHECK(cpr_wants_high("0", NULL, G925, "D1", why, sizeof(why)) == 0);
    CHECK(cpr_wants_high("1", NULL, G57, "D1", why, sizeof(why)) == 1);
    CHECK(strstr(why, "comp_prio=1"));
    CHECK(cpr_wants_high("2", NULL, G57, "D1", why, sizeof(why)) == 0);   /* unknown value: as unset */
    CHECK(cpr_wants_high(NULL, NULL, G57, "D1", NULL, 0) == 0);           /* no reason buffer */
}

static void case_comp_record(void) {
    char path[300], text[1024];
    struct cpr_record r, back;
    snprintf(path, sizeof(path), "%s/comp-prio.txt", dir);
    /* No file: an empty record for this GPU and driver. */
    CHECK(cpr_record_load(path, G925, "D1", &r) == CPR_LOAD_MISSING);
    CHECK(!strcmp(r.gpu, G925) && !strcmp(r.driver, "D1") && !r.normal_clean && !r.normal_stalled && !r.high_clean && !r.high_stalled);
    /* Round trip. */
    r = rec(G925, "1234567 system", 3, 1, 7, 0);
    CHECK(cpr_record_format(&r, text, sizeof(text)) > 0);
    CHECK(cpr_record_parse(text, &back) == 0);
    CHECK(!strcmp(back.gpu, G925) && !strcmp(back.driver, "1234567 system"));
    CHECK(back.normal_clean == 3 && back.normal_stalled == 1 && back.high_clean == 7 && back.high_stalled == 0);
    CHECK(cpr_record_save(path, &r) == 0);
    CHECK(leftovers() == 0);
    CHECK(cpr_record_load(path, G925, "1234567 system", &back) == CPR_LOAD_OK);
    CHECK(back.normal_stalled == 1 && back.high_clean == 7);
    /* Another driver (an update): an empty record, the old counts are not used. */
    CHECK(cpr_record_load(path, G925, "1234999 system", &back) == CPR_LOAD_OTHER_DRIVER);
    CHECK(!strcmp(back.driver, "1234999 system") && !back.normal_stalled && !back.high_clean);
    CHECK(cpr_record_load(path, G57, "1234567 system", &back) == CPR_LOAD_OTHER_DRIVER);
    /* Damaged text: refused as a whole. */
    CHECK(cpr_record_parse("garbage", &back) == -1 && !back.gpu[0]);
    CHECK(cpr_record_parse("", &back) == -1);
    CHECK(cpr_record_parse("v=2\ngpu=" G925 "\ndriver=D1\nnormal_clean=1\nnormal_stalled=x\nhigh_clean=0\nhigh_stalled=0\n", &back) == -1);
    CHECK(cpr_record_parse("v=2\ngpu=" G925 "\ndriver=D1\nnormal_clean=1\n", &back) == -1);                     /* cut short */
    CHECK(cpr_record_parse("v=9\ngpu=" G925 "\ndriver=D1\nnormal_clean=1\nnormal_stalled=0\nhigh_clean=0\nhigh_stalled=0\n", &back) == -2);
    CHECK(cpr_record_parse("v=2\ngpu=" G925 "\ndriver=D1\nnormal_clean=1\nnormal_stalled=0\nhigh_clean=0\nhigh_stalled=0\n", &back) == 0);
    CHECK(strstr(text, "v=2\n") == text);   /* the format written now */
    /* A file cut short on disk: CORRUPT, empty record. */
    FILE *f = fopen(path, "w");
    CHECK(f);
    fputs("v=2\ngpu=" G925 "\ndriver=D1\nnormal_cl", f);
    fclose(f);
    CHECK(cpr_record_load(path, G925, "D1", &back) == CPR_LOAD_CORRUPT);
    CHECK(!back.normal_clean && !strcmp(back.gpu, G925));
    CHECK(cpr_wants_high(NULL, &back, G57, "D1", NULL, 0) == 0);
    /* A GPU name with a line break cannot break the file. */
    r = rec("Mali\nnormal_stalled=9", "D1", 0, 0, 0, 0);
    CHECK(cpr_record_format(&r, text, sizeof(text)) > 0);
    CHECK(cpr_record_parse(text, &back) == 0 && back.normal_stalled == 0);
    /* Too small a buffer: -1, never a cut record. */
    r = rec(G925, "D1", 1, 2, 3, 4);
    CHECK(cpr_record_format(&r, text, 20) == -1);
    /* An unwritable place fails cleanly. */
    CHECK(cpr_record_save("/nonexistent-dir/x/comp-prio.txt", &r) != 0);
    CHECK(strcmp(cpr_load_name(CPR_LOAD_CORRUPT), "?") != 0);
}

static void case_comp_verdict(void) {
    struct cpr_session s;
    struct cpr_record r = rec(G925, "D1", 0, 0, 0, 0);
    /* Healthy play: long waits 0,0,1,0,2,0 -> CLEAN once 6 play windows passed, said once. */
    cpr_session_start(&s, 0);
    const unsigned healthy[6] = {0, 0, 1, 0, 2, 0};
    int changes = 0;
    for (int i = 0; i < 6; i++) changes += cpr_session_window(&s, healthy[i], 600, 0);
    CHECK(s.verdict == CPR_CLEAN && changes == 1);
    CHECK(cpr_session_window(&s, 0, 600, 0) == 0);
    /* Menus (few game frames) never make a session CLEAN. */
    cpr_session_start(&s, 0);
    for (int i = 0; i < 20; i++) CHECK(cpr_session_window(&s, 0, 10, 0) == 0);
    CHECK(s.verdict == CPR_NONE);
    /* Stalled play {5,7,6}: STALLED on the third stalled window, before any session end. */
    cpr_session_start(&s, 0);
    CHECK(cpr_session_window(&s, 5, 900, 90) == 0);
    CHECK(cpr_session_window(&s, 7, 900, 90) == 0);
    CHECK(cpr_session_window(&s, 6, 900, 90) == 1 && s.verdict == CPR_STALLED);
    CHECK(cpr_session_window(&s, 9, 900, 90) == 0);   /* said once */
    cpr_record_count(&r, 0, CPR_NONE, CPR_STALLED);
    CHECK(r.normal_stalled == 1 && r.normal_clean == 0);
    CHECK(cpr_wants_high(NULL, &r, G720, "D1", NULL, 0) == 0);   /* another GPU's record */
    /* Windows need not follow each other, and two long waits per window are not enough. */
    cpr_session_start(&s, 0);
    const unsigned spread[8] = {3, 0, 2, 2, 4, 1, 0, 3};
    int at = -1;
    for (int i = 0; i < 8; i++) if (cpr_session_window(&s, spread[i], 900, 90) && s.verdict == CPR_STALLED) at = i;
    CHECK(at == 7);
    /* CLEAN first, STALLED later in the same session: the count moves, not doubles. */
    r = rec(G720, "D1", 0, 0, 0, 0);
    cpr_session_start(&s, 0);
    int v = CPR_NONE;
    for (int i = 0; i < 6; i++) if (cpr_session_window(&s, 0, 900, 0)) { cpr_record_count(&r, 0, v, s.verdict); v = s.verdict; }
    CHECK(r.normal_clean == 1 && r.normal_stalled == 0);
    for (int i = 0; i < 3; i++) if (cpr_session_window(&s, 4, 900, 90)) { cpr_record_count(&r, 0, v, s.verdict); v = s.verdict; }
    CHECK(r.normal_clean == 0 && r.normal_stalled == 1);
    CHECK(cpr_wants_high(NULL, &r, G720, "D1", NULL, 0) == 1);
    /* {6,5,6} under HIGH: HIGH ineffective -> the next start is NORMAL. */
    r = rec(G925, "D1", 0, 0, 0, 0);
    cpr_session_start(&s, 1);
    v = CPR_NONE;
    const unsigned high_bad[3] = {6, 5, 6};
    for (int i = 0; i < 3; i++) if (cpr_session_window(&s, high_bad[i], 900, 90)) { cpr_record_count(&r, 1, v, s.verdict); v = s.verdict; }
    CHECK(s.verdict == CPR_STALLED && r.high_stalled == 1 && r.normal_stalled == 0);
    CHECK(cpr_wants_high(NULL, &r, G925, "D1", NULL, 0) == 0);
    CHECK(!strcmp(cpr_verdict_name(CPR_STALLED), "STALLED") && !strcmp(cpr_verdict_name(CPR_CLEAN), "CLEAN"));
}

static void case_comp_sessions(void) {
    /* Two sessions in one app process on a G720 (NORMAL, nothing known). The device keeps its priority for the whole
     * process; each session gets its own verdict, written when it changes (the app may be killed with no end).
     * Session 1 stalls, session 2 is a light game (clean): the stall stays on disk, so the next app start is HIGH. */
    char path[300];
    snprintf(path, sizeof(path), "%s/comp-prio.txt", dir);
    struct cpr_record r;
    CHECK(cpr_record_load(path, G720, "D1", &r) == CPR_LOAD_MISSING);
    CHECK(cpr_wants_high(NULL, &r, G720, "D1", NULL, 0) == 0);
    struct cpr_session s;
    int v;
    cpr_session_start(&s, 0);
    v = CPR_NONE;
    for (int i = 0; i < 4; i++)
        if (cpr_session_window(&s, 8, 800, 80)) { cpr_record_count(&r, 0, v, s.verdict); v = s.verdict; CHECK(cpr_record_save(path, &r) == 0); }
    /* killed here: what is on disk already says STALLED */
    struct cpr_record disk;
    CHECK(cpr_record_load(path, G720, "D1", &disk) == CPR_LOAD_OK && disk.normal_stalled == 1);
    cpr_session_start(&s, 0);
    v = CPR_NONE;
    for (int i = 0; i < 8; i++)
        if (cpr_session_window(&s, 0, 800, 0)) { cpr_record_count(&r, 0, v, s.verdict); v = s.verdict; CHECK(cpr_record_save(path, &r) == 0); }
    CHECK(cpr_record_load(path, G720, "D1", &disk) == CPR_LOAD_OK && disk.normal_stalled == 1 && disk.normal_clean == 1);
    CHECK(cpr_wants_high(NULL, &disk, G720, "D1", NULL, 0) == 1);
    /* Next process at HIGH, two clean sessions: stays HIGH. */
    for (int k = 0; k < 2; k++) {
        cpr_session_start(&s, 1);
        v = CPR_NONE;
        for (int i = 0; i < 6; i++)
            if (cpr_session_window(&s, 0, 800, 0)) { cpr_record_count(&disk, 1, v, s.verdict); v = s.verdict; }
    }
    CHECK(disk.high_clean == 2 && cpr_wants_high(NULL, &disk, G720, "D1", NULL, 0) == 1);
    CHECK(leftovers() == 0);
}

/* Felt loss is needed too (S10+ G720 11-11: a NORMAL session at ~61 fps was called STALLED on long waits alone, with
 * 1-3% of its frames lost, and every later start paid HIGH's 1.5%). Windows are the raw [perf]/[pacing] lines:
 * waits over 25 ms, game frames, replaced before drawing + not drawn. */
static unsigned feed(struct cpr_session *s, const unsigned (*w)[3], int n) {
    unsigned at = 0;
    for (int i = 0; i < n; i++) if (cpr_session_window(s, w[i][0], w[i][1], w[i][2]) && s->verdict == CPR_STALLED) at = (unsigned)i + 1;
    return at;
}

static void case_comp_felt_loss(void) {
    struct cpr_session s;
    struct cpr_record r = rec(G720, "D1", 0, 0, 0, 0);
    /* (a) G720 cal2-gpu40 (lag-sw/s10b-compprio/cal2-gpu40/wayland.log): waits > 25 ms in 4 windows, 0.5-3% lost. */
    const unsigned g720[8][3] = {{2, 600, 3}, {1, 613, 2}, {0, 611, 1}, {5, 609, 6}, {5, 614, 7}, {2, 620, 4}, {7, 627, 19}, {3, 610, 1}};
    cpr_session_start(&s, 0);
    int v = CPR_NONE;
    for (int i = 0; i < 8; i++) if (cpr_session_window(&s, g720[i][0], g720[i][1], g720[i][2])) { cpr_record_count(&r, 0, v, s.verdict); v = s.verdict; }
    CHECK(s.verdict == CPR_CLEAN && s.stalled_windows <= 1);
    CHECK(r.normal_clean == 1 && r.normal_stalled == 0);
    CHECK(cpr_wants_high(NULL, &r, G720, "D1", NULL, 0) == 0);
    /* Many long waits, almost nothing lost (0.1%): still not a stall. */
    cpr_session_start(&s, 0);
    for (int i = 0; i < 12; i++) cpr_session_window(&s, 9, 600, 0);
    CHECK(s.verdict == CPR_CLEAN && s.stalled_windows == 0);
    cpr_session_start(&s, 0);
    for (int i = 0; i < 12; i++) cpr_session_window(&s, 9, 1000, 1);
    CHECK(s.verdict == CPR_CLEAN);
    /* (b) a Mali-G925 tablet (test lab): T3a 52-61% lost -> STALLED on the 3rd window as before; T3c1 (milder,
     * 7.1% over the session, some windows 2.7-2.9%) -> STALLED on its 5th window. */
    const unsigned t3a[4][3] = {{75, 746, 389}, {123, 1139, 639}, {129, 1152, 655}, {131, 1166, 663}};
    cpr_session_start(&s, 0);
    CHECK(feed(&s, t3a, 4) == 3);
    const unsigned t3c1[6][3] = {{5, 631, 26}, {7, 1199, 35}, {18, 1199, 106}, {7, 1197, 35}, {30, 1203, 165}, {7, 1198, 32}};
    cpr_session_start(&s, 0);
    CHECK(feed(&s, t3c1, 6) == 5);
    r = rec(G925, "D1", 0, 0, 0, 0);
    cpr_record_count(&r, 0, CPR_NONE, s.verdict);
    CHECK(r.normal_stalled == 1 && cpr_wants_high(NULL, &r, G925, "D1", NULL, 0) == 1);
    /* Not drawn counts as lost too. */
    cpr_session_start(&s, 0);
    const unsigned undrawn[3][3] = {{4, 900, 30}, {4, 900, 30}, {4, 900, 30}};
    CHECK(feed(&s, undrawn, 3) == 3);
    /* (c) the threshold: 3% of game frames is a stalled window, one frame under it is not; 3 waits needed as before. */
    const unsigned at3[3][3] = {{3, 1000, 30}, {3, 1000, 30}, {3, 1000, 30}};
    cpr_session_start(&s, 0);
    CHECK(feed(&s, at3, 3) == 3);
    const unsigned under3[6][3] = {{3, 1000, 29}, {3, 1000, 29}, {3, 1000, 29}, {3, 1000, 29}, {3, 1000, 29}, {3, 1000, 29}};
    cpr_session_start(&s, 0);
    CHECK(feed(&s, under3, 6) == 0 && s.verdict == CPR_CLEAN);
    const unsigned two_waits[6][3] = {{2, 1000, 500}, {2, 1000, 500}, {2, 1000, 500}, {2, 1000, 500}, {2, 1000, 500}, {2, 1000, 500}};
    cpr_session_start(&s, 0);
    CHECK(feed(&s, two_waits, 6) == 0);
    /* A menu window (under CPR_PLAY_FRAMES game frames) never counts as stalled, whatever its share. */
    const unsigned menu[6][3] = {{6, 20, 10}, {6, 20, 10}, {6, 20, 10}, {6, 0, 0}, {6, 49, 49}, {6, 30, 30}};
    cpr_session_start(&s, 0);
    CHECK(feed(&s, menu, 6) == 0 && s.verdict == CPR_NONE);
    /* No overflow on huge counters. */
    cpr_session_start(&s, 0);
    for (int i = 0; i < 3; i++) cpr_session_window(&s, 5, 0xFFFFFFFFu, 0xFFFFFFFFu);
    CHECK(s.verdict == CPR_STALLED);
    cpr_session_start(&s, 0);
    for (int i = 0; i < 6; i++) cpr_session_window(&s, 5, 0xFFFFFFFFu, 1000);
    CHECK(s.verdict == CPR_CLEAN);
}

/* (d) A record of format version 1 (stalls counted on long waits alone; a G720 tablet held one that says STALLED)
 * is not used: an empty record, so the G720 starts NORMAL again and the G925 seed applies again. */
static void case_comp_old_record(void) {
    char path[300];
    struct cpr_record r;
    snprintf(path, sizeof(path), "%s/comp-prio.txt", dir);
    FILE *f = fopen(path, "w");
    CHECK(f);
    fputs("v=1\ngpu=" G720 "\ndriver=D1\nnormal_clean=1\nnormal_stalled=1\nhigh_clean=0\nhigh_stalled=0\n", f);
    fclose(f);
    CHECK(cpr_record_load(path, G720, "D1", &r) == CPR_LOAD_OLD_FORMAT);
    CHECK(!strcmp(r.gpu, G720) && !strcmp(r.driver, "D1") && !r.normal_clean && !r.normal_stalled && !r.high_clean && !r.high_stalled);
    CHECK(cpr_wants_high(NULL, &r, G720, "D1", NULL, 0) == 0);
    CHECK(strcmp(cpr_load_name(CPR_LOAD_OLD_FORMAT), "?") != 0 && strcmp(cpr_load_name(CPR_LOAD_OLD_FORMAT), cpr_load_name(CPR_LOAD_CORRUPT)));
    /* Saved again in the new format, it loads. */
    r.normal_clean = 2;
    CHECK(cpr_record_save(path, &r) == 0);
    struct cpr_record back;
    CHECK(cpr_record_load(path, G720, "D1", &back) == CPR_LOAD_OK && back.normal_clean == 2 && back.normal_stalled == 0);
    /* G925 old record with HIGH stalls: ignored, the seed again. */
    f = fopen(path, "w");
    CHECK(f);
    fputs("v=1\ngpu=" G925 "\ndriver=D1\nnormal_clean=0\nnormal_stalled=3\nhigh_clean=0\nhigh_stalled=4\n", f);
    fclose(f);
    CHECK(cpr_record_load(path, G925, "D1", &r) == CPR_LOAD_OLD_FORMAT);
    CHECK(cpr_wants_high(NULL, &r, G925, "D1", NULL, 0) == 1);
    CHECK(leftovers() == 0);
}

int main(int argc, char **argv) {
    const char *c = argc > 1 ? argv[1] : "";
    if (argc > 2) snprintf(dir, sizeof(dir), "%s", argv[2]);
    if (!strcmp(c, "priority")) case_priority();
    else if (!strcmp(c, "comp_decision")) case_comp_decision();
    else if (!strcmp(c, "comp_record")) case_comp_record();
    else if (!strcmp(c, "comp_verdict")) case_comp_verdict();
    else if (!strcmp(c, "comp_sessions")) case_comp_sessions();
    else if (!strcmp(c, "comp_felt_loss")) case_comp_felt_loss();
    else if (!strcmp(c, "comp_old_record")) case_comp_old_record();
    else { printf("FAIL unknown case %s\n", c); return 2; }
    if (failed) return 1;
    printf("PASS\n");
    return 0;
}
