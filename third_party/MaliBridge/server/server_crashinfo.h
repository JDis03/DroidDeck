/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Who called, when the crash handler's pc names nothing (server_crashinfo.c). */
#ifndef VKB_SERVER_CRASHINFO_H
#define VKB_SERVER_CRASHINFO_H

#include <stddef.h>
#include <stdint.h>

/* Once at startup, before the handlers are armed: reads VKBRIDGE_CRASH_CALLER (0 = off). */
void vkb_crashinfo_init(const char *env_value);

/* The return address of a fault at a pc that is in no library: the link register (aarch64), or the word at the stack
 * pointer (x86_64, only for a pc below 4096: a call through a null pointer has just pushed it). 0 when unknown.
 * uc is the handler's ucontext_t. */
uintptr_t vkb_crashinfo_return_address(const void *uc, uintptr_t pc);

/* Writes the line naming the caller into buf (ends in a newline). 0 and nothing written when the pc is inside a loaded
 * library (the handler's own line names it), when ret is 0, or when the switch is off. */
size_t vkb_crashinfo_caller(char *buf, size_t cap, uintptr_t pc, uintptr_t ret);

#endif
