/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * fdharden_check: the client's bridge sockets must survive a library that closes fds it does not own
 * (player logs, Steam's webhelper on a Mali phone: Mesa 26.0.8's loader_dri3_helper.c no_buffer_attrib path closes fds an
 * X request already took, and one it never set; the number of one of our per-thread sockets was then a pipe/dma-buf and
 * the next call said "Socket operation on non-socket", device lost, Steam's window never opened).
 * Imitation: after some calls the program finds every unix socket connected to the bridge server (/proc/self/fd, peer
 * path = $VKBRIDGE_SOCKET), close()s each (mode "pipe": and makes the same number a pipe's read end, as a reused number
 * is; mode "closed": leaves it closed), and goes on with fence submits and waits.
 * The client keeps a spare number (a dup) for each socket: modes "pipe" and "closed" hit the lowest number of every
 * connection (what Mesa's one stray close hits), and the calls must go on. Mode "both" hits every number of every connection
 * (nothing left to go on with): the calls must then fail the way they did before (VK_ERROR_DEVICE_LOST, no hang).
 * Mode "mid": the number is closed MID-TRANSFER. The sockets' SO_SNDBUF is made small and a call with a big payload (a 24 MB
 * vkCreateShaderModule; the server only has to read it) is sent while another thread closes the connection's number and makes
 * it a pipe, after a few ms, and a signal interrupts the blocked send so that it returns partial (a unix-socket sendmsg
 * otherwise moves everything in one call). The transfer is partial by then: the client must not send the message again on the spare (the
 * server would read the bytes twice: a desynchronised stream) but fail as before: no hang, the device is lost for every call
 * after it, and the server's log has no "bad message magic". (The script checks the log line; step 6 here the calls.)
 * "bench" [rounds]: no stray close; times <rounds> (20000) submit + fence-wait round trips and prints "BENCH <n> round trips/s"
 * (the cost check of the fix: the wrappers around send/recv). Usage: fdharden_check [pipe|closed|both|bench] [rounds]. Prints one line per step; "OK: ..." / "FAILED: ..." last.
 *   1 the calls before the stray close succeed          2 the bridge sockets were found (their lowest fd is printed)
 *   3 every call after it succeeds (VK_SUCCESS)         4 the number is still what the stray close made it (the client
 *                                                          must not close a foreign fd) - pipe mode
 *   5 the sockets sit above fd 255 (out of the reach of a stray close of a low number)
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

#define I(name) static PFN_##name name
I(vkCreateInstance); I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceQueueFamilyProperties); I(vkCreateDevice);
I(vkGetDeviceProcAddr); I(vkGetDeviceQueue); I(vkQueueSubmit); I(vkCreateFence); I(vkWaitForFences); I(vkResetFences);
I(vkDeviceWaitIdle); I(vkDestroyDevice); I(vkDestroyFence); I(vkCreateShaderModule);
#undef I

static int fails;
static void step(int ok, const char *fmt, const char *a)
{
    printf("  %s ", ok ? "ok  " : "FAIL");
    printf(fmt, a);
    printf("\n");
    if (!ok) fails++;
}

static int mid_fd[64], mid_n;
static pthread_t mid_main;
static void mid_sig(int sig) { (void)sig; }
static void *mid_closer(void *arg)
{
    (void)arg;
    usleep(getenv("FDH_MID_US") ? atoi(getenv("FDH_MID_US")) : 15000);
    for (int i = 0; i < mid_n; i++) {
        int fd = mid_fd[i];
        close(fd);
        int p[2];
        if (!pipe(p)) {
            if (dup2(p[0], fd) != fd) fd = -1;
            close(p[0]);
            close(p[1]);
        }
    }
    /* a blocking sendmsg on a unix socket moves the whole buffer in one call, so the number is closed and the signal makes the
     * sender's blocked sendmsg return what it had moved: the next one meets the closed number with part of the message gone */
    pthread_kill(mid_main, SIGUSR1);
    return NULL;
}

static int round_trip(VkDevice dev, VkQueue q, VkFence f)
{
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    vkResetFences(dev, 1, &f);
    VkResult r = vkQueueSubmit(q, 1, &si, f);
    if (r) return r;
    return vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull);
}

int main(int argc, char **argv)
{
    int pipe_mode = !argv[1] || !strcmp(argv[1], "pipe") || !strcmp(argv[1], "both");
    int both = argv[1] && !strcmp(argv[1], "both");
    int rounds = argc > 2 ? atoi(argv[2]) : 20;
    const char *sockpath = getenv("VKBRIDGE_SOCKET");
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib || !sockpath) {
        printf("FAILED: loader or VKBRIDGE_SOCKET missing\n");
        return 2;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    VkInstance inst = VK_NULL_HANDLE;
#define G(n) n = (PFN_##n)gipa(inst, #n)
    G(vkCreateInstance);
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkbridge-fdharden-check", 1, "vkbridge", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    if (vkCreateInstance(&ici, NULL, &inst)) {
        printf("FAILED: vkCreateInstance\n");
        return 1;
    }
    G(vkEnumeratePhysicalDevices); G(vkGetPhysicalDeviceQueueFamilyProperties); G(vkCreateDevice); G(vkGetDeviceProcAddr);
#undef G
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) {
        printf("FAILED: no physical device\n");
        return 1;
    }
    uint32_t nq = 0, qfam;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qp[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (qfam = 0; qfam < nq; qfam++)
        if (qp[qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    VkDevice dev;
    if (qfam == nq || vkCreateDevice(pd, &dci, NULL, &dev)) {
        printf("FAILED: vkCreateDevice\n");
        return 1;
    }
#define G(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n)
    G(vkGetDeviceQueue); G(vkQueueSubmit); G(vkCreateFence); G(vkWaitForFences); G(vkResetFences); G(vkDeviceWaitIdle);
    G(vkDestroyDevice); G(vkDestroyFence); G(vkCreateShaderModule);
#undef G
    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f;
    vkCreateFence(dev, &fci, NULL, &f);
    if (argv[1] && !strcmp(argv[1], "bench")) {
        int nr = argc > 2 ? atoi(argv[2]) : 20000;
        struct timespec t0, t1;
        for (int i = 0; i < 500; i++) round_trip(dev, q, f);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < nr; i++) round_trip(dev, q, f);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
        printf("BENCH %.0f round trips/s (%d in %.3f s)\n", nr / sec, nr, sec);
        return 0;
    }
    int bad = 0, first = 0;
    for (int i = 0; i < 5; i++) bad += round_trip(dev, q, f) != 0;
    char b[64];
    snprintf(b, sizeof(b), "%d", bad);
    step(!bad, "1 calls before the stray close succeed (%s failures)", b);

    /* find the bridge's sockets */
    int found[64], nf = 0, lowest = 1 << 30;
    ino_t inos[64];
    DIR *d = opendir("/proc/self/fd");
    int dfd = d ? dirfd(d) : -1;
    struct dirent *de;
    while (d && (de = readdir(d)) && nf < 64) {
        int fd = atoi(de->d_name);
        if (fd == dfd || de->d_name[0] == '.') continue;
        struct stat st;
        if (fstat(fd, &st) || !S_ISSOCK(st.st_mode)) continue;
        struct sockaddr_un a;
        socklen_t al = sizeof(a);
        memset(&a, 0, sizeof(a));
        if (getpeername(fd, (struct sockaddr *)&a, &al) || a.sun_family != AF_UNIX || strcmp(a.sun_path, sockpath)) continue;
        inos[nf] = st.st_ino;
        found[nf++] = fd;
        if (fd < lowest) lowest = fd;
    }
    if (d) closedir(d);
    snprintf(b, sizeof(b), "%d", nf ? lowest : -1);
    step(nf > 0, "2 bridge sockets found (lowest fd %s)", b);

    if (argv[1] && !strcmp(argv[1], "mid")) {
        /* lowest number of each connection, send buffers small, the closer thread, then the big call */
        for (int i = 0; i < nf; i++) {
            int low = 1;
            struct stat a, bb;
            fstat(found[i], &a);
            for (int j = 0; j < nf; j++)
                if (!fstat(found[j], &bb) && bb.st_ino == a.st_ino && found[j] < found[i]) low = 0;
            int sz = 4096;
            setsockopt(found[i], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
            setsockopt(found[i], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
            if (low) mid_fd[mid_n++] = found[i];
        }
        size_t words = 24u << 18; /* 24 MB */
        uint32_t *code = calloc(words, 4);
        code[0] = 0x07230203;
        VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, words * 4, code};
        pthread_t th;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = mid_sig; /* no SA_RESTART: the interrupted sendmsg returns */
        sigaction(SIGUSR1, &sa, NULL);
        mid_main = pthread_self();
        pthread_create(&th, NULL, mid_closer, NULL);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        VkShaderModule sm;
        VkResult r = vkCreateShaderModule(dev, &smi, NULL, &sm);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        pthread_join(th, NULL);
        double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
        snprintf(b, sizeof(b), "%d after %.2f s", (int)r, sec);
        step(sec < 20, "6a the big call returned (no hang): result %s", b);
        bad = 0;
        first = 0;
        for (int i = 0; i < 5; i++) {
            int rr = round_trip(dev, q, f);
            if (rr == VK_ERROR_DEVICE_LOST) bad++;
        }
        snprintf(b, sizeof(b), "%d of 5", bad);
        step(bad == 5, "6b every call after it answers VK_ERROR_DEVICE_LOST (%s)", b);
        fflush(stdout);
        printf("%s: fdharden_check (mid) %d steps failed\n", fails ? "FAILED" : "OK", fails);
        fflush(stdout);
        _exit(fails != 0);
    }
    /* the stray close, and the number reused: the lowest number of every connection (all of them in mode "both") */
    int pr[64], hit[64], nhit = 0;
    for (int i = 0; i < nf; i++) {
        int low = 1;
        for (int j = 0; j < nf; j++)
            if (inos[j] == inos[i] && found[j] < found[i]) low = 0;
        if (low || both) hit[nhit++] = found[i];
    }
    nf = nhit;
    for (int i = 0; i < nf; i++) found[i] = hit[i];
    for (int i = 0; i < nf; i++) {
        close(found[i]);
        pr[i] = -1;
        if (pipe_mode) {
            int p[2];
            if (!pipe(p)) {
                if (dup2(p[0], found[i]) == found[i]) pr[i] = found[i];
                close(p[0]);
                close(p[1]); /* the read end stays only as found[i] */
            }
        }
    }
    bad = 0;
    first = 0;
    for (int i = 0; i < rounds; i++) {
        int r = round_trip(dev, q, f);
        if (r && !bad) first = r;
        bad += r != 0;
        usleep(2000);
    }
    snprintf(b, sizeof(b), "%d of %d, first %d", bad, rounds, first);
    if (both) step(first == VK_ERROR_DEVICE_LOST, "3 every number gone: the first call fails VK_ERROR_DEVICE_LOST (%s)", b);
    else step(!bad, "3 calls after the stray close all VK_SUCCESS (failures %s)", b);
    if (pipe_mode) {
        int still = 1;
        for (int i = 0; i < nf; i++) {
            struct stat st;
            if (pr[i] < 0 || fstat(pr[i], &st) || !S_ISFIFO(st.st_mode)) still = 0;
        }
        step(still, "4 the reused numbers are still the pipes (the client closed no foreign fd)%s", "");
    }
    step(lowest >= 256, "5 the sockets sit at fd >= 256 (lowest %s)", (snprintf(b, sizeof(b), "%d", lowest), b));
    if (!both) {
        vkDeviceWaitIdle(dev);
        vkDestroyFence(dev, f, NULL);
        vkDestroyDevice(dev, NULL);
    }
    if (fails) printf("FAILED: fdharden_check (%s) %d steps failed\n", both ? "both" : pipe_mode ? "pipe" : "closed", fails);
    else printf("OK: fdharden_check (%s)\n", both ? "both" : pipe_mode ? "pipe" : "closed");
    fflush(stdout);
    if (both) _exit(fails != 0); /* the lost device's teardown is not the subject */
    return fails != 0;
}
