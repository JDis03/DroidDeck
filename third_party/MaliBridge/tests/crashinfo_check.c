/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * crashinfo_check: server_crashinfo.c on its own (no driver, no server). Part 1 asks vkb_crashinfo_caller about a pc
 * in this program (nothing written), a null pc and a stale pc with a return address in this program (a line that names
 * it), one with an unmapped return address ("?+0x0"), no return address, a tiny buffer, and the switch off. Part 2 is
 * the real thing in a child: a SIGSEGV handler built as the server's is (the ucontext through
 * vkb_crashinfo_return_address) catches a call through a null pointer and the line it writes must name the function
 * that made the call. Exit 1 when a check fails. The test is built -rdynamic (host/Makefile) so dladdr names this program.
 */
#define _GNU_SOURCE
#include "../server/server_crashinfo.h"

#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

__attribute__((noinline)) void crash_site(void)
{
    void (*volatile f)(void) = 0;
    f();
}

static int wfd;

static void on_segv(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)si;
    char buf[512];
    uintptr_t pc = 0;
#if defined(__aarch64__)
    pc = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.pc;
#elif defined(__x86_64__)
    pc = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    uintptr_t ret = vkb_crashinfo_return_address(uc, pc);
    size_t n = vkb_crashinfo_caller(buf, sizeof(buf), pc, ret);
    char head[64];
    int h = snprintf(head, sizeof(head), "pc=%lx ret_in_site=%d\n", (unsigned long)pc, ret >= (uintptr_t)crash_site && ret < (uintptr_t)crash_site + 64);
    if (write(wfd, head, (size_t)h) < 0) {}
    if (write(wfd, buf, n) < 0) {}
    _exit(0);
}

int main(void)
{
    char buf[256];
    uintptr_t here = (uintptr_t)main;

    vkb_crashinfo_init(NULL);
    CHECK(vkb_crashinfo_caller(buf, sizeof(buf), here, here) == 0, "a pc inside this program writes nothing");
    size_t n = vkb_crashinfo_caller(buf, sizeof(buf), 0, here);
    CHECK(n > 0 && buf[n - 1] == '\n' && strlen(buf) == n, "null pc: a line ending in a newline (%zu)", n);
    CHECK(strstr(buf, "null pointer") && strstr(buf, "called from") && strstr(buf, "crashinfo_check"), "null pc names the caller's program: %s", buf);
    n = vkb_crashinfo_caller(buf, sizeof(buf), 0x1234567000ul, here);
    CHECK(n > 0 && strstr(buf, "stale pointer"), "an unmapped pc is a stale pointer: %s", buf);
    n = vkb_crashinfo_caller(buf, sizeof(buf), 0, 0x10);
    CHECK(n > 0 && strstr(buf, "(?+0x0)"), "a return address in no library prints ?+0x0: %s", buf);
    CHECK(vkb_crashinfo_caller(buf, sizeof(buf), 0, 0) == 0, "no return address, nothing written");
    n = vkb_crashinfo_caller(buf, 24, 0, here);
    CHECK(n == 23 && buf[22] == '\n' && buf[23] == 0, "a small buffer is cut, still a line (%zu)", n);
    vkb_crashinfo_init("0");
    CHECK(vkb_crashinfo_caller(buf, sizeof(buf), 0, here) == 0, "VKBRIDGE_CRASH_CALLER=0 writes nothing");
    vkb_crashinfo_init("1");
    CHECK(vkb_crashinfo_caller(buf, sizeof(buf), 0, here) > 0, "VKBRIDGE_CRASH_CALLER=1 is on");
    vkb_crashinfo_init(NULL);

    int p[2];
    if (pipe(p) != 0) return 2;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        wfd = p[1];
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_segv;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, NULL);
        crash_site();
        _exit(3);
    }
    close(p[1]);
    char out[512];
    size_t got = 0;
    ssize_t r;
    while ((r = read(p[0], out + got, sizeof(out) - 1 - got)) > 0) got += (size_t)r;
    out[got] = 0;
    int st = 0;
    waitpid(pid, &st, 0);
#if defined(__aarch64__) || defined(__x86_64__)
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "the child handled the fault (status %d)", st);
    CHECK(strstr(out, "pc=0 ") && strstr(out, "ret_in_site=1"), "the return address is inside crash_site: %s", out);
    CHECK(strstr(out, "called from") && strstr(out, "crashinfo_check+0x"), "the line names this program and an offset: %s", out);
    {
        const char *at = strstr(out, "crashinfo_check+0x");
        unsigned long off = at ? strtoul(at + strlen("crashinfo_check+0x"), NULL, 16) : 0;
        Dl_info di;
        memset(&di, 0, sizeof(di));
        dladdr((void *)crash_site, &di);
        unsigned long site = (unsigned long)((uintptr_t)crash_site - (uintptr_t)di.dli_fbase);
        CHECK(off >= site && off < site + 64, "the offset %lx lies inside crash_site at %lx", off, site);
    }
#endif
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
