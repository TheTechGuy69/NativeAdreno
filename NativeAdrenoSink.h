/* SPDX-License-Identifier: MIT */
/* GR-1a2 (UniXNU-amethyst PLAN-gpu-GR.md, owner 2026-12-23): the sink. Set by the board ONLY after a failed planned GPU reset (never for a
 * normal fault or a WebKit ban: those keep the real device-lost answers). From then on no client call reaches the GPU: submissions get a
 * fence that is complete at once and nothing is written to the ring; waits succeed; maps record the address and touch no page table, TLB or
 * SMMU register; frees of a BO mapped before the sink keep its memory (the GPU's tables still name it), others release it; new BOs come from
 * CPU memory, zeroed, as before (no deferred-free reaping, which would unmap); timestamps come from the CPU clock; closing a queue does not
 * wait for jobs the GPU will never finish. Everything faked is counted (native_adreno_sink_counts): the board's judge counts them and they can
 * never be a pass. The phone restarts 60 s later (the board's H1 halt path). Pure: host-tested by tests/test_sink.cpp. */
#ifndef NATIVE_ADRENO_SINK_H
#define NATIVE_ADRENO_SINK_H
#include <stdint.h>
#include "NativeAdrenoABI.h"
enum {NAS_REAL = 0, NAS_FAKE = 1};
enum {NAS_SUBMITS, NAS_WAITS, NAS_MAPS, NAS_FREES, NAS_FREES_KEPT, NAS_ALLOCS, NAS_TIMESTAMPS, NAS_QUEUES_CLOSED, NAS_COUNTS};
/* Which methods the sink answers itself (everything that could reach the GPU, its ring, its tables or its timer). */
static inline unsigned nas_route(uint32_t sink, uint32_t method)
{
    if (!sink) return NAS_REAL;
    switch (method) {
    case NativeAdrenoMethodSubmit: case NativeAdrenoMethodWaitFence: case NativeAdrenoMethodBoMap: case NativeAdrenoMethodBoFree:
    case NativeAdrenoMethodGetTimestamp: case NativeAdrenoMethodBoAlloc: case NativeAdrenoMethodCloseQueue:
        return NAS_FAKE;
    default:   /* Query, device info, status, metadata, queue creation, CPU maps, imports: CPU-side state only */
        return NAS_REAL;
    }
}
/* The next fake fence after *last (0 is no fence: skipped across the wrap). *last starts at the ring's last submitted fence. */
static inline uint32_t nas_next_fence(uint32_t *last)
{
    uint32_t f = *last + 1u;
    if (!f) f = 1u;
    *last = f;
    return f;
}
/* The GPU's always-on counter runs at 19.2 MHz: 96 ticks per 5 us. */
static inline uint64_t nas_ticks(uint64_t now_us) {return now_us / 5u * 96u + now_us % 5u * 96u / 5u;}
/* A free under the sink: 1 = release the memory (never mapped, or mapped by the sink itself), 0 = keep it (mapped before the sink). */
static inline int nas_free_releases(int mapped_state, uint64_t mapped_handle) {return !mapped_state || !mapped_handle;}
#endif
