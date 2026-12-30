/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_SUBMIT_H
#define NATIVE_ADRENO_SUBMIT_H
#include "NativeAdrenoRing.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoBusy.h"
#include "NativeAdrenoTurn.h"
#include "NativeAdrenoHang.h"
#include "NativeAdrenoCapture.h"
#include "NativeAdrenoFault.h"

/* IBs of one submission: a whole frame, so the ring prologue (cache flush, idle wait, thread switch) runs once per frame. */
enum : size_t {NativeAdrenoSubmitMaxBuffers=128};
struct NativeAdrenoSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    size_t bytes;      /* Complete indirect-buffer range in bytes. */
};
/* Coherence samples (int-070): [0] submissions sampled; [1..3] the last one's first IB word through the kernel's cacheable alias,
 * through DRAM before and through DRAM after the CPU cache maintenance of every mapped BO (~0 when unreadable); [4] samples whose
 * three values differ and [5..7] the first such sample. */
extern "C" volatile uint32_t native_adreno_coherence[8];
/* The write-combine audit (int-100), see NativeAdrenoSubmit.cpp, and the submission (1-based) that ended the trust; 0 = never. */
extern "C" volatile uint32_t native_adreno_wc_audit[6];
extern "C" volatile uint32_t native_adreno_wc_distrusted;
/* A GPU restart after a hang (NativeAdrenoSubmit::recover): the board resets the GPU and brings the CP up again on the same ring (a6xx_recover
 * and hw_init), calling NativeAdrenoRing::restart(completed) between the reset and its CP init. Nonzero: the GPU could not be restarted. */
typedef IOReturn (*NativeAdrenoRestart)(void *cookie,NativeAdrenoRing *ring,uint32_t completed);
struct NativeAdrenoRecovery {
    uint32_t fence;            /* the fence the GPU hung on */
    uint32_t replayed;         /* submissions given to the ring again after the restart */
    NativeAdrenoVm *guilty;    /* the VM of the hung submission, null when no job held that fence */
    IOReturn status;
};
/* GR-1b (NativeAdrenoHang.h): 1 = the board recovers hangs; 0 (default): nothing below changes anything. */
extern "C" volatile uint32_t native_adreno_recovery_on;
/* [0] alive jobs run, [1] passed, then the last one's value, word, copy, timestamp, us. */
extern "C" volatile uint32_t native_adreno_alive[7];
/* [0] clients banned, [1] hung jobs of a client that is not banned, [2] Busy answers that were real errors without the recovery. */
extern "C" volatile uint32_t native_adreno_bans[3];
/* gr2 (NativeAdrenoCapture.h): NAC_WATCH_* bits; 0 (default): no register is read or written for it, no list is kept. */
extern "C" volatile uint32_t native_adreno_watch;
extern "C" {extern struct NacIo native_adreno_capture_io;extern struct NacLifeLog native_adreno_life;extern struct NacWatch native_adreno_watched;}
/* Each client's queues are one range of the shared queue space: client n owns [n << 32, (n + 1) << 32). */
enum : uint64_t {NativeAdrenoQueueRange=UINT64_C(1)<<32};
struct NativeAdrenoSubmitStats {
    uint32_t submissions,completed,timeouts,poisoned_jobs,hangs,restarts;
    uint32_t killed;   /* gr2: jobs the recovery dropped: neither completed nor outstanding. submissions = completed + killed + outstanding */
    size_t references_held,references_retired,peak_jobs;
};
/* Kernel-side execbuf: turns validated indirect buffers into one ring
 * submission and owns a device reference per distinct buffer until the
 * timestamp fence is actually observed. This is not a userspace ABI and not a
 * scheduler: as many jobs are outstanding as the ring has room for (a full
 * ring answers kIOReturnBusy, as msm waits for ring space), callers serialize
 * every method, and the ring/VM must already be attached to the same live context.
 * Buffers may be sub-ranges of a live VM mapping but never a different IOVA,
 * unmapped handle, table pool or a range that includes unreadable bytes.
 * A failed ring commit that poisons the ring keeps every reference and the
 * submit object unusable; only an independent reset may reclaim them. */
static constexpr uint32_t NativeAdrenoHangChecks=4;
static constexpr uint64_t NativeAdrenoEarlyKickUs=4000;   /* G7f-1d decision 3: the write pointer alone given again after 4 ms */
class NativeAdrenoSubmit final {
    struct Job {
        uint32_t fence=0;
        size_t count=0;
        uint64_t handles[NativeAdrenoSubmitMaxBuffers]{};
        uint64_t queue=0;
        bool active=false;
        uint64_t vm_next=0;   /* NativeAdrenoVm::nextHandle() at submission: a mapping with a handle from it on came later */
        NativeAdrenoVm *vm=nullptr;   /* the GPU address space (process page table) the job's buffers belong to */
        uint32_t context=0;           /* the ring context it ran in (NativeAdrenoRing::useContext) */
        uint64_t tag=0,since_us=0;    /* gr2: who sent it and when (the submit's clock) */
        size_t word_count=0;          /* its ring words (the IB packets), kept to replay it after a GPU restart */
        uint32_t words[NativeAdrenoSubmitMaxBuffers*4+NAH_WAIT_WORDS]{};
    };
    /* The jobs, grown on demand; a job never moves. Iterates as Job &. */
    struct JobList {
        Job **items=nullptr;size_t count=0;
        struct It {Job **at;Job &operator*() const {return **at;}It &operator++() {++at;return *this;}bool operator!=(const It &o) const {return at!=o.at;}};
        It begin() const {return {items};}
        It end() const {return {items+count};}
    } jobs_;
    /* msm hangcheck state: the fence seen at the last check, the progress retries spent on it and the CP state then (a6xx_progress). */
    uint32_t hang_fence_=0,progress_retries_=0,last_cp_[6]{};
    uint32_t still_checks_=0;   /* checks in a row with the fence unchanged, work pending and the CP state not moving */
    bool madeProgress();
    IOReturn oldHangCheck(bool *hung);
    NacSlow slow_{};
    void watch(bool old_says);   /* gr2: the slow-job rows, after each hang check; reads only */
    void slowRow(const NacSlowRow &);
    uint32_t insideJob(const Job &,const NacRegs &,uint64_t *base) const;
    NativeAdrenoVm *vm_=nullptr;   /* the default VM: the kernel's table, installed at bring-up */
    /* Page table switching between processes: mode 0 none (one table for everything), 1 the CPU writes TTBR0 while the GPU is idle,
     * 2 the CP switches in the ring (CP_SMMU_TABLE_UPDATE). table_vm_ is the VM whose table the GPU runs after the queued work. */
    unsigned table_mode_=0;
    NativeAdrenoVm *table_vm_=nullptr;
    void *table_cookie_=nullptr;
    IOReturn (*write_table_)(void *,uint64_t ttbr0)=nullptr;
    IOReturn useVm(NativeAdrenoVm *,const NativeAdrenoRingClock *);
    /* G8b-3 (NativeAdrenoBusy.h): busy instead of a timeout for a switch that could not wait, bounded; fairness for a waiting switch. */
    NativeAdrenoBusy busy_{};
    /* G8b-4 (NativeAdrenoTurn.h): whose turn it is (quantum, the display first, no starvation); tag = the submitting process's name. */
    IOReturn admit(NativeAdrenoVm *,const NativeAdrenoRingClock *,uint64_t tag,bool display);
    IOReturn busy(const NativeAdrenoRingClock *,unsigned kind);
    NativeAdrenoRing *ring_=nullptr;
    NativeAdrenoSubmitStats stats_{};
    void noteStall(uint32_t observed,const NativeAdrenoRingClock *clock);   /* the CP's state for a fence that stopped advancing (native_adreno_stall) */
    bool attached_=false,poisoned_=false;
    uint32_t audit_tick_=0;   /* submissions since attach; every eighth one audits its IB lines */
    /* submit()'s distinct buffers and ring words: too large for the kernel stack at 128 IBs (callers serialize every method) */
    uint64_t scratch_handles_[NativeAdrenoSubmitMaxBuffers]{};
    uint32_t scratch_words_[NativeAdrenoSubmitMaxBuffers*4+NAH_WAIT_WORDS]{};
    unsigned injection_=NAH_OFF;uint32_t injected_fence_=0;NativeAdrenoVm *injected_vm_=nullptr;
    Job *find(uint32_t fence);
    Job *free();
    IOReturn release(Job &);
    IOReturn poison();
public:
    NativeAdrenoSubmit()=default;
    ~NativeAdrenoSubmit()=default;
    NativeAdrenoSubmit(const NativeAdrenoSubmit &)=delete;
    NativeAdrenoSubmit &operator=(const NativeAdrenoSubmit &)=delete;
    IOReturn attach(NativeAdrenoVm *,NativeAdrenoRing *);
    /* Refuses while jobs are outstanding or poisoned; the caller must have
     * stopped the GPU and observed every fence before calling this. */
    IOReturn detach();
    /* queue is bookkeeping for one shared ring; it never reorders or isolates
     * submissions and is validated by the caller's open queue set. */
    IOReturn submit(const NativeAdrenoSubmitBuffer *,size_t,uint64_t queue,
        uint32_t *fence);
    /* The same for the buffers of one process's VM (null: the default VM); with table switching on, the GPU runs the job on that
     * VM's table. The clock is for the CPU switch's wait for the GPU to go idle. */
    IOReturn submit(NativeAdrenoVm *,const NativeAdrenoSubmitBuffer *,size_t,uint64_t queue,uint32_t *fence,
        const NativeAdrenoRingClock *);
    /* Turns on table switching (mode 1 or 2, see table_mode_); write installs a TTBR0 from the CPU (used by mode 1 and to leave a
     * table that is about to be freed). Only with no job outstanding. */
    IOReturn setTableSwitching(unsigned mode,IOReturn (*write)(void *,uint64_t),void *cookie);
    unsigned tableMode() const {return table_mode_;}
    /* Before a VM is freed: waits for every job, and when the GPU's table is that VM's, installs the default table from the CPU. */
    IOReturn forgetVm(NativeAdrenoVm *,const NativeAdrenoRingClock *,uint32_t timeout_us);
    NativeAdrenoVm *defaultVm() const {return vm_;}
    bool queueOutstanding(uint64_t queue) const;
    /* Queues [first, first+count): whether any of their jobs is outstanding, and a wait for every one of them (oldest first) that
     * leaves other queues' jobs alone. Each client of the shared ring owns one such range. */
    bool rangeOutstanding(uint64_t first,uint64_t count) const;
    IOReturn waitRange(uint64_t first,uint64_t count,const NativeAdrenoRingClock *,uint32_t timeout_us);
    /* Retires (without waiting) every job whose fence the CP has already passed, so completed work never pins buffers or
     * job slots just because nobody called wait(). */
    IOReturn retireCompleted();
    /* Waits for every outstanding job in submission order and retires its references. */
    IOReturn waitAll(const NativeAdrenoRingClock *,uint32_t timeout_us);
    /* Polls the CP timestamp; on completion retires every buffer reference. A fence whose job was already retired (by
     * wait or retireCompleted) is checked against the ring and succeeds once the CP has passed it. */
    IOReturn wait(uint32_t fence,const NativeAdrenoRingClock *,uint32_t timeout_us);
    /* Wait for an earlier fence without touching job references; a timeout
     * leaves every job and reference exactly as they were. */
    IOReturn observeFence(uint32_t fence,const NativeAdrenoRingClock *,uint32_t timeout_us);
    /* msm's hangcheck_handler, for the caller to run every DRM_MSM_HANGCHECK_DEFAULT_PERIOD (500 ms): *hung when the ring fence did not move
     * since the last check while work is pending and the CP made no progress either (a6xx_progress: IB1/IB2 base and remaining words, at
     * most DRM_MSM_HANGCHECK_PROGRESS_RETRIES (3) checks in a row on one fence). A hang needs NativeAdrenoHangChecks checks in a row with the
     * fence unchanged, work pending and the CP state not moving (2 s at 500 ms; G7f-1c decision 3). */
    IOReturn hangCheck(bool *hung);
    /* gr2: everything about the job on the hung fence, before the recovery touches it. Reads only, but for the two selectors (NativeAdrenoCapture.h).
     * False: no unfinished job. */
    bool capture(NacCapture *out);
    /* gr2f-log: the record of a memory fault (NativeAdrenoFault.h). regs: what the board read. Reads memory only. part: NAF_WHO first, then NAF_JOB, then
     * NAF_BUFFERS into the same record. False: not attached. */
    bool fault(const NafRegs *regs,NafRecord *out,uint32_t part);
    bool faultWords(NafRecord *o,uint32_t part);
    bool slowLook();                    /* gr2: one look at the job look_fence names */
    bool healthyLook(uint32_t *seen);   /* gr2: the one healthy sample, when a job has just begun */
    const NativeAdrenoVm *jobVm(uint32_t fence) {const Job *job=find(fence);return job?job->vm:nullptr;}
    uint32_t hangStill() const {return still_checks_;}
    /* msm's recover_worker: the job on the hung fence is the guilty one (its VM is marked, NativeAdrenoVm::noteHang), the ring fence
     * moves past it, restart resets the GPU, the guilty job is retired, then every later job is submitted again with its own fence
     * (a job of an unusable VM without its buffers). Callers serialize this with every other method. A failed restart poisons. */
    IOReturn recover(NativeAdrenoRestart restart,void *cookie,const NativeAdrenoRingClock *,NativeAdrenoRecovery *);
    /* GR-1b: the injected hang. arm: the next submission of a WebKit process ends in a wait that never comes true; disarm: not any more
     * (an injected one stays); release: the CPU ends the wait (the way out when nothing recovers it). */
    IOReturn armInjection();
    void disarmInjection() {if(injection_==NAH_ARMED)injection_=NAH_OFF;}
    IOReturn releaseInjection();
    unsigned injection() const {return injection_;}
    uint32_t injectedFence() const {return injected_fence_;}
    const NativeAdrenoVm *injectedVm() const {return injected_vm_;}
    bool poisoned() const {return poisoned_;}
    size_t outstanding() const;
    NativeAdrenoSubmitStats stats() const {return stats_;}
};
#endif
