/* The stuck-pipelines reader of bridge v0.5.6 (5b8c16cf server/server_guard.c load_stuck, parse part, copied as it was) pointed at a
 * cache directory: what would a v0.5.6 server make of the files a newer build left there?
 *   stuckold_reader <cache dir>   reads <dir>/stuck-pipelines only (the only name v0.5.6 opens);
 *   prints one line per entry it would apply (its mode after the clamp) and "MISREAD" for every line whose written mode m= it does
 *   not know (it took it for m=0, 'fails at once'). Exit status = number of misread lines. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { FB_FAIL = 0, FB_RELAXED = 1, FB_STANDIN = 2, FB_NOGS = 3, FB_LUT = 4, FB_SLOW = 5, FB_COUNT }; /* v0.5.6's */
#define STUCK_VERSION 3
#define STAGES_MAX 8

int main(int argc, char **argv)
{
    char path[700], line[700];
    if (argc < 2) return 99;
    snprintf(path, sizeof(path), "%s/stuck-pipelines", argv[1]);
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("no list\n");
        return 0;
    }
    int bad = 0, applied = 0;
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *m = strstr(line, "m="), *ver = strstr(line, "v="), *t = strstr(line, "t="), *x = strstr(line, " x=");
        if (!m || !ver || atoi(ver + 2) < STUCK_VERSION) continue;
        int mode = atoi(m + 2), tries = t ? atoi(t + 2) : 1, crash = x ? atoi(x + 3) : 0;
        int written = mode;
        if (crash < 0 || crash > 3) crash = 0;
        *m = 0;
        if (mode < FB_FAIL || mode >= FB_COUNT) mode = FB_FAIL;
        uint64_t h[STAGES_MAX];
        (void)h;
        uint32_t n = 0;
        for (char *p = line; *p && n < STAGES_MAX;) {
            while (*p == ',' || *p == ' ' || *p == 'k' || *p == '-') p++;
            char *end;
            unsigned long long v = strtoull(p, &end, 16);
            if (end == p) break;
            h[n++] = v;
            p = end;
        }
        applied++;
        printf("entry n=%u written m=%d applied m=%d t=%d x=%d%s\n", n, written, mode, tries, crash, written != mode ? " MISREAD" : "");
        bad += written != mode;
    }
    fclose(f);
    printf("%d entries, %d misread\n", applied, bad);
    return bad;
}
