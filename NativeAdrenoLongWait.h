/* SPDX-License-Identifier: MIT */
/* g9a-nm-fix-1: a fence wait that lasts as long as its caller asked for. Until here the board's pause ended every wait after 50 ms, and NativeMetal took
 * that for a broken GPU (g9a-wait: frames of 95 and 379 ms were lost). The rules:
 *  - the driver's lock is held for one poll only, never over a pause, and a busy lock is not waited for: the next poll tries again;
 *  - the wait ends at once, with an error, when a GPU reset begins, the connection closes, or the board says stop (the service closed, GX lost, the process
 *    dies, the phone shuts down); a fence is not trusted after a reset, the reset counts a killed job's fence as passed;
 *  - Timeout is only ever said after a real poll and after the caller's whole time; a clock that stands still ends the wait as an error.
 *  - the board's look at the GPU's power (registers) happens under the lock, after a poll: a reset holds that lock, so nobody looks during a reset.
 * The hang check has its own thread and never looks at a wait. Plain C++: the device repo's check-long-wait.py runs this very code with real threads. */
#ifndef NATIVE_ADRENO_LONG_WAIT_H
#define NATIVE_ADRENO_LONG_WAIT_H
#include <stdint.h>
enum NativeAdrenoWaitEnd : uint32_t {NAW_GO_ON=0,NAW_DONE,NAW_TIME,NAW_RESET,NAW_CLOSED,NAW_STOPPED,NAW_KILLED,NAW_SHUTDOWN,NAW_CLOCK,NAW_ERROR,NAW_ENDS};
enum : uint32_t {NAW_STILL=2000};   /* pauses without a tick of the clock */
struct NativeAdrenoWaitStats {
    uint64_t waits,longest_us,over50,over100,over500,pauses,busy;   /* busy: polls that found the lock taken */
    uint64_t wrong;                                                 /* -892: Timeout before the caller's time, or a clock that stood still */
    uint64_t ended[NAW_ENDS];
};
/* The board's two calls. pause: waits a little without the lock, then NAW_GO_ON or why to stop (no register). awake: under the lock, after a poll. */
struct NativeAdrenoWaitBoard {uint32_t (*pause)(uint64_t waited_us);uint32_t (*awake)(void);};
/* Host: bool tryLock(), unlock(), bool live(), uint32_t resets() (counts up when a GPU reset begins), int poll() (the core's own zero-timeout wait, under the
 * lock), uint64_t now() (us), uint32_t awake(), uint32_t pause(waited_us) (the board's). timeout: poll's "not yet". */
template<class Host>
uint32_t nativeAdrenoLongWait(Host &h,uint64_t limit_us,int timeout,int *status,uint64_t *waited_us,NativeAdrenoWaitStats *count)
{
    const uint32_t resets=h.resets();
    const uint64_t began=h.now();
    uint64_t last=began,waited=0,pauses=0,busy=0;
    uint32_t still=0,end=NAW_GO_ON;
    *status=timeout;
    while(!end) {
        if(h.resets()!=resets)end=NAW_RESET;
        else if(h.tryLock()) {
            int got=timeout;
            if(h.resets()!=resets)end=NAW_RESET;
            else if(!h.live())end=NAW_CLOSED;
            else if((got=h.poll())==timeout)end=h.awake();
            h.unlock();
            const uint64_t now=h.now();
            waited=now>began?now-began:0;
            if(!end && got!=timeout) {*status=got;end=got?NAW_ERROR:NAW_DONE;}
            else if(!end && waited>=limit_us)end=NAW_TIME;
        } else ++busy;
        if(end)break;
        const uint64_t now=h.now();
        if(now!=last) {last=now;still=0;waited=now>began?now-began:0;}
        else if(++still>=NAW_STILL) {end=NAW_CLOCK;break;}
        ++pauses;
        end=h.pause(waited);
    }
    const uint64_t now=h.now();
    waited=now>began?now-began:0;
    *waited_us=waited;
    if(count) {
        const auto add=[](uint64_t *to,uint64_t n) {__atomic_fetch_add(to,n,__ATOMIC_RELAXED);};
        add(&count->waits,1);add(&count->pauses,pauses);add(&count->busy,busy);add(&count->ended[end<NAW_ENDS?end:uint32_t(NAW_STOPPED)],1);
        if(waited>50000)add(&count->over50,1);
        if(waited>100000)add(&count->over100,1);
        if(waited>500000)add(&count->over500,1);
        if((end==NAW_TIME && waited<limit_us) || end==NAW_CLOCK)add(&count->wrong,1);
        uint64_t most=__atomic_load_n(&count->longest_us,__ATOMIC_RELAXED);
        while(waited>most && !__atomic_compare_exchange_n(&count->longest_us,&most,waited,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
    return end;
}
#endif
