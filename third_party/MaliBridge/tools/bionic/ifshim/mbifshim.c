/* mbifshim (MaliBridge,  11-28): if_nameindex() / if_freenameindex() for the Bionic Wine pack.
 *
 * In the app's SELinux domain bionic's if_nameindex() returns NULL with errno 13 (netlink RTM_GETLINK is denied to apps on
 * Android 11+; X820 probe), while getifaddrs() (RTM_GETADDR) and ioctl(SIOCGIFCONF) still answer. Wine 11.0's nsiproxy
 * (dlls/nsiproxy.sys/ndis.c, update_if_table) walks the returned list without a NULL check, so its interface enumerate never
 * completes in winedevice and a game that asks for the NDIS interface table (Resident Evil Village) waits forever.
 * This preload calls the real if_nameindex() first and returns its list unchanged when it answers (no change wherever it
 * works). Only when it returns NULL does it build the list from getifaddrs() (SIOCGIFCONF when that fails) with the kernel's
 * own indices (if_nametoindex), one entry per name, in one malloc block; if_freenameindex() frees the lists it built itself
 * and hands every other list to the real one. MBIFSHIM_TEST_NO_REAL=1 skips the real call (host test of the fallback only).
 * Our own code; loaded only by our Bionic pack's launch.sh, never by the glibc/Proton path. */
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_IFS 64
#define MAX_OWN 32

typedef struct if_nameindex *(*real_list_fn)(void);
typedef void (*real_free_fn)(struct if_nameindex *);
static pthread_mutex_t own_lock = PTHREAD_MUTEX_INITIALIZER;
static struct if_nameindex *own[MAX_OWN]; /* lists this shim built (only they are ours to free) */

static int remember(struct if_nameindex *list)
{
    int ok = 0;
    pthread_mutex_lock(&own_lock);
    for (int k = 0; k < MAX_OWN && !ok; k++) if (!own[k]) { own[k] = list; ok = 1; }
    pthread_mutex_unlock(&own_lock);
    return ok;
}

static int forget(struct if_nameindex *list)
{
    int ok = 0;
    pthread_mutex_lock(&own_lock);
    for (int k = 0; k < MAX_OWN && !ok; k++) if (own[k] == list) { own[k] = NULL; ok = 1; }
    pthread_mutex_unlock(&own_lock);
    return ok;
}

static int add_name(char names[][IF_NAMESIZE], unsigned *idx, int n, const char *name)
{
    unsigned i;
    if (!name || !*name || n >= MAX_IFS || strlen(name) >= IF_NAMESIZE) return n;
    for (int k = 0; k < n; k++) if (!strcmp(names[k], name)) return n;
    if (!(i = if_nametoindex(name))) return n;
    strcpy(names[n], name);
    idx[n] = i;
    return n + 1;
}

static int from_ifconf(char names[][IF_NAMESIZE], unsigned *idx, int n)
{
    struct ifreq reqs[MAX_IFS];
    struct ifconf ic;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return n;
    ic.ifc_len = sizeof(reqs);
    ic.ifc_req = reqs;
    if (!ioctl(fd, SIOCGIFCONF, &ic))
        for (int k = 0; k < (int)(ic.ifc_len / sizeof(struct ifreq)); k++) n = add_name(names, idx, n, reqs[k].ifr_name);
    close(fd);
    return n;
}

__attribute__((visibility("default"))) struct if_nameindex *if_nameindex(void)
{
    char names[MAX_IFS][IF_NAMESIZE];
    unsigned idx[MAX_IFS];
    struct ifaddrs *list = NULL;
    struct if_nameindex *out;
    char *text;
    int n = 0, saved = errno; /* a list returned is a success: the caller sees errno as before the call */
    const char *test = getenv("MBIFSHIM_TEST_NO_REAL");

    if (!test || strcmp(test, "1")) {
        real_list_fn real = (real_list_fn)dlsym(RTLD_NEXT, "if_nameindex");
        if (real && (out = real())) return out;
    }
    if (!getifaddrs(&list)) {
        for (struct ifaddrs *a = list; a; a = a->ifa_next) n = add_name(names, idx, n, a->ifa_name);
        freeifaddrs(list);
    }
    if (!n) n = from_ifconf(names, idx, n);
    out = malloc((n + 1) * sizeof(*out) + n * IF_NAMESIZE);
    if (!out) { errno = ENOBUFS; return NULL; }
    text = (char *)(out + n + 1);
    for (int k = 0; k < n; k++) {
        out[k].if_index = idx[k];
        out[k].if_name = strcpy(text + k * IF_NAMESIZE, names[k]);
    }
    out[n].if_index = 0;
    out[n].if_name = NULL;
    if (!remember(out)) { free(out); errno = ENOBUFS; return NULL; } /* more than MAX_OWN lists alive: refuse, never leak a wrong free */
    errno = saved;
    return out;
}

__attribute__((visibility("default"))) void if_freenameindex(struct if_nameindex *list)
{
    real_free_fn real;
    if (!list) return;
    if (forget(list)) { free(list); return; }
    real = (real_free_fn)dlsym(RTLD_NEXT, "if_freenameindex");
    if (real) real(list);
}
