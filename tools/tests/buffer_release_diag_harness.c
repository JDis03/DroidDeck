/* Host harness for app/src/main/cpp/waylandcomp/src/buffer_release.c (tools/tests/test_buffer_release_diag.py). */
#include "buffer_release.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(int argc, char **argv) {
    const char *c = argc > 1 ? argv[1] : "";
    static char bufs[400];
    int prev = -1;
    int64_t ago = 0;
    char line[2000];
    if (!strcmp(c, "second")) {
        brel_attached(&bufs[0], 1000);
        CHECK(brel_release(&bufs[0], BREL_PACED_TIMER, 0, 2000, &prev, &ago) == BREL_OK, "first release");
        CHECK(brel_release(&bufs[0], BREL_DROP_DMABUF, 0, 5000002000LL, &prev, &ago) == BREL_SECOND, "second release");
        CHECK(prev == BREL_PACED_TIMER && ago == 5000000000LL, "prev %d ago %lld", prev, (long long)ago);
        brel_attached(&bufs[0], 6000000000LL);
        CHECK(brel_release(&bufs[0], BREL_DROP_DMABUF, 0, 6000000001LL, &prev, &ago) == BREL_OK, "after a new attach");
        CHECK(brel_take_summary(line, sizeof(line)) == 1, "summary due");
        CHECK(strstr(line, "3 sent (paced-timer 1, drop-dmabuf 2)") && strstr(line, "1 with no attach since the buffer's previous release (drop-dmabuf 1)"),
              "summary text: %s", line);
        CHECK(brel_take_summary(line, sizeof(line)) == 0, "summary again: nothing new");
    } else if (!strcmp(c, "reattach")) {
        line[0] = 0;
        /* a player log's model: buffer 77 released from a subsurface, attached to the main window 3 ms later (one frame) */
        brel_attached_on(&bufs[3], 77, 0, 1000000, 16666666);
        brel_release(&bufs[3], BREL_PACED_TIMER, 0, 2000000, &prev, &ago);
        brel_attached_on(&bufs[3], 77, 1, 5000000, 16666666);
        brel_release(&bufs[3], BREL_PACED_TIMER, 0, 9000000, &prev, &ago);
        brel_attached_on(&bufs[3], 77, 1, 10000000, 16666666); /* again: 1 ms gap */
        CHECK(brel_take_summary(line, sizeof(line)) == 1, "summary due on re-attaches alone");
        CHECK(strstr(line, "2 released and attached again to the main window within one frame (first buffer 77, shortest gap 1.0 ms)") != NULL,
              "summary text: %s", line);
        CHECK(brel_take_summary(line, sizeof(line)) == 0, "summary again: nothing new");
        /* normal: re-attached a frame later, or to a subsurface within the frame: not counted, no line */
        brel_release(&bufs[4], BREL_PACED_TIMER, 0, 100000000, &prev, &ago);
        brel_attached_on(&bufs[4], 78, 1, 140000000, 16666666);
        brel_release(&bufs[5], BREL_PACED_TIMER, 0, 100000000, &prev, &ago);
        brel_attached_on(&bufs[5], 79, 0, 101000000, 16666666);
        brel_attached_on(&bufs[6], 80, 1, 102000000, 16666666); /* never released: a first attach */
        CHECK(brel_take_summary(line, sizeof(line)) == 0, "normal attaches: no line (%s)", line);
    } else if (!strcmp(c, "shown")) {
        brel_attached(&bufs[1], 10);
        CHECK(brel_release(&bufs[1], BREL_PACED_TIMER, 1, 20, &prev, &ago) == BREL_STILL_SHOWN, "released while shown");
        CHECK(brel_take_summary(line, sizeof(line)) == 1 && strstr(line, "1 sent while the buffer was shown again (paced-timer 1)"), "%s", line);
    } else if (!strcmp(c, "unknown")) {
        CHECK(brel_release(&bufs[2], BREL_SHM_COPIED, 0, 10, &prev, &ago) == BREL_OK, "a buffer never seen attached: normal");
        CHECK(brel_release(NULL, BREL_CURSOR, 0, 10, &prev, &ago) == BREL_OK, "null");
        CHECK(brel_take_summary(line, sizeof(line)) == 0, "nothing notable");
    } else if (!strcmp(c, "evict")) {
        brel_attached(&bufs[3], 1);
        brel_release(&bufs[3], BREL_UNPACED, 0, 2, &prev, &ago);
        for (int i = 10; i < 300; i++) brel_attached(&bufs[i], 3);
        CHECK(brel_release(&bufs[3], BREL_UNPACED, 0, 4, &prev, &ago) == BREL_OK, "evicted: forgotten, not a false second release");
        brel_attached(&bufs[4], 5);
        brel_release(&bufs[4], BREL_UNPACED, 0, 6, &prev, &ago);
        brel_forget(&bufs[4]);
        CHECK(brel_release(&bufs[4], BREL_UNPACED, 0, 7, &prev, &ago) == BREL_OK, "forgotten after destroy");
    } else if (!strcmp(c, "lines")) {
        int n = 0;
        for (int i = 0; i < 500; i++) n += brel_line_allowed();
        CHECK(n == 200, "lines %d", n);
        CHECK(!strcmp(brel_site_name(BREL_PACED_TIMER), "paced-timer") && !strcmp(brel_site_name(99), "?"), "names");
    } else {
        printf("unknown case\n");
        return 2;
    }
    if (fails) return 1;
    printf("OK %s\n", c);
    return 0;
}
