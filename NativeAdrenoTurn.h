/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_TURN_H
#define NATIVE_ADRENO_TURN_H
/* G8b-4 (UniXNU amethyst PLAN-gpu-G8.md §13.14-15): whose turn it is on the GPU's one table (table mode 1: a switch drains the GPU, then the
 * CPU writes TTBR0). G8b-3b's boot: 41326 switch-busy answers, the longest busy streak 1044 ms, -803 and -816; every switch drained the
 * GPU and the processes took turns at random. Now:
 *  - quantum: the process that switched in keeps the GPU for NAT_QUANTUM_US while others wait (its submits go on); after that, or as soon
 *    as the GPU is idle, the chosen waiter switches and the owner's submits answer busy (yield) so the GPU drains.
 *  - order: the display process (backboardd: the frame on screen) is chosen first; a waiter that has waited NAT_FAIR_US goes before it
 *    (oldest first), so no process starves behind the display. Among equals the oldest waiter.
 *  - only the chosen waiter tries the switch (drains the GPU); the others answer busy without waiting.
 *  - a waiter that has not tried for NAT_LAPSE_US is gone (died or gave up); one that waited NAT_STARVE_US in total gets a real error
 *    (NativeAdrenoSubmit: the 5 s starved bound of G8b-3, kept).
 * Plus the switch cost (60 s row): per process its switches, submits and the time its switches waited for the GPU (log2 histogram).
 * Pure C, no locking (the caller holds the driver's lock). Host-tested by UniXNU-amethyst scripts/log/check-g8b4-turn.c. */
#include <stdint.h>
#include <string.h>
#define NAT_QUANTUM_US 8000u
#define NAT_FAIR_US 50000u
#define NAT_LAPSE_US 250000u
#define NAT_STARVE_US 5000000u
#define NAT_WAITERS 8
struct NativeAdrenoWaiter {
    const void *vm;          /* compared only, never dereferenced; 0 = free */
    uint64_t since_us, seen_us, waited_us;   /* first try, latest try, time spent in its own switch tries (the GPU drain) */
    uint64_t tag;            /* the process name's first 8 bytes (logs) */
    uint8_t display;
};
struct NativeAdrenoTurn {
    const void *owner;       /* the address space on the table (0 unknown) */
    uint64_t owner_since_us, owner_tag;
    struct NativeAdrenoWaiter w[NAT_WAITERS];
};
enum {NAT_GO = 0, NAT_YIELD = 1, NAT_SWITCH = 2, NAT_WAIT = 3, NAT_FULL = 4};
static inline uint64_t nat_tag(const char *name) {
    uint64_t t = 0;
    size_t n = 0;
    while (n < 8 && name[n]) ++n;
    memcpy(&t, name, n);
    return t;
}
static inline void nat_lapse(struct NativeAdrenoTurn *t, uint64_t now_us) {
    for (unsigned i = 0; i < NAT_WAITERS; ++i)
        if (t->w[i].vm && now_us - t->w[i].seen_us >= NAT_LAPSE_US) memset(&t->w[i], 0, sizeof t->w[i]);
}
static inline int nat_find(const struct NativeAdrenoTurn *t, const void *vm) {
    for (unsigned i = 0; i < NAT_WAITERS; ++i) if (t->w[i].vm == vm) return (int)i;
    return -1;
}
/* The waiter whose switch is next (-1 none): one that waited NAT_FAIR_US (oldest), else the display (oldest), else the oldest. */
static inline int nat_next(const struct NativeAdrenoTurn *t, uint64_t now_us) {
    int fair = -1, display = -1, oldest = -1;
    for (unsigned i = 0; i < NAT_WAITERS; ++i) {
        const struct NativeAdrenoWaiter *w = &t->w[i];
        if (!w->vm) continue;
        if (now_us - w->since_us >= NAT_FAIR_US && (fair < 0 || w->since_us < t->w[fair].since_us)) fair = (int)i;
        if (w->display && (display < 0 || w->since_us < t->w[display].since_us)) display = (int)i;
        if (oldest < 0 || w->since_us < t->w[oldest].since_us) oldest = (int)i;
    }
    return fair >= 0 ? fair : display >= 0 ? display : oldest;
}
/* Before a user submit. vm its address space, idle = the GPU has no job queued. GO: submit on the table; YIELD: the owner's quantum is over
 * and another process waits (busy); SWITCH: this waiter is next: drain the GPU and switch (then nat_switched, or nat_tried on a timeout);
 * WAIT: another waiter is next, or the owner's quantum runs (busy, no drain); FULL: no waiter slot (busy). */
static inline int nat_admit(struct NativeAdrenoTurn *t, const void *vm, const void *current, uint64_t tag, int display, int idle, uint64_t now_us) {
    nat_lapse(t, now_us);
    if (t->owner != current) {t->owner = current; t->owner_since_us = 0; t->owner_tag = 0;}   /* a switch outside the turns (kernel, recovery) */
    if (vm == current) {
        if (now_us - t->owner_since_us < NAT_QUANTUM_US) return NAT_GO;
        return nat_next(t, now_us) >= 0 ? NAT_YIELD : NAT_GO;
    }
    int i = nat_find(t, vm);
    if (i < 0) {
        i = nat_find(t, 0);
        if (i < 0) return NAT_FULL;
        t->w[i].vm = vm; t->w[i].since_us = now_us; t->w[i].waited_us = 0; t->w[i].tag = tag;
    }
    t->w[i].seen_us = now_us; t->w[i].display = display ? 1 : 0;
    if (nat_next(t, now_us) != i) return NAT_WAIT;
    if (!idle && now_us - t->owner_since_us < NAT_QUANTUM_US) return NAT_WAIT;
    return NAT_SWITCH;
}
/* 1 when another waiter has waited longer than vm (vm, chosen now, goes before it: the display's priority, counted). */
static inline int nat_jumped(const struct NativeAdrenoTurn *t, const void *vm) {
    const int i = nat_find(t, vm);
    if (i < 0) return 0;
    for (unsigned k = 0; k < NAT_WAITERS; ++k)
        if (t->w[k].vm && t->w[k].vm != vm && t->w[k].since_us < t->w[i].since_us) return 1;
    return 0;
}
/* vm's switch try took spent_us and did not finish (the GPU did not drain in time). 1 when vm has waited NAT_STARVE_US in total (answer a
 * real error; it stops waiting), else 0 (answer busy). */
static inline int nat_tried(struct NativeAdrenoTurn *t, const void *vm, uint64_t spent_us, uint64_t now_us) {
    const int i = nat_find(t, vm);
    if (i < 0) return 0;
    t->w[i].waited_us += spent_us;
    if (now_us - t->w[i].since_us < NAT_STARVE_US) return 0;
    memset(&t->w[i], 0, sizeof t->w[i]);
    return 1;
}
/* vm's switch happened after spent_us of draining: it owns the table from now. Returns the time all its tries waited (the switch cost). */
static inline uint64_t nat_switched(struct NativeAdrenoTurn *t, const void *vm, uint64_t tag, uint64_t spent_us, uint64_t now_us) {
    uint64_t waited = spent_us;
    const int i = nat_find(t, vm);
    if (i >= 0) {waited += t->w[i].waited_us; memset(&t->w[i], 0, sizeof t->w[i]);}
    t->owner = vm; t->owner_since_us = now_us; t->owner_tag = tag;
    return waited;
}
/* vm is gone: it waits no more and owns nothing. */
static inline void nat_gone(struct NativeAdrenoTurn *t, const void *vm) {
    const int i = nat_find(t, vm);
    if (i >= 0) memset(&t->w[i], 0, sizeof t->w[i]);
    if (t->owner == vm) {t->owner = 0; t->owner_since_us = 0; t->owner_tag = 0;}
}

/* The switch cost per process (60 s row). Bucket b holds waits below 100 us << b (b = 0: under 100 us; the last: 100 us << 14 = 1.6 s and up). */
#define NAT_BUCKETS 16
#define NAT_COSTS 8
struct NativeAdrenoTurnCost {
    uint64_t tag;
    uint64_t switches, submits, max_us, last_submit_ms;
    uint32_t hist[NAT_BUCKETS];
};
static inline unsigned nat_bucket(uint64_t us) {
    unsigned b = 0;
    while (b + 1 < NAT_BUCKETS && us >= (100ull << b)) ++b;
    return b;
}
/* The upper bound (us) of the bucket holding the p-th percentile (p 1..100) of n waits in hist; 0 when n is 0. */
static inline uint64_t nat_percentile(const uint32_t *hist, unsigned p) {
    uint64_t n = 0, seen = 0;
    for (unsigned b = 0; b < NAT_BUCKETS; ++b) n += hist[b];
    if (!n) return 0;
    const uint64_t rank = (n * p + 99) / 100;
    for (unsigned b = 0; b < NAT_BUCKETS; ++b) {
        seen += hist[b];
        if (seen >= rank) return 100ull << b;
    }
    return 100ull << (NAT_BUCKETS - 1);
}
/* The entry for tag (a free one taken; -1 when all are other processes'). */
static inline int nat_cost_slot(struct NativeAdrenoTurnCost *c, uint64_t tag) {
    for (unsigned i = 0; i < NAT_COSTS; ++i) if (c[i].tag == tag) return (int)i;
    for (unsigned i = 0; i < NAT_COSTS; ++i) if (!c[i].tag) {c[i].tag = tag; return (int)i;}
    return -1;
}
static inline void nat_cost_switch(struct NativeAdrenoTurnCost *c, uint64_t tag, uint64_t waited_us) {
    const int i = nat_cost_slot(c, tag);
    if (i < 0) return;
    ++c[i].switches; ++c[i].hist[nat_bucket(waited_us)];
    if (waited_us > c[i].max_us) c[i].max_us = waited_us;
}
static inline void nat_cost_submit(struct NativeAdrenoTurnCost *c, uint64_t tag, uint64_t now_ms) {
    const int i = nat_cost_slot(c, tag);
    if (i >= 0) {++c[i].submits; c[i].last_submit_ms = now_ms;}
}
#endif
