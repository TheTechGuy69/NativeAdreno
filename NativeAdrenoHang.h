/* SPDX-License-Identifier: MIT */
/* GR-1b (UniXNU-amethyst PLAN-gpu-GR.md section 10, owner 2026-12-24): hang recovery policy. Everything here is off (as before) until the
 * board sets native_adreno_recovery_on. Pure: host-tested by tests/test_hang.cpp.
 *  - a waiter never gets a real error while a stuck job waits for its recovery: Busy, for at most NAH_BUSY_US without GPU progress;
 *  - the process whose job hung is banned (its device is lost), except the ones the session cannot live without;
 *  - the alive check: our own unfenced job (write, copy, timestamp) right after a restart, before any client's job runs again;
 *  - the injection: one CP_WAIT_REG_MEM on a word nobody writes, in the next submission of a WebKit process. */
#ifndef NATIVE_ADRENO_HANG_H
#define NATIVE_ADRENO_HANG_H
#include <stdint.h>
#define NAH_BUSY_US 10000000u
#define NAH_ALIVE_US 500000u
#define NAH_WAIT_WORDS 7u
/* Bytes in the ring's memptrs page (each on its own cache line, away from the CP's fences at +0..+15): the word an injected wait polls (only
 * the CPU writes it, to end the wait), and the alive job's words (only the GPU writes them): value, copy, timestamp. */
#define NAH_HOLD 256u
#define NAH_ALIVE 512u
enum {NAH_OFF = 0, NAH_ARMED = 1, NAH_INJECTED = 2, NAH_RELEASED = 3};
static inline int nah_prefix(const char *name, const char *prefix)
{
    if (!name) return 0;
    while (*prefix) if (*name++ != *prefix++) return 0;
    return 1;
}
static inline int nah_same(const char *name, const char *want) {return nah_prefix(name, want) && !name[__builtin_strlen(want)];}
/* XNU keeps 16 characters of a process name: every WebKit process reads "com.apple.WebKit". */
static inline int nah_target(const char *name) {return nah_prefix(name, "com.apple.WebKit");}
/* Losing the device ends backboardd or SpringBoard (a respring); an unknown owner is not blamed either. Their hung job is dropped, no more. */
static inline int nah_bannable(const char *name)
{
    return name && name[0] && name[0] != '?' && !nah_same(name, "kernel") && !nah_same(name, "backboardd") && !nah_same(name, "SpringBoard");
}
#endif
