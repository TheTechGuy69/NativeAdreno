/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_BUSY_H
#define NATIVE_ADRENO_BUSY_H
/* G8b-3 (UniXNU amethyst PLAN-gpu-G8.md §13.11, KB-1 root cause of the G8b-2 boot): a submit that needs the CPU table switch first waits for the
 * GPU to finish every job (NativeAdrenoSubmit::useVm). The board's wait bound ends that wait after about 50 ms, and the submit answered
 * kIOReturnTimeout, which the darwin Turnip turns into a lost device (darwin_submit_chunk retries only kIOReturnBusy): SpringBoard's command
 * buffers were then refused, RenderBox called through NULL (App Library search, typing). Now:
 *  - busy: the switch that could not wait answers kIOReturnBusy, as a full ring already did; Turnip waits for its oldest job and submits again.
 *  - bound: a busy streak in which the GPU completes nothing for NATIVE_ADRENO_BUSY_HANG_US is a real hang: that submit gets kIOReturnTimeout
 *    (a real error, logged), and the next busy starts a new streak.
 *  - fairness: while a process waits for its switch, submits on the current table answer busy too (the GPU drains, the switch can happen);
 *    the reservation lapses NATIVE_ADRENO_SWITCH_HOLD_US after the waiting process's last try (it died or gave up), and a process that waits
 *    NATIVE_ADRENO_STARVE_US for its switch in total gets a real error (logged) instead of waiting for ever.
 * Pure C, no locking (the caller holds the driver's lock). Host-tested by UniXNU-amethyst scripts/log/check-g8b3-busy.c. */
#include <stdint.h>
#define NATIVE_ADRENO_BUSY_HANG_US 2000000u
#define NATIVE_ADRENO_SWITCH_HOLD_US 250000u
#define NATIVE_ADRENO_STARVE_US 5000000u
struct NativeAdrenoBusy {
    uint64_t since_us, progress_us;   /* the busy streak's start, and the last time the GPU's completed fence moved during it */
    uint32_t completed;               /* the completed fence at progress_us */
    uint8_t active;                   /* a streak is running */
    const void *switch_for;           /* the address space waiting for its switch (0 none); compared only, never dereferenced */
    uint64_t switch_since_us, switch_seen_us;   /* its first and latest refused try */
};
enum {NATIVE_ADRENO_BUSY = 0, NATIVE_ADRENO_BUSY_HANG = 1};
/* One busy answer. completed = the GPU's completed fence now. NATIVE_ADRENO_BUSY: answer kIOReturnBusy; NATIVE_ADRENO_BUSY_HANG: no progress for
 * NATIVE_ADRENO_BUSY_HANG_US, answer a real error (the streak ends). */
static inline int native_adreno_busy_step_for(struct NativeAdrenoBusy *b, uint32_t completed, uint64_t now_us, uint64_t bound_us) {
    if (!b->active) {b->active = 1; b->since_us = now_us; b->progress_us = now_us; b->completed = completed; return NATIVE_ADRENO_BUSY;}
    if (completed != b->completed) {b->completed = completed; b->progress_us = now_us; return NATIVE_ADRENO_BUSY;}
    if (now_us - b->progress_us < bound_us) return NATIVE_ADRENO_BUSY;
    b->active = 0;
    return NATIVE_ADRENO_BUSY_HANG;
}
static inline int native_adreno_busy_step(struct NativeAdrenoBusy *b, uint32_t completed, uint64_t now_us) {
    return native_adreno_busy_step_for(b, completed, now_us, NATIVE_ADRENO_BUSY_HANG_US);
}
/* A submit went through: the streak ends. Returns its length in us (0 when none ran). */
static inline uint64_t native_adreno_busy_end(struct NativeAdrenoBusy *b, uint64_t now_us) {
    if (!b->active) return 0;
    b->active = 0;
    return now_us - b->since_us;
}
enum {NATIVE_ADRENO_ADMIT_GO = 0, NATIVE_ADRENO_ADMIT_YIELD = 1, NATIVE_ADRENO_ADMIT_SWITCH = 2, NATIVE_ADRENO_ADMIT_GO_EXEMPT = 3};
/* Before a user submit: vm its address space, current the one the table holds. GO: submit on the current table; YIELD: another process waits
 * for its switch (answer busy); SWITCH: wait for the GPU and switch (NativeAdrenoSubmit::useVm). G8b-3b: display = the submit is the
 * render server's (backboardd: the frame on screen); it never yields (G8b-3 boot 2: one display copy never completed, -803). */
static inline int native_adreno_admit(const struct NativeAdrenoBusy *b, const void *vm, const void *current, uint64_t now_us, int display) {
    if (vm != current) return NATIVE_ADRENO_ADMIT_SWITCH;
    if (b->switch_for && b->switch_for != vm && now_us - b->switch_seen_us < NATIVE_ADRENO_SWITCH_HOLD_US)
        return display ? NATIVE_ADRENO_ADMIT_GO_EXEMPT : NATIVE_ADRENO_ADMIT_YIELD;
    return NATIVE_ADRENO_ADMIT_GO;
}
/* The switch for vm could not wait the GPU idle: it holds the reservation from now. 1 when vm has waited NATIVE_ADRENO_STARVE_US in total
 * (answer a real error; the reservation is dropped), else 0 (answer busy). */
static inline int native_adreno_switch_refused(struct NativeAdrenoBusy *b, const void *vm, uint64_t now_us) {
    if (b->switch_for != vm || now_us - b->switch_seen_us >= NATIVE_ADRENO_SWITCH_HOLD_US) {b->switch_for = vm; b->switch_since_us = now_us;}
    b->switch_seen_us = now_us;
    if (now_us - b->switch_since_us < NATIVE_ADRENO_STARVE_US) return 0;
    b->switch_for = 0;
    return 1;
}
/* vm's switch happened, or vm is gone: its reservation ends. */
static inline void native_adreno_switch_done(struct NativeAdrenoBusy *b, const void *vm) {if (b->switch_for == vm) b->switch_for = 0;}
#endif
