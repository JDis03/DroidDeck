/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A call through a null or stale function pointer faults with the pc at that address: the crash line then said
 * "pc (nil) (?+0x0)", which names nothing. The caller is what is wanted, and it is in the link register (aarch64)
 * or on top of the stack (x86_64, right after the call pushed it). This adds one line under the crash line with
 * the library and offset of that return address, so a log of a driver or an app calling something it never got
 * (a missing entry point, an unloaded library) says where from. Idea from wwmaxik's crash-handler change
 * (PR #39: caller from LR/SP), written here: it is a separate line, so nothing that reads the crash line changes,
 * and the return address is read only when the pc is in no library.
 *
 * VKBRIDGE_CRASH_CALLER=0 turns it off. dladdr and snprintf are not async-signal-safe; the process is going down.
 */
#define _GNU_SOURCE
#include "server_crashinfo.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>

static int enabled = 1;

void vkb_crashinfo_init(const char *env_value)
{
    enabled = !(env_value && env_value[0] == '0');
}

uintptr_t vkb_crashinfo_return_address(const void *uc, uintptr_t pc)
{
    if (!uc) return 0;
#if defined(__aarch64__)
    (void)pc;
    return (uintptr_t)((const ucontext_t *)uc)->uc_mcontext.regs[30];
#elif defined(__x86_64__) && defined(REG_RSP)
    uintptr_t sp = (uintptr_t)((const ucontext_t *)uc)->uc_mcontext.gregs[REG_RSP];
    if (pc >= 4096 || !sp || (sp & 7)) return 0;
    return *(const uintptr_t *)sp;
#else
    (void)pc;
    return 0;
#endif
}

size_t vkb_crashinfo_caller(char *buf, size_t cap, uintptr_t pc, uintptr_t ret)
{
    Dl_info di;
    if (!enabled || !ret || !buf || cap < 2) return 0;
    memset(&di, 0, sizeof(di));
    if (pc && dladdr((void *)pc, &di) && di.dli_fname) return 0;
    memset(&di, 0, sizeof(di));
    int found = dladdr((void *)ret, &di) && di.dli_fname;
    const char *lib = found ? strrchr(di.dli_fname, '/') : NULL;
    int n = snprintf(buf, cap, "vkbridge-server E   the pc is in no library (%s); called from %p (%s+0x%lx)\n", pc ? "a stale pointer" : "a null pointer",
                     (void *)ret, found ? (lib ? lib + 1 : di.dli_fname) : "?", found ? (unsigned long)(ret - (uintptr_t)di.dli_fbase) : 0ul);
    if (n < 0) return 0;
    if ((size_t)n >= cap) {
        buf[cap - 2] = '\n';
        buf[cap - 1] = 0;
        return cap - 1;
    }
    return (size_t)n;
}
