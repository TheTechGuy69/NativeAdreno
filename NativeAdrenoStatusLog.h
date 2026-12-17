/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_STATUS_LOG_H
#define NATIVE_ADRENO_STATUS_LOG_H
/* G8b-1 (UniXNU amethyst PLAN-gpu-G8.md §13.7, KB-1 probe = G7f-2u): per GPU connection, the first non-zero status this driver returned to it
 * (selector, status, time), the last one, and how many there were. KB-1 (App Library search / typing -> SpringBoard respring, metal2vulkan
 * "DeviceLost") needs to know whether the driver refused anything before the client gave up. Timeouts are counted apart and never become the
 * "first error": a fence wait or a scanout wait that times out is the normal answer of a bounded wait (counted, with its time and selector).
 * G8b-2 (amethyst §13.8, the G8b-1 freeze: backboardd stopped calling, and nothing said which call it made last): every connection gets a row
 * at its first call, with the time of its latest call. A row is keyed by the connection object: a later connection at a freed one's
 * address continues its row.
 * G8b-3 (amethyst §13.11): kIOReturnBusy (submit: wait and submit again) is counted apart too, with its time: a busy answer is not an error.
 * Plain C, no locking (the caller holds whatever serialises its calls; a torn read only affects a log row). Diagnostic only: nothing reads it
 * back into the driver. Host-tested by UniXNU-amethyst scripts/log/check-g8b-status.c. */
#include <stdint.h>
#define NASL_ROWS 32u
#define NASL_TIMEOUT 0xe00002d6u   /* kIOReturnTimeout */
#define NASL_BUSY 0xe00002d5u      /* kIOReturnBusy (G8b-3) */
#define NASL_BUSY_METHODS 4u      /* G8b-5 */
struct NativeAdrenoStatusRow {
    uint64_t key;                  /* the connection object (0 = free row) */
    char name[20];                 /* its process */
    uint32_t first_selector, first_status, first_ms;   /* first non-zero, non-timeout status (first_status 0 = none yet) */
    uint32_t last_selector, last_status, last_ms;      /* the latest one */
    uint32_t errors, timeouts, last_timeout_ms, calls;
    uint32_t last_call_ms, last_timeout_selector;     /* G8b-2: the latest call of any kind; the selector of the latest timeout */
    uint32_t printed;              /* errors + timeouts when this row was last printed (the printer's own field) */
    uint32_t busy, last_busy_ms;   /* G8b-3: busy answers, the latest one's time */
    /* G8b-5 (amethyst §13.17): the method of the latest call, and busy answers by method (the NASL_BUSY_METHODS methods with the most; a new
     * method replaces the one with the fewest, its count starting at 1). G8b-4: SpringBoard's 2246 busy answers came from no submit. */
    uint32_t last_call_selector;
    uint32_t busy_selector[NASL_BUSY_METHODS], busy_count[NASL_BUSY_METHODS], busy_ms[NASL_BUSY_METHODS];
};
struct NativeAdrenoStatusLog {
    struct NativeAdrenoStatusRow rows[NASL_ROWS];
    uint32_t used, overflow;       /* rows in use; calls that found no free row */
    uint32_t seq;                  /* bumped by every change a row shows */
};
/* The row of `key`, made on first use with the process name; 0 when all rows are taken (overflow counted once per call). */
static inline struct NativeAdrenoStatusRow *nasl_row(struct NativeAdrenoStatusLog *l, uint64_t key, const char *name) {
    if (!key) return 0;
    for (uint32_t i = 0; i < l->used; ++i) if (l->rows[i].key == key) return &l->rows[i];
    if (l->used >= NASL_ROWS) {++l->overflow; return 0;}
    struct NativeAdrenoStatusRow *r = &l->rows[l->used++];
    __builtin_memset(r, 0, sizeof *r);
    r->key = key;
    for (unsigned i = 0; name && i + 1 < sizeof r->name && name[i]; ++i) r->name[i] = name[i];
    return r;
}
/* Every call's answer (G8b-2: a row from the connection's first call). seq moves with what the rows print (errors, timeouts), not with calls. */
static inline void nasl_note(struct NativeAdrenoStatusLog *l, uint64_t key, const char *name, uint32_t selector, uint32_t status, uint32_t now_ms) {
    struct NativeAdrenoStatusRow *r = nasl_row(l, key, name);
    if (!r) return;
    ++r->calls;
    r->last_call_ms = now_ms;
    r->last_call_selector = selector;
    if (!status) return;
    ++l->seq;
    if (status == NASL_TIMEOUT) {++r->timeouts; r->last_timeout_ms = now_ms; r->last_timeout_selector = selector; return;}
    if (status == NASL_BUSY) {
        ++r->busy; r->last_busy_ms = now_ms;
        unsigned k = 0;
        for (unsigned i = 0; i < NASL_BUSY_METHODS; ++i) {
            if (r->busy_count[i] && r->busy_selector[i] == selector) {k = i; break;}
            if (r->busy_count[i] < r->busy_count[k]) k = i;
        }
        if (!r->busy_count[k] || r->busy_selector[k] != selector) {r->busy_selector[k] = selector; r->busy_count[k] = 0;}
        ++r->busy_count[k]; r->busy_ms[k] = now_ms;
        return;
    }
    ++r->errors;
    if (!r->first_status) {r->first_selector = selector; r->first_status = status; r->first_ms = now_ms;}
    r->last_selector = selector; r->last_status = status; r->last_ms = now_ms;
}
#endif
