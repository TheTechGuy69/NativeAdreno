/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSubmit.h"
#include "AdrenoPM4.h"
#include <IOKit/IOLib.h>
#include <string.h>

/* CP_INDIRECT_BUFFER is opcode 0x3f with a 3-word payload: 64-bit GPU address
 * and IB_SIZE in dwords (bits 0..19), exactly as the pinned adreno_pm4.xml
 * domain states and Linux msm_gem_submit.c converts the userspace byte size. */
enum : uint32_t {SubmitIndirectBuffer=0x3f,SubmitIbWords=3,
    SubmitMaxBuffers=(uint32_t)NativeAdrenoSubmitMaxBuffers,SubmitMaxIbBytes=0xfffffu*4u,
    SubmitAuditBytes=256u*1024u};   /* IB bytes the write-combine audit compares per submission */
extern "C" {volatile uint32_t native_adreno_coherence[8];}
/* IBs per submission: [0] submissions, [1] IBs, [2] the most in one, [3] submissions with more than 16 (one frame was several before). */
extern "C" {volatile uint32_t native_adreno_resets_begun;}   /* g9a-nm-fix-1: a fence wait under way ends with an error when this counts up */
extern "C" {volatile uint32_t native_adreno_recovery_on,native_adreno_alive[7],native_adreno_bans[3];}   /* GR-1b, NativeAdrenoSubmit.h */
extern "C" {volatile uint32_t native_adreno_watch;struct NacIo native_adreno_capture_io;struct NacLifeLog native_adreno_life;struct NacWatch native_adreno_watched;}   /* gr2 */
extern "C" void native_adreno_note_job(const void *vm) __attribute__((weak));   /* NativeAdrenoPublish.cpp: jobs per process */
extern "C" const char *native_adreno_vm_owner(const void *vm) __attribute__((weak));   /* NativeAdrenoPublish.cpp; absent on the host */
extern "C" {volatile uint32_t native_adreno_submit_ibs[4];}
/* The submission (1-based count) at which the write-combine audit found a dirty IB line or failed; 0 = never. */
extern "C" {volatile uint32_t native_adreno_wc_distrusted;}
/* The write-combine audit before each submission while trusted: [0] submissions audited, [1] IB lines compared, [2] dirty lines,
 * [3] stale clean lines, [4] the last audit failure (any failure also ends the trust), [5] pages found back at the default attribute
 * and write-combined again. */
extern "C" {volatile uint32_t native_adreno_wc_audit[6];}
/* Fence waits: [0] calls, [1] timeouts, [2] the fence of the last timed-out wait, [3] the fence value the GPU had written then, [4] the newest fence handed out,
 * [5] the newest completed, [6] waits for a fence no job holds (observeFence path), [7] the last fence refused as never submitted. */
extern "C" {volatile uint32_t native_adreno_fence_wait[8];}
/* The CP's state once a fence stopped advancing (NativeAdrenoRing::stallState): [0] the fence, [1] the timed-out waits of it so far, then
 * the ring's words. Taken at the 10th and again at the 1000th timed-out wait of the fence that is the next to complete. native_adreno_stall_mem
 * holds, from the same moment, the SMMU context's FSR, FAR (lo, hi) and FSYNR0, then for the BR IB1, the BV IB1 and the BV IB2 17 words: the
 * dword index in the IB where the 16 words that follow start (the IB1s are found from the ring packet before each read pointer, so the index
 * counts from the IB's start; for the BV IB2 only the fetch address is known and the index is 0xffff0000 + words before it), then the words.
 * The last 4: the map handle that was next when the stalled job was submitted, then the handles of the mappings under the BR IB1, the BV IB1
 * and the BV IB2 (0: unmapped). A handle at or above the first was mapped after the submission: its memory was freed and reused under the GPU. */
extern "C" {volatile uint32_t native_adreno_stall[2+NativeAdrenoRingStallWords];volatile uint32_t native_adreno_stall_mem[4+3*17+4];}
/* 16 words of the IB at start, from 12 dwords before the dword the thread has reached (size minus what remains). */
static void peekIb(const NativeAdrenoVm *vm,uint64_t start,uint32_t size,uint32_t remaining,volatile uint32_t *slot)
{
    uint32_t words[16]={};
    const uint32_t reached=remaining<=size?size-remaining:0,first=reached>12?reached-12:0;
    if(vm->peekWordsUncached(start+4ull*first,words,16))for(unsigned i=0;i<16;++i)words[i]=0xdeadbeef;
    slot[0]=first;
    for(unsigned i=0;i<16;++i)slot[1+i]=words[i];
}
/* 16 words around a fetch address whose IB start is unknown: from 12 words before it, or nearer when that crosses into no buffer. */
static void peekFetch(const NativeAdrenoVm *vm,uint64_t fetch,volatile uint32_t *slot)
{
    uint32_t words[16]={},before=12;
    while(before && vm->peekWordsUncached(fetch-4*before,words,16))before-=4;
    if(!before && vm->peekWordsUncached(fetch,words,16))for(unsigned i=0;i<16;++i)words[i]=0xdeadbeef;
    slot[0]=0xffff0000u+before;
    for(unsigned i=0;i<16;++i)slot[1+i]=words[i];
}
static uint32_t stall_fence,stall_timeouts,stall_stage;   /* stage: 0 none yet, 1 write pointer given again, 2 translations dropped, 3 bus drained */
static bool stall_kicked;   /* G7f-1d: the early re-kick (write pointer only) ran for this fence */
/* G7f-1d: the early re-kick and its evidence. [0] early kicks, [1] WPTR held the driver's value (the write landed), [2] it held another value
 * (the write was lost), [3] WPTR not readable, [4] stalls that ended before stage 1, [5] the last WPTR read, [6] the driver's value then,
 * [7] the AHB fence status then, [8] early kicks that found the CP clock off (0xdeafbead), [9] stage-1 recoveries after an early kick. */
extern "C" {volatile uint32_t native_adreno_wptr_diag[10];}
/* G7f-1e (PLAN-gpu-G7f.md section 24, P1/P2): the board's power and clock readings, reads only. why: 0 every 64th submission (healthy, just
 * after its write pointer), 1 the early kick (before its write), 2 a stall that ended after the early kick and before stage 1, 3 stage 1 at
 * 50 ms (before its TLBI and kick). Null (host, earlier boards): nothing is read. */
extern "C" {void (*volatile native_adreno_power_probe)(unsigned why);}
static void powerProbe(unsigned why) {void (*probe)(unsigned)=native_adreno_power_probe;if(probe)probe(why);}
static uint64_t stall_began_us,stall_last_us;   /* the fence's first and latest timed-out wait */
/* How long fences stayed pending from their first timed-out wait to their last: [i] under 1 << i ms for i < 7, [7] 64 ms or more. */
extern "C" {volatile uint32_t native_adreno_fence_pending[8];}
/* What the stall handler tried: [0] attempts, [1] the fence of the last attempt, [2] attempts after which that fence completed, [3] the
 * timed-out waits that fence had seen when it did. */
/* [4] bus drains, [5] client halt acknowledge, [6] arbiter halt acknowledge, [7] the fence of the last drain, [8] drains after which that fence completed */
extern "C" {volatile uint32_t native_adreno_unstick[15];}
/* The stall snapshot and stage 3 (G7f-1c-a): [0] snapshots taken, [1] snapshots the board refused (a register outside its read list),
 * [2] the register of the last refusal, [3] bus drains the board refused (the first halt write never reached the bus). */
extern "C" {volatile uint32_t native_adreno_snapshot[4];}
/* G8b-1 (b0, PLAN-gpu-G8 §13.7): at each stall snapshot, the faulting address's buffer in the stalled job's address space: [0] snapshots that
 * looked, [1] found (1) or not (0: no live mapping covers FAR: never mapped, or freed), [2..3] its handle low/high, [4..5] base low/high,
 * [6] KiB, [7] owner context, [8] the VM's next handle (handles count up: a handle at or above the job's vm_next was mapped after submission),
 * [9..10] the job's address space (pointer low/high, matched to a process by native_adreno_vm_owner, NativeAdrenoPublish.cpp). Reads only. */
extern "C" {volatile uint32_t native_adreno_far_buffer[14];}   /* G8b-2: [11] FSR, [12..13] FAR low/high of that snapshot (no fault: FSR 0) */
/* G8b-3 (NativeAdrenoBusy.h): submits answered busy instead of failing. [0] the table switch could not wait the GPU idle, [1] the ring had no
 * room, [2] yielded to a process waiting for its switch, [3] real errors after NATIVE_ADRENO_BUSY_HANG_US without GPU progress, [4] real
 * errors after NATIVE_ADRENO_STARVE_US waiting for a switch, [5] busy streaks a submit ended, [6] the longest such streak (us), [7..9] the
 * last real error: uptime ms, completed fence, last submitted fence, [10] the kind of that error (3 hang, 4 starved), [11] busy answers in
 * the streak running now (0 none). G8b-4 (NativeAdrenoTurn.h): [12] waited for its turn (another waiter next, or the owner's quantum
 * runs; no drain), [13] the display's switch chosen before an older waiter, [14] the owner's submits within its quantum while others
 * waited, [15] no waiter slot. Reads only. */
extern "C" {volatile uint64_t native_adreno_busy[16];}
/* G8b-4: the turns (NativeAdrenoTurn.h; one GPU, one table), the switch cost per process (60 s row, AmethystGpuLive.cpp), the switch being
 * drained now ([0] process tag, 0 none; [1] since, driver ms), and the last 16 submissions ([i][0] fence, [1] process tag, [2] driver ms;
 * native_adreno_recent_count counts them all). Snapshots at an overdue swap and at -816: native_adreno_turn_snapshot. */
extern "C" {struct NativeAdrenoTurn native_adreno_turn;struct NativeAdrenoTurnCost native_adreno_turn_costs[NAT_COSTS];
            volatile uint64_t native_adreno_drain[2];volatile uint64_t native_adreno_recent[16][3];volatile uint32_t native_adreno_recent_count;}
extern "C" uint64_t (*native_adreno_vm_now_us)(void);
extern "C" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) __attribute__((weak));   /* NativeAdrenoPublish.cpp (absent from host harnesses) */
extern "C" bool native_adreno_fences_detail(uint32_t *submitted,uint32_t *retired,uint32_t *detail) __attribute__((weak));   /* G8b-5 */
extern "C" void proc_selfname(char *,int);
/* The IBs of the last submissions: [slot] fence, iova low/high, bytes, then the first 28 dwords of the first IB (read as the kernel maps it). */
extern "C" {volatile uint32_t native_adreno_ib_log[4][4+28];volatile uint32_t native_adreno_ib_log_count;}
extern "C" volatile uint32_t native_adreno_table_switches[8];
IOReturn NativeAdrenoSubmit::poison()
{
    poisoned_=true;return kIOReturnIOError;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::find(uint32_t fence)
{
    if(fence)for(auto &job:jobs_)if(job.active && job.fence==fence)return &job;
    return nullptr;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::free()
{
    for(auto &job:jobs_)if(!job.active)return &job;
    Job **items=IONewData(Job *,jobs_.count+1);
    Job *job=items?new Job:nullptr;
    if(!job) {if(items)IODeleteData(items,Job *,jobs_.count+1);return nullptr;}
    for(size_t i=0;i<jobs_.count;++i)items[i]=jobs_.items[i];
    items[jobs_.count]=job;
    if(jobs_.items)IODeleteData(jobs_.items,Job *,jobs_.count);
    jobs_.items=items;++jobs_.count;
    return job;
}
IOReturn NativeAdrenoSubmit::attach(NativeAdrenoVm *vm,NativeAdrenoRing *ring)
{
    if(attached_ || poisoned_ || vm_ || ring_)return kIOReturnBusy;
    if(!vm || !ring || vm->poisoned() || ring->poisoned())return kIOReturnBadArgument;
    vm_=vm;ring_=ring;attached_=true;stats_={};table_vm_=vm;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::setTableSwitching(unsigned mode,IOReturn (*write)(void *,uint64_t),void *cookie)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(mode>2 || (mode && !write) || outstanding())return kIOReturnBadArgument;
    table_mode_=mode;write_table_=write;table_cookie_=cookie;table_vm_=vm_;
    if(mode==2)ring_->tableInstalled(vm_->ttbr0());
    return kIOReturnSuccess;
}
/* Makes vm the table the GPU runs for the next submission. Mode 1: once every earlier job has finished, the CPU writes TTBR0 (the bank
 * caches translations per ASID, so the switch needs no TLB operation). Mode 2: the ring's next prologue carries the switch, which the CP
 * runs after every earlier submission. */
IOReturn NativeAdrenoSubmit::useVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock)
{
    if(!table_mode_ || vm==table_vm_)return kIOReturnSuccess;
    if(table_mode_==2) {ring_->useTable(vm->ttbr0());table_vm_=vm;return kIOReturnSuccess;}
    if(!clock)return kIOReturnBadArgument;
    IOReturn status=waitAll(clock,2000000);
    if(status)return status;
    status=write_table_(table_cookie_,vm->ttbr0());
    if(status)return poison();
    native_adreno_table_switches[1]=native_adreno_table_switches[1]+1;
    table_vm_=vm;return kIOReturnSuccess;
}
/* G8b-3 (NativeAdrenoBusy.h): a user submit's way onto the table. Kernel submits (no clock) and the ring-switching mode keep useVm as it was.
 * G8b-4 (NativeAdrenoTurn.h): turns instead of G8b-3's reservation: the owner keeps the GPU NAT_QUANTUM_US, the display's switch is chosen
 * first, a waiter of NAT_FAIR_US before it; only the chosen waiter drains the GPU; 5 s waiting in total is a real error (starved). */
IOReturn NativeAdrenoSubmit::admit(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,uint64_t tag,bool display)
{
    if(table_mode_!=1 || !clock || !clock->now_us)return useVm(vm,clock);
    const uint64_t now=clock->now_us(clock->cookie);
    volatile uint64_t *b=native_adreno_busy;
    NativeAdrenoTurn *t=&native_adreno_turn;
    const int turn=nat_admit(t,vm,table_vm_,tag,display,!outstanding(),now);
    if(turn==NAT_GO) {if(vm==table_vm_ && nat_next(t,now)>=0)b[14]=b[14]+1;return kIOReturnSuccess;}
    if(turn==NAT_YIELD)return busy(clock,2);
    if(turn==NAT_WAIT)return busy(clock,12);
    if(turn==NAT_FULL)return busy(clock,15);
    if(display && nat_jumped(t,vm))b[13]=b[13]+1;
    native_adreno_drain[1]=now/1000;native_adreno_drain[0]=tag;
    const IOReturn status=useVm(vm,clock);
    const uint64_t after=clock->now_us(clock->cookie);
    native_adreno_drain[0]=0;
    if(!status) {nat_cost_switch(native_adreno_turn_costs,tag,nat_switched(t,vm,tag,after-now,after));return kIOReturnSuccess;}
    if(status!=kIOReturnTimeout)return status;
    if(nat_tried(t,vm,after-now,after)) {
        if(native_adreno_recovery_on && ring_->currentFence()<ring_->lastSubmitted() && still_checks_) {   /* GR-1b: a stuck job, not starvation */
            native_adreno_bans[2]=native_adreno_bans[2]+1;return busy(clock,0);
        }
        b[4]=b[4]+1;b[7]=after/1000;b[8]=ring_->currentFence();b[9]=ring_->lastSubmitted();b[10]=4;b[11]=0;
        busy_.active=0;
        return kIOReturnTimeout;   /* starved: a real error */
    }
    return busy(clock,0);
}
/* One busy answer of kind k (native_adreno_busy[k]); after NATIVE_ADRENO_BUSY_HANG_US without GPU progress a real error instead. */
IOReturn NativeAdrenoSubmit::busy(const NativeAdrenoRingClock *clock,unsigned kind)
{
    volatile uint64_t *b=native_adreno_busy;
    if(kind<3 || (kind>=12 && kind<16))b[kind]=b[kind]+1;
    if(!clock || !clock->now_us)return kIOReturnBusy;   /* a kernel submit: no clock, no bound (as before G8b-3) */
    const uint64_t now=clock->now_us(clock->cookie);
    const uint64_t stuck=busy_.active?now-busy_.progress_us:0;
    if(native_adreno_busy_step_for(&busy_,ring_->currentFence(),now,native_adreno_recovery_on?NAH_BUSY_US:NATIVE_ADRENO_BUSY_HANG_US)==NATIVE_ADRENO_BUSY) {
        if(stuck>=NATIVE_ADRENO_BUSY_HANG_US && busy_.progress_us!=now)native_adreno_bans[2]=native_adreno_bans[2]+1;   /* GR-1b only */
        b[11]=b[11]+1;return kIOReturnBusy;
    }
    b[3]=b[3]+1;b[7]=now/1000;b[8]=ring_->currentFence();b[9]=ring_->lastSubmitted();b[10]=3;b[11]=0;
    return kIOReturnTimeout;   /* no GPU progress for the bound: a real hang, a real error */
}
IOReturn NativeAdrenoSubmit::forgetVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!vm || vm==vm_)return kIOReturnBadArgument;
    native_adreno_switch_done(&busy_,vm);   /* G8b-3: a gone address space holds no reservation */
    nat_gone(&native_adreno_turn,vm);   /* G8b-4: nor a turn */
    IOReturn status=waitAll(clock,timeout_us);
    if(status)return status;
    if(table_vm_!=vm && !(table_mode_==2 && ring_->table()==vm->ttbr0()))return kIOReturnSuccess;
    /* The GPU is idle and every queued switch has run: the CPU puts the default table back. */
    status=write_table_?write_table_(table_cookie_,vm_->ttbr0()):kIOReturnNotReady;
    if(status)return poison();
    native_adreno_table_switches[1]=native_adreno_table_switches[1]+1;
    if(table_mode_==2)ring_->tableInstalled(vm_->ttbr0());
    table_vm_=vm_;return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::release(Job &job)
{
    IOReturn status=kIOReturnSuccess;
    NativeAdrenoVm *vm=job.vm?job.vm:vm_;
    for(size_t i=0;i<job.count;++i) {
        IOReturn retired=vm->retireJobAfterCompletion(job.handles[i]);
        if(retired)status=retired;else ++stats_.references_retired;
    }
    if(status)return poison();
    if(vm->acquireImported())return poison();
    job={};return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::detach()
{
    if(poisoned_ || outstanding())return kIOReturnBusy;
    if(!attached_)return kIOReturnNotReady;
    attached_=false;vm_=nullptr;ring_=nullptr;return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::queueOutstanding(uint64_t queue) const
{
    return rangeOutstanding(queue,1);
}
bool NativeAdrenoSubmit::rangeOutstanding(uint64_t first,uint64_t count) const
{
    for(const auto &job:jobs_)if(job.active && job.queue-first<count)return true;
    return false;
}
size_t NativeAdrenoSubmit::outstanding() const
{
    size_t count=0;for(const auto &job:jobs_)if(job.active)++count;return count;
}
IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,
    uint64_t queue,uint32_t *fence)
{
    return submit(nullptr,buffers,count,queue,fence,nullptr);
}
IOReturn NativeAdrenoSubmit::submit(NativeAdrenoVm *vm,const NativeAdrenoSubmitBuffer *buffers,size_t count,
    uint64_t queue,uint32_t *fence,const NativeAdrenoRingClock *clock)
{
    if(!fence)return kIOReturnBadArgument;*fence=0;
    if(!vm)vm=vm_;
    NativeAdrenoVm *const vm_=vm;   /* this submission's VM: every vm_ below is the job's own */
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    /* msm_ioctl_gem_submit refuses a VM a hang made unusable. */
    if(vm->unusable())return kIOReturnNotPermitted;
    if(!buffers || !count || count>SubmitMaxBuffers)return kIOReturnBadArgument;
    native_adreno_submit_ibs[0]=native_adreno_submit_ibs[0]+1;native_adreno_submit_ibs[1]=native_adreno_submit_ibs[1]+(uint32_t)count;
    if(count>native_adreno_submit_ibs[2])native_adreno_submit_ibs[2]=(uint32_t)count;
    if(count>16)native_adreno_submit_ibs[3]=native_adreno_submit_ibs[3]+1;
    /* Every buffer is validated against the live VM before any reference. */
    uint64_t *handles=scratch_handles_;size_t handle_count=0;
    uint32_t *words=scratch_words_;size_t word_count=0;
    static_assert(sizeof(scratch_words_)/sizeof(scratch_words_[0])>=SubmitMaxBuffers*(1+SubmitIbWords),"ring words");
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoSubmitBuffer &buffer=buffers[i];
        if(!buffer.handle || !buffer.bytes || (buffer.bytes&3) || buffer.bytes>SubmitMaxIbBytes)
            return kIOReturnBadArgument;
        uint64_t iova=0;size_t bytes=0;unsigned permissions=0;
        IOReturn status=vm_->describe(buffer.handle,&iova,&bytes,&permissions);
        if(status)return status;
        if(!(permissions&ArmSmmu4KRead) || buffer.iova<iova ||
            buffer.iova-iova>bytes || buffer.bytes>bytes-(buffer.iova-iova))return kIOReturnBadArgument;
        uint32_t header=0;
        if(AdrenoPM4Type7(SubmitIndirectBuffer,SubmitIbWords,&header)!=AdrenoPM4Success)
            return poison();
        words[word_count++]=header;
        words[word_count++]=(uint32_t)buffer.iova;
        words[word_count++]=(uint32_t)(buffer.iova>>32);
        words[word_count++]=(uint32_t)(buffer.bytes/4);
        bool known=false;
        for(size_t j=0;j<handle_count;++j)if(handles[j]==buffer.handle) {known=true;break;}
        if(!known)handles[handle_count++]=buffer.handle;
    }
    IOReturn swept=retireCompleted();
    if(swept)return swept;
    Job *job=free();
    if(!job)return kIOReturnNoMemory;
    for(size_t i=0;i<handle_count;++i) {
        IOReturn status=vm_->holdJob(handles[i]);
        if(status) {
            while(i) {vm_->retireJobAfterCompletion(handles[--i]);++stats_.references_retired;}
            return status;
        }
        ++stats_.references_held;
    }
    uint32_t value=0;
    /* int-070: the first IB word as the kernel's cacheable alias and DRAM see it before any maintenance, then DRAM after the CPU
     * caches over every mapped BO are cleaned and invalidated. The board shows the last submission's record on a stall. */
    uint32_t cached=~0u,before=~0u,ignored=0,after=~0u;
    /* Write-combined stores this CPU made before the call (the client's command words) complete before anything below. */
    __asm__ volatile("dsb sy":::"memory");
    /* int-098/099: with write-combined user BOs and no maintenance the CP stopped at the end of the first IB, as in int-065..069 when an
     * IB sat in a CPU cache. While write-combined BOs are trusted, every line of this submission's IBs is compared as a CPU cache and
     * DRAM hold it (bounded). A dirty line means a client view still caches its BOs: maintain every BO from now on, this submission
     * included (the audit already wrote the IB lines back; the rest of the BOs may hold more). */
    if(vm_->writeCombinedTrusted()) {
        /* int-100: the dirty IB page was back at XNU's default (cacheable) attribute. Write-combine every such page again first; the
         * pmap writes its lines back on the way, so the audit below should then find none. */
        uint32_t reset=0;
        IOReturn audited=vm_->reassertWriteCombined(&reset);
        native_adreno_wc_audit[5]=native_adreno_wc_audit[5]+reset;
        uint32_t lines=0,dirty=0,stale=0;size_t budget=SubmitAuditBytes;
        /* The re-assertion above is the correction and runs every time; the audit only detects. It found no dirty line in int-141's
         * 133798 nor in i566's 2765132 (1358 audits of every eighth submission, about 2 ms each under the publish lock, so every eighth
         * frame of every client waited), so only the first 16 submissions are compared now. */
        ++audit_tick_;
        const bool audit_now=audit_tick_<=16;
        if(!audit_now)budget=0;
        for(size_t i=0;i<count && budget && !audited;++i) {   /* a failed re-assertion skips the audit and ends the trust */
            const size_t bytes=buffers[i].bytes<budget?(size_t)buffers[i].bytes:budget;
            audited=vm_->auditRange(buffers[i].iova,bytes,&lines,&dirty,&stale);budget-=bytes;
        }
        if(audit_now && audited!=kIOReturnUnsupported) {   /* no board hook (host): nothing to compare */
            native_adreno_wc_audit[0]=native_adreno_wc_audit[0]+1;
            native_adreno_wc_audit[1]=native_adreno_wc_audit[1]+lines;
            native_adreno_wc_audit[2]=native_adreno_wc_audit[2]+dirty;
            native_adreno_wc_audit[3]=native_adreno_wc_audit[3]+stale;
            if(audited)native_adreno_wc_audit[4]=audited;
        }
        if(dirty || (audited && audited!=kIOReturnUnsupported)) {
            vm_->distrustWriteCombined();
            native_adreno_wc_distrusted=native_adreno_coherence[0]+1;
        }
    }
    /* The coherence sample reads the first IB's word through a fresh uncached mapping before and after the publication: every 64th
     * submission only (two such mappings per submission were CPU time on every frame). */
    static uint32_t coherence_turn;
    const bool sample=!(coherence_turn++&63);
    if(sample)(void)vm_->sampleWord(buffers[0].iova,&cached,&before);
    IOReturn status=vm_->publishMapped();
    if(!status && sample) {
        (void)vm_->sampleWord(buffers[0].iova,&ignored,&after);
        native_adreno_coherence[0]=native_adreno_coherence[0]+1;
        native_adreno_coherence[1]=cached;native_adreno_coherence[2]=before;native_adreno_coherence[3]=after;
        if(cached!=before || before!=after) {
            if(!native_adreno_coherence[4]) {
                native_adreno_coherence[5]=cached;native_adreno_coherence[6]=before;native_adreno_coherence[7]=after;
            }
            native_adreno_coherence[4]=native_adreno_coherence[4]+1;
        }
    }
    /* No TLB invalidation before a submission: a map fills only invalid leaves (no TLB holds an invalid descriptor), an unmap drops
     * its own pages before it returns, and the tables above the leaves never change. The TLBIALL here emptied the GPU's TLB on every
     * submission (10944 in i568), so each frame began with page walks. A stalled fence still invalidates (below). */
    if(status) {
        for(size_t i=0;i<handle_count;++i) {vm_->retireJobAfterCompletion(handles[i]);++stats_.references_retired;}
        return status;
    }
    {
        const uint32_t slot=native_adreno_ib_log_count&3;uint32_t head[28];
        (void)vm_->peekWords(buffers[0].iova,head,28);
        native_adreno_ib_log[slot][0]=ring_->lastSubmitted()+1;native_adreno_ib_log[slot][1]=(uint32_t)buffers[0].iova;
        native_adreno_ib_log[slot][2]=(uint32_t)(buffers[0].iova>>32);native_adreno_ib_log[slot][3]=(uint32_t)buffers[0].bytes;
        for(unsigned i=0;i<28;++i)native_adreno_ib_log[slot][4+i]=head[i];
        native_adreno_ib_log_count=native_adreno_ib_log_count+1;
    }
    char who[20]={};proc_selfname(who,sizeof who);   /* G8b-4: the process, for its turn and the switch cost */
    const uint64_t tag=nat_tag(who);
    status=admit(vm,clock,tag,!strncmp(who,"backboardd",sizeof who));   /* G8b-3: busy instead of a timeout when the switch cannot wait */
    if(status) {
        for(size_t i=0;i<handle_count;++i) {vm_->retireJobAfterCompletion(handles[i]);++stats_.references_retired;}
        return status;
    }
    const size_t plain_words=word_count;
    const bool inject=injection_==NAH_ARMED && native_adreno_recovery_on && nah_target(who);   /* GR-1b */
    if(inject)word_count+=ring_->holdWords(words+word_count);
    status=ring_->submitFramed(words,word_count,&value);
    if(!status && word_count!=plain_words) {injection_=NAH_INJECTED;injected_fence_=value;injected_vm_=vm;}
    if(status) {
        /* A poisoned ring may already have consumed the WPTR write, so the
         * referenced buffers cannot be retired here. */
        if(ring_->poisoned()) {
            *job=Job{};++stats_.poisoned_jobs;
            for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
            job->count=handle_count;job->queue=queue;job->active=true;job->vm_next=vm_->nextHandle();job->vm=vm;
            return poison();
        }
        while(handle_count) {vm_->retireJobAfterCompletion(handles[--handle_count]);++stats_.references_retired;}
        /* No room in the ring yet: the caller waits for an earlier job and submits again (G8b-3: bounded, NativeAdrenoBusy.h). */
        return status==kIOReturnNoResources?busy(clock,1):status;
    }
    for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
    job->count=handle_count;job->fence=value;job->queue=queue;job->active=true;job->vm_next=vm_->nextHandle();job->vm=vm;
    job->context=ring_->context();job->word_count=word_count;
    for(size_t i=0;i<word_count;++i)job->words[i]=words[i];
    ++stats_.submissions;
    {static uint32_t power_turn;if(!(power_turn++&63))powerProbe(0);}
    if(outstanding()>stats_.peak_jobs)stats_.peak_jobs=outstanding();
    *fence=value;
    if(clock && clock->now_us) {   /* G8b-3: a busy streak ends with this submit */
        const uint64_t streak=native_adreno_busy_end(&busy_,clock->now_us(clock->cookie));
        if(streak) {native_adreno_busy[5]=native_adreno_busy[5]+1;if(streak>native_adreno_busy[6])native_adreno_busy[6]=streak;}
        native_adreno_busy[11]=0;
    }
    {   /* G8b-4: the queue as the snapshots see it, and the submits per process */
        const uint64_t us=clock && clock->now_us?clock->now_us(clock->cookie):0,ms=us/1000;
        job->tag=tag;job->since_us=us;
        if(native_adreno_note_job)native_adreno_note_job(vm);
        const uint32_t slot=native_adreno_recent_count&15;
        native_adreno_recent[slot][0]=value;native_adreno_recent[slot][1]=tag;native_adreno_recent[slot][2]=ms;
        native_adreno_recent_count=native_adreno_recent_count+1;
        nat_cost_submit(native_adreno_turn_costs,tag,ms);
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::observeFence(uint32_t fence,const NativeAdrenoRingClock *clock,
    uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!fence)return kIOReturnBadArgument;
    const NativeAdrenoRingFence result=ring_->observeFence(fence,clock,timeout_us,nullptr);
    if(result==NativeAdrenoRingFencePoisoned)return poison();
    if(result==NativeAdrenoRingFenceArgument)return kIOReturnBadArgument;
    if(result==NativeAdrenoRingFenceTimeout)return kIOReturnTimeout;
    return kIOReturnSuccess;
}
/* A stage runs once per stalled fence: when the stage before it has run and the fence has been pending long enough. */
static bool stage_due(uint32_t stage,uint32_t before,uint64_t pending,uint64_t after_us)
{
    return stage==before && pending>=after_us;
}
/* The CP snapshot is taken at 50 ms and at 1 s of one stall. */
static uint32_t stall_snapshots;
static bool snapshot_due(uint32_t *taken,uint64_t pending)
{
    const uint32_t want=pending>=1000000?2:pending>=50000?1:0;
    if(want<=*taken)return false;
    *taken=want;return true;
}
void NativeAdrenoSubmit::noteStall(uint32_t observed,const NativeAdrenoRingClock *clock)
{
    const uint32_t next=observed+1;   /* the fence the CP is working on */
    const uint64_t now=clock && clock->now_us?clock->now_us(clock->cookie):0;
    if(next!=stall_fence) {
        if(stall_timeouts && now) {
            const uint64_t ms=(stall_last_us-stall_began_us)/1000;
            uint32_t bucket=0;while(bucket<7 && ms>=(1ull<<bucket))++bucket;
            native_adreno_fence_pending[bucket]=native_adreno_fence_pending[bucket]+1;
        }
        stall_began_us=now;stall_snapshots=0;
        /* The CP moved on: what the stall that just ended took to clear. [9] first-stage recoveries, [10] second, [11] third, [12] timeouts of the longest. */
        if(stall_stage && stall_timeouts) {
            native_adreno_unstick[8+stall_stage]=native_adreno_unstick[8+stall_stage]+1;
            if(stall_timeouts>native_adreno_unstick[12])native_adreno_unstick[12]=stall_timeouts;
        }
        if(stall_kicked && !stall_stage && stall_timeouts) {native_adreno_wptr_diag[4]=native_adreno_wptr_diag[4]+1;powerProbe(2);}
        stall_fence=next;stall_timeouts=0;stall_stage=0;stall_kicked=false;
    }
    stall_last_us=now;
    const uint64_t pending=now-stall_began_us;
    /* A fence that stops while the CP sits idle with work in the ring (int-317 hung with RBBM idle, RPTR short of WPTR, both threads at the same
     * cache clean) is nearly always a write pointer the CP never took: giving it again after a few waits ends it in a couple of milliseconds
     * (i343: 206 of 213 stalls ended at the second stage, 60 to 85 ms each, most of it the 100 waits before the write). After 10 waits now:
     * i469 stalled 143 times in about 200 s, each a visible hitch. The same value written again changes nothing when the CP is busy. */
    /* After 10 waits the translations are dropped and the write pointer is given again. i494/i495 measured what ends these: a job lasts about
     * 5 ms against 1 ms waits, so most "stalls" are ordinary jobs still running; the write pointer is never dropped (fenced writes saw no
     * drop) and invalidating at map time changed nothing. i553: the handler ran on 6712 of 6911 jobs. It now waits for 50 ms without
     * progress, measured in time (a timed-out wait is one poll, 100 us or less), and so does the snapshot below. */
    /* G7f-1d: after NativeAdrenoEarlyKickUs without progress the write pointer alone is given again (one register write; the same value
     * changes nothing when the CP is busy), after reading what WPTR holds: the driver's value means the write landed and the CP did not act. */
    if(now && !stall_stage && !stall_kicked && pending>=NativeAdrenoEarlyKickUs) {
        uint32_t e[4]={};
        stall_kicked=true;
        native_adreno_wptr_diag[0]=native_adreno_wptr_diag[0]+1;
        if(ring_->wptrEvidence(e)) native_adreno_wptr_diag[3]=native_adreno_wptr_diag[3]+1;
        else {
            if(e[0]==e[1])native_adreno_wptr_diag[1]=native_adreno_wptr_diag[1]+1;
            else native_adreno_wptr_diag[2]=native_adreno_wptr_diag[2]+1;
            if(e[3]==0xdeafbeadu)native_adreno_wptr_diag[8]=native_adreno_wptr_diag[8]+1;
            native_adreno_wptr_diag[5]=e[0];native_adreno_wptr_diag[6]=e[1];native_adreno_wptr_diag[7]=e[2];
        }
        powerProbe(1);
        (void)ring_->kick();
    }
    if(now && stage_due(stall_stage,0,pending,50000)) {
        if(stall_kicked)native_adreno_wptr_diag[9]=native_adreno_wptr_diag[9]+1;
        powerProbe(3);
        native_adreno_unstick[0]=native_adreno_unstick[0]+1;native_adreno_unstick[1]=stall_fence;stall_stage=1;
        (void)vm_->invalidateTlb();(void)ring_->kick();
    }
    /* Still stopped well after that: the way a6xx drains the bus before a reset, which lets a write that was never acknowledged end. */
    if(now && stage_due(stall_stage,1,pending,200000)) {
        uint32_t ack[2]={};
        native_adreno_unstick[4]=native_adreno_unstick[4]+1;native_adreno_unstick[7]=stall_fence;stall_stage=3;
        if(ring_->drainBus(ack)==kIOReturnNotPermitted)native_adreno_snapshot[3]=native_adreno_snapshot[3]+1;
        native_adreno_unstick[5]=ack[0];native_adreno_unstick[6]=ack[1];
    }
    ++stall_timeouts;
    if(!now || !snapshot_due(&stall_snapshots,pending))return;
    uint32_t words[NativeAdrenoRingStallWords]={},fault[4]={};
    if(ring_->stallState(words)) {native_adreno_snapshot[1]=native_adreno_snapshot[1]+1;native_adreno_snapshot[2]=words[0];return;}
    native_adreno_snapshot[0]=native_adreno_snapshot[0]+1;
    (void)vm_->faultState(fault);
    for(uint32_t i=0;i<4;++i)native_adreno_stall_mem[i]=fault[i];
    {   /* G8b-1 (b0) */
        const Job *faulted=find(next);
        const NativeAdrenoVm *in=faulted && faulted->vm?faulted->vm:vm_;
        uint64_t handle=0,base=0,bytes=0;uint32_t owner=0;
        const uint64_t far=(uint64_t)fault[2]<<32|fault[1];
        const bool found=in->mappingAt(far,&handle,&base,&bytes,&owner);
        volatile uint32_t *f=native_adreno_far_buffer;
        f[0]=f[0]+1;f[1]=found?1:0;f[2]=(uint32_t)handle;f[3]=(uint32_t)(handle>>32);f[4]=(uint32_t)base;f[5]=(uint32_t)(base>>32);
        f[6]=(uint32_t)(bytes>>10);f[7]=owner;f[8]=(uint32_t)in->nextHandle();
        f[9]=(uint32_t)(uintptr_t)in;f[10]=(uint32_t)((uint64_t)(uintptr_t)in>>32);
        f[11]=fault[0];f[12]=fault[1];f[13]=fault[2];
    }
    uint64_t ib=0;uint32_t size=0;
    /* The IBs are the stalled job's: read them through its address space (the kernel's maps none of a client's BOs). */
    const Job *job=find(next);
    const NativeAdrenoVm *space=job && job->vm?job->vm:vm_;
    if(!ring_->ibBefore(words[8],&ib,&size))peekIb(space,ib,size,words[12],&native_adreno_stall_mem[4]);
    else peekFetch(space,(uint64_t)words[11]<<32|words[10],&native_adreno_stall_mem[4]);
    if(!ring_->ibBefore(words[16],&ib,&size))peekIb(space,ib,size,words[18],&native_adreno_stall_mem[4+17]);
    else peekFetch(space,(uint64_t)words[11]<<32|words[17],&native_adreno_stall_mem[4+17]);   /* BV IB1 base: the low word only */
    peekFetch(space,(uint64_t)words[21]<<32|words[20],&native_adreno_stall_mem[4+34]);
    {
        uint64_t brIb=(uint64_t)words[11]<<32|words[10],bvIb=(uint64_t)words[11]<<32|words[17];
        if(!ring_->ibBefore(words[8],&ib,&size))brIb=ib;
        if(!ring_->ibBefore(words[16],&ib,&size))bvIb=ib;
        native_adreno_stall_mem[55]=job?(uint32_t)job->vm_next:0;
        native_adreno_stall_mem[56]=(uint32_t)space->handleAt(brIb);
        native_adreno_stall_mem[57]=(uint32_t)space->handleAt(bvIb);
        native_adreno_stall_mem[58]=(uint32_t)space->handleAt((uint64_t)words[21]<<32|words[20]);
    }
    for(uint32_t i=0;i<NativeAdrenoRingStallWords;++i)native_adreno_stall[2+i]=words[i];
    native_adreno_stall[1]=stall_timeouts;
    native_adreno_stall[0]=next;
}
IOReturn NativeAdrenoSubmit::wait(uint32_t fence,const NativeAdrenoRingClock *clock,
    uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    Job *job=find(fence);
    uint32_t observed=0;
    native_adreno_fence_wait[0]=native_adreno_fence_wait[0]+1;native_adreno_unstick[13]=timeout_us;
    if(!job) {
        native_adreno_fence_wait[6]=native_adreno_fence_wait[6]+1;
        const NativeAdrenoRingFence passed=ring_->observeFence(fence,clock,timeout_us,&observed);
        if(passed==NativeAdrenoRingFencePoisoned)return poison();
        if(passed==NativeAdrenoRingFenceArgument) {native_adreno_fence_wait[7]=fence;return kIOReturnBadArgument;}
        if(passed==NativeAdrenoRingFenceTimeout) {
            ++stats_.timeouts;
            native_adreno_fence_wait[1]=native_adreno_fence_wait[1]+1;native_adreno_fence_wait[2]=fence;native_adreno_fence_wait[3]=observed;
            native_adreno_fence_wait[4]=ring_->lastSubmitted();native_adreno_fence_wait[5]=ring_->completedFence();
            noteStall(observed,clock);
            return kIOReturnTimeout;
        }
        return kIOReturnSuccess;
    }
    const NativeAdrenoRingFence result=ring_->wait(fence,clock,timeout_us,&observed);
    if(result==NativeAdrenoRingFencePoisoned)return poison();
    if(result==NativeAdrenoRingFenceArgument) {native_adreno_fence_wait[7]=fence;return kIOReturnBadArgument;}
    if(result==NativeAdrenoRingFenceTimeout) {
        ++stats_.timeouts;
        native_adreno_fence_wait[1]=native_adreno_fence_wait[1]+1;native_adreno_fence_wait[2]=fence;native_adreno_fence_wait[3]=observed;
        native_adreno_fence_wait[4]=ring_->lastSubmitted();native_adreno_fence_wait[5]=ring_->completedFence();
        noteStall(observed,clock);
        return kIOReturnTimeout;
    }
    IOReturn status=release(*job);
    if(status)return status;
    ++stats_.completed;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::waitAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    while(outstanding()) {
        Job *oldest=nullptr;
        for(auto &job:jobs_)if(job.active && (!oldest || job.fence-oldest->fence>0x80000000u))oldest=&job;
        const IOReturn status=wait(oldest->fence,clock,timeout_us);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::waitRange(uint64_t first,uint64_t count,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    while(rangeOutstanding(first,count)) {
        Job *oldest=nullptr;
        for(auto &job:jobs_)if(job.active && job.queue-first<count && (!oldest || job.fence-oldest->fence>0x80000000u))oldest=&job;
        const IOReturn status=wait(oldest->fence,clock,timeout_us);
        if(status)return status;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::retireCompleted()
{
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    for(auto &job:jobs_) {
        if(!job.active)continue;
        const NativeAdrenoRingFence state=ring_->observeFence(job.fence,nullptr,0,nullptr);
        if(state==NativeAdrenoRingFencePoisoned)return poison();
        if(state!=NativeAdrenoRingFenceComplete)continue;
        const IOReturn status=release(job);
        if(status)return status;
        ++stats_.completed;
    }
    return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::madeProgress()
{
    if(progress_retries_>=3)return false;
    uint32_t state[6]={};
    if(ring_->progressState(state))return false;
    bool progress=false;
    for(unsigned i=0;i<6;++i)if(state[i]!=last_cp_[i])progress=true;
    for(unsigned i=0;i<6;++i)last_cp_[i]=state[i];
    if(!progress)return false;
    ++progress_retries_;
    return true;
}
IOReturn NativeAdrenoSubmit::armInjection()
{
    if(!attached_ || poisoned_ || !native_adreno_recovery_on)return kIOReturnNotReady;
    uint32_t words[NAH_WAIT_WORDS]={};
    if(injection_>=NAH_INJECTED || ring_->holdWords(words)!=NAH_WAIT_WORDS)return kIOReturnBusy;   /* a released wait's word is 1: it would hold nothing */
    injection_=NAH_ARMED;injected_fence_=0;injected_vm_=nullptr;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::releaseInjection()
{
    if(injection_!=NAH_INJECTED)return kIOReturnNotReady;
    const IOReturn status=ring_->releaseHold();
    if(!status)injection_=NAH_RELEASED;
    return status;
}
IOReturn NativeAdrenoSubmit::hangCheck(bool *hung)
{
    const IOReturn status=oldHangCheck(hung);
    if(!status && native_adreno_watch)watch(*hung);
    return status;
}
IOReturn NativeAdrenoSubmit::oldHangCheck(bool *hung)
{
    if(!hung)return kIOReturnBadArgument;*hung=false;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    const uint32_t last=ring_->lastSubmitted();
    if(!last)return kIOReturnSuccess;
    uint32_t fence=0;
    if(ring_->observeFence(last,nullptr,0,&fence)==NativeAdrenoRingFencePoisoned)return poison();
    if(fence!=hang_fence_) {hang_fence_=fence;progress_retries_=0;still_checks_=0;return kIOReturnSuccess;}
    if(fence>=last) {still_checks_=0;return kIOReturnSuccess;}
    /* The CP state moved: the count starts again (at most three times on one fence, msm's progress retries). */
    if(madeProgress()) {still_checks_=0;return kIOReturnSuccess;}
    if(++still_checks_<NativeAdrenoHangChecks)return kIOReturnSuccess;
    still_checks_=0;progress_retries_=0;++stats_.hangs;*hung=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::recover(NativeAdrenoRestart restart,void *cookie,const NativeAdrenoRingClock *clock,
    NativeAdrenoRecovery *out)
{
    if(!out)return kIOReturnBadArgument;*out={};
    if(!attached_)return kIOReturnNotReady;
    if(!restart)return kIOReturnUnsupported;
    native_adreno_resets_begun=native_adreno_resets_begun+1;
    const uint32_t last=ring_->lastSubmitted();
    uint32_t fence=0;
    if(ring_->fenceValue(&fence) || fence>last)return poison();
    /* What already completed retires as usual. */
    for(auto &job:jobs_)if(job.active && job.fence<=fence) {
        IOReturn status=release(job);if(status)return status;
        ++stats_.completed;
    }
    const uint32_t hung=fence<last?fence+1:fence;
    Job *guilty=fence<last?find(hung):nullptr;
    out->fence=hung;
    if(guilty) {
        NativeAdrenoVm *vm=guilty->vm?guilty->vm:vm_;
        vm->noteHang(vm!=vm_);out->guilty=vm;
        if(native_adreno_recovery_on) {   /* GR-1b: the owner of the hung job alone loses its device */
            const char *owner=vm==vm_ || !native_adreno_vm_owner?nullptr:native_adreno_vm_owner(vm);
            const bool ban=nah_bannable(owner);
            if(ban)vm->ban();
            native_adreno_bans[ban?0:1]=native_adreno_bans[ban?0:1]+1;
        }
    }
    IOReturn status=restart(cookie,ring_,hung);
    out->status=status;
    if(status)return poison();
    poisoned_=false;hang_fence_=hung;progress_retries_=0;still_checks_=0;busy_.active=0;
    if(injection_==NAH_INJECTED)injection_=NAH_OFF;
    if(guilty) {
        NacSlowRow row;
        if(native_adreno_watch && nac_slow_end(&slow_,native_adreno_vm_now_us?native_adreno_vm_now_us():0,2,&row))slowRow(row);
        status=release(*guilty);if(status)return status;
        ++stats_.killed;
    }
    /* The GPU is idle after the restart's CP init: the CPU installs the kernel table, and each replayed job switches to its own. */
    if(table_mode_) {
        if(!write_table_ || write_table_(table_cookie_,vm_->ttbr0()))return poison();
        if(table_mode_==2)ring_->tableInstalled(vm_->ttbr0());
        table_vm_=vm_;
    }
    if(native_adreno_recovery_on) {   /* GR-1b: our own job first; no client's job runs on a GPU that did not answer it */
        uint32_t detail[5]={};
        native_adreno_alive[0]=native_adreno_alive[0]+1;
        status=ring_->alive(clock,NAH_ALIVE_US,detail);
        for(unsigned i=0;i<5;++i)native_adreno_alive[2+i]=detail[i];
        if(status) {out->status=status;(void)poison();return status;}
        native_adreno_alive[1]=native_adreno_alive[1]+1;
    }
    uint32_t nop=0;
    if(AdrenoPM4Type7(0x10,0,&nop)!=AdrenoPM4Success)return poison();   /* CP_NOP */
    for(uint32_t next=hung+1;next && next<=last;++next) {
        Job *job=find(next);
        NativeAdrenoVm *vm=job && job->vm?job->vm:vm_;
        const bool run=job && !vm->unusable() && job->word_count;
        if(table_mode_==1 && vm!=table_vm_) {
            /* GR-1b: useVm would wait for every outstanding job, the ones not replayed yet included: with a job queued behind the hung one the
             * recovery itself failed. Only what this loop submitted can finish. */
            if(next-1>hung)status=wait(next-1,clock,2000000);
            if(!status)status=write_table_(table_cookie_,vm->ttbr0());
            if(!status) {native_adreno_table_switches[1]=native_adreno_table_switches[1]+1;table_vm_=vm;}
        } else status=useVm(vm,clock);
        if(status)return poison();
        ring_->useContext(job?job->context:0);
        uint32_t value=0;
        status=ring_->submitFramed(run?job->words:&nop,run?job->word_count:1,&value);
        if(status || value!=next)return poison();
        ++out->replayed;
    }
    ++stats_.restarts;
    return kIOReturnSuccess;
}
/* gr2. Which of the job's buffers the CP is in: bit 0 by the IB1 registers, bit 1 by the SQE debug words; 0 neither. */
uint32_t NativeAdrenoSubmit::insideJob(const Job &job,const NacRegs &r,uint64_t *base) const
{
    uint32_t by=0;
    for(unsigned source=0;source<2;++source)for(unsigned p=0;p<2;++p) {
        const NacPos at=nac_pos(&r.pipe[p],1,source);
        for(size_t i=0;i+3<job.word_count;i+=4) {
            const uint64_t iova=nac_u64(job.words+i+1),bytes=4ull*(job.words[i+3]&0xfffffu);
            if(((job.words[i]>>16)&0x7f)==SubmitIndirectBuffer && at.base>=iova && at.base<iova+bytes) {by|=1u<<source;*base=at.base;}
        }
    }
    return by;
}
void NativeAdrenoSubmit::slowRow(const NacSlowRow &row)
{
    NacWatch *w=&native_adreno_watched;
    w->slow[w->slow_count%NAC_SLOW_ROWS]=row;w->slow_count=w->slow_count+1;
    if(row.end==1 && row.new_ms)w->wrong=w->wrong+1;
}
/* After each hang check. Never writes a register: it only says which job is slow (look_fence); the board decides when to look. */
void NativeAdrenoSubmit::watch(bool old_says)
{
    if(!(native_adreno_watch&NAC_WATCH_SHADOW))return;
    const NacIo *io=&native_adreno_capture_io;
    const uint64_t now=native_adreno_vm_now_us?native_adreno_vm_now_us():0;
    uint32_t done=0,int0=0;
    if(!now || ring_->fenceValue(&done))return;
    const uint32_t last=ring_->lastSubmitted(),next=done<last?done+1:0;
    const Job *job=find(next);
    const bool int_ok=next && io->read && !io->read(NAC_INT0,&int0);
    NacSlowRow row;
    if(nac_slow_step(&slow_,now,next,job?job->tag:0,old_says,int_ok,int0,&row))slowRow(row);
    native_adreno_watched.look_fence=nac_slow_wants(&slow_);
}
/* One look at the slow job (3 selector writes). False: it is no longer the one, or it finished; nothing touched. */
bool NativeAdrenoSubmit::slowLook()
{
    const uint64_t now=native_adreno_vm_now_us?native_adreno_vm_now_us():0;
    uint32_t done=0;
    if(!now || !attached_ || poisoned_ || !(native_adreno_watch&NAC_WATCH_SHADOW) || !nac_slow_wants(&slow_) || ring_->fenceValue(&done) || done+1!=slow_.fence)return false;
    NacRegs r;
    (void)nac_read_regs(&native_adreno_capture_io,&r,0);
    nac_slow_look(&slow_,now,r.ok,r.ok?nac_position(&r):0);
    native_adreno_watched.look_fence=nac_slow_wants(&slow_);
    native_adreno_watched.looks=native_adreno_watched.looks+1;
    if(r.left)native_adreno_watched.left=native_adreno_watched.left+1;
    return true;
}
/* The one healthy sample: only when the job before has just finished (*seen: the fence at the last call), so this one has just begun. False:
 * not now, nothing touched; call again. */
bool NativeAdrenoSubmit::healthyLook(uint32_t *seen)
{
    uint32_t done=0,after=0;
    if(!attached_ || poisoned_ || !(native_adreno_watch&NAC_WATCH_CAPTURE) || native_adreno_watched.sample.done || ring_->fenceValue(&done))return false;
    const uint32_t before=*seen;*seen=done;
    const uint32_t last=ring_->lastSubmitted();
    if(!before || done==before || done>=last)return false;
    const Job *job=find(done+1);
    if(!job || !job->vm)return false;
    NacRegs r;
    (void)nac_read_regs(&native_adreno_capture_io,&r,1);
    const bool running=!ring_->fenceValue(&after) && after==done;
    uint64_t base=0;uint32_t inside=0;
    for(uint32_t f=done+1;r.ok && !inside && f && f<=last;++f)if(const Job *j=find(f))inside=insideJob(*j,r,&base);
    for(unsigned p=0;r.ok && !inside && p<2;++p) {   /* between two jobs the registers still name the last buffer */
        const NacPos at=nac_pos(&r.pipe[p],1,0);
        if(at.base && job->vm->handleAt(at.base)) {inside=4;base=at.base;}
    }
    nac_sample_set(&native_adreno_watched.sample,&r,inside,done+1,base,running);
    return true;
}
bool NativeAdrenoSubmit::capture(NacCapture *o)
{
    if(!o)return false;
    memset(o,0,sizeof *o);
    if(!attached_ || poisoned_ || !(native_adreno_watch&NAC_WATCH_CAPTURE))return false;
    const uint64_t now=native_adreno_vm_now_us?native_adreno_vm_now_us():0;
    if(ring_->fenceValue(&o->done))return false;
    o->last=ring_->lastSubmitted();
    if(o->done>=o->last)return false;
    o->fence=o->done+1;
    const Job *job=find(o->fence);
    /* The registers first: twice, 1 ms apart. The fault record is only read (endFault clears it later). */
    const NacIo *io=&native_adreno_capture_io;
    (void)nac_read_regs(io,&o->regs[0],1);IODelay(1000);(void)nac_read_regs(io,&o->regs[1],1);
    const NativeAdrenoVm *const own=job && job->vm?job->vm:vm_;
    o->fault_ok=!own->faultState(o->fault);
    for(uint32_t f=o->fence;f && f<=o->last && o->jobs<NAC_JOBS;++f) {
        const Job *j=find(f);auto &row=o->job[o->jobs++];
        row.fence=f;row.tag=j?j->tag:0;row.ibs=j?(uint32_t)(j->word_count/4):0;row.age_ms=j && j->since_us && now>j->since_us?(uint32_t)((now-j->since_us)/1000):0;
    }
    for(uint32_t k=native_adreno_recent_count,n=0;k && n<16;++n) {   /* the newest submission before it */
        const volatile uint64_t *r=native_adreno_recent[--k&15];
        if((int32_t)((uint32_t)r[0]-o->fence)<0) {o->before_fence=(uint32_t)r[0];o->before_tag=r[1];break;}
    }
    if(job) {
        o->tag=job->tag;o->age_ms=o->job[0].age_ms;o->vm=own;o->sent_ms=job->since_us/1000;
        for(size_t i=0;i+3<job->word_count;i+=4) {
            if(((job->words[i]>>16)&0x7f)!=SubmitIndirectBuffer)break;   /* the injected wait */
            if(o->ib_count<NAC_IBS) {
                auto &ib=o->ib[o->ib_count];ib.iova=nac_u64(job->words+i+1);ib.words=job->words[i+3]&0xfffffu;ib.live=own->handleAt(ib.iova)!=0;
            }
            ++o->ib_count;
        }
    }
    /* The words where each pipe is: the ring, then every IB level, as the registers and as the debug words say. */
    const NacRegs &r=o->regs[0];
    for(unsigned p=0;r.ok && p<2;++p)for(unsigned level=0;level<4;++level)for(unsigned source=0;source<(level?2u:1u);++source) {
        NacWindow &w=o->window[o->windows++];
        w.pipe=p;w.level=level;w.source=source;w.at=w.before=-1;
        if(!level) {
            const uint32_t rptr=r.pipe[p].reg[p?2:0];
            w.pos.reached=rptr;w.first=rptr-NAC_BACK;w.stop=NAC_BACK;
            if(!ring_->peekRing(rptr-NAC_BACK,w.word,NAC_WORDS))continue;
            w.n=NAC_WORDS;
        } else {
            w.pos=nac_pos(&r.pipe[p],level,source);
            if(!w.pos.base || (w.pos.base&3))continue;
            uint64_t handle=0,base=0,bytes=0;uint32_t owner=0;
            const uint64_t reached=w.pos.base+4ull*w.pos.reached;
            if(!own->mappingAt(w.pos.reached?reached-4:reached,   /* read to its end: the address after it may be no buffer */
                &handle,&base,&bytes,&owner))continue;
            const uint64_t back=reached-base<4*NAC_BACK?reached-base:4*NAC_BACK,room=(base+bytes-(reached-back))/4;
            w.first=reached-back;w.stop=(uint32_t)(back/4);
            const uint32_t n=room<NAC_WORDS?(uint32_t)room:NAC_WORDS;
            if(!n || own->peekWordsUncached(w.first,w.word,n)) {w.unread=1;continue;}
            w.n=n;
        }
        w.ok=1;nac_find(w.word,w.n,w.stop<w.n?w.stop:w.n-1,&w.at,&w.before);
        /* A wait there, or right before: the CP has read past a packet it still works on. */
        NacWait wait;
        if(!nac_wait(w.word,w.n,w.at,&wait) && !nac_wait(w.word,w.n,w.before,&wait))continue;
        bool known=false;
        for(uint32_t i=0;i<o->waits;++i)if(!memcmp(&o->wait[i].w,&wait,sizeof wait))known=true;
        if(known || o->waits>=NAC_WAITS)continue;
        NacWaitFact &f=o->wait[o->waits++];
        f.window=o->windows-1;f.w=wait;f.cpu=f.ram=0xffffffffu;
        if(wait.kind==2)continue;
        uint32_t map_owner=0;
        f.live=own->mappingAt(wait.at,&f.handle,&f.base,&f.bytes,&map_owner);
        if(!f.live && ring_->peekFence(wait.at,&f.cpu)) {   /* the driver's own fence page: no process buffer */
            f.live=2;f.over=nac_wait_over(&wait,f.cpu)?1u:0u;
        } else if(f.live) {
            f.late=job && f.handle>=job->vm_next;
            if(!own->sampleWord(wait.at,&f.cpu,&f.ram))f.over=(nac_wait_over(&wait,f.cpu)?1u:0u)|(nac_wait_over(&wait,f.ram)?2u:0u);
        }
        f.history=(uint32_t)nac_life_at(&native_adreno_life,own,wait.at,&f.last);
    }
    /* gr2c: BV's buffer from its start (or the last NAC_LEAD words before its place), then the state groups set there. Its deepest level that is mapped. */
    for(unsigned level=3;r.ok && level && !o->lead_at;--level) {
        const NacPos at=nac_pos(&r.pipe[1],level,0);
        if(!at.base || (at.base&3) || !at.reached || !own->handleAt(at.base))continue;
        const uint32_t n=at.reached<NAC_LEAD?at.reached:NAC_LEAD;
        o->lead_base=at.base;o->lead_at=at.base+4ull*(at.reached-n);
        if(own->peekWordsUncached(o->lead_at,o->lead,n)) {o->lead_unread=1;break;}
        o->lead_n=n;nac_groups(o->lead,n,o->group,&o->groups_known);
        for(NacGroup &g:o->group)if(g.set) {
            const uint32_t words=(g.header&0xffffu)<NAC_GROUP_WORDS?g.header&0xffffu:NAC_GROUP_WORDS;
            if(own->peekWordsUncached(g.at,g.word,words))g.unread=1;else g.n=words;
        }
    }
    if(job) {
        const NacJobId id{own,o->fence,job->vm_next,job->since_us/1000};
        nac_life_view(&native_adreno_life,&id,&o->life);
    }
    o->ok=r.ok && job;
    return true;
}
/* gr2f-log: called once, for a fault the board found. The job: the oldest unfinished one whose page table the hardware held at the fault, else the oldest. */
extern "C" {volatile uint32_t native_adreno_stall_fault[32];}   /* the newer upstream driver's name and layout (naf_stall_fault) */
bool NativeAdrenoSubmit::fault(const NafRegs *regs,NafRecord *o,uint32_t part)
{
    if(!regs || !o || part>=NAF_PARTS)return false;
    if(part!=NAF_WHO)return attached_ && faultWords(o,part);
    memset(o,0,sizeof *o);o->regs=*regs;
    if(!attached_)return false;
    const uint64_t from=native_adreno_vm_now_us?native_adreno_vm_now_us():0,far=naf_far(regs);
    const bool read=!ring_->fenceValue(&o->done);
    o->last=ring_->lastSubmitted();o->table=(uint64_t)regs->ttbr_hi<<32|regs->ttbr_lo;
    const Job *job=nullptr;
    for(uint32_t f=o->done+1;read && f && f<=o->last;++f) {
        const Job *j=find(f);
        if(!j || !j->vm)continue;
        ++o->waiting;
        if(!job)job=j;
        if(!o->same_table && o->table && j->vm->ttbr0()==o->table) {job=j;o->same_table=1;}
    }
    const NativeAdrenoVm *const own=job?job->vm:nullptr;
    if(job) {
        o->job=1;o->fence=job->fence;o->context=job->context;o->tag=job->tag;o->vm=own;
        o->age_ms=job->since_us && from>job->since_us?(from-job->since_us)/1000:0;
    }
    for(uint32_t i=0;i<NAF_HALVES;++i) {
        NafLook &l=o->look[i];l.at=far+((uint64_t)i<<32);
        if(!own)continue;
        l.live=own->mappingAt(l.at,&l.handle,&l.base,&l.bytes,&l.owner);
        l.history=(uint32_t)nac_life_at(&native_adreno_life,own,l.at,&l.last);
    }
    const uint32_t old=native_adreno_life.count>NAC_LIFE?native_adreno_life.count-NAC_LIFE:0;
    for(uint32_t k=native_adreno_life.count;k-->old && o->others<NAF_OTHERS;) {   /* other processes: as reported, and one half higher */
        const NacLife &e=native_adreno_life.e[k%NAC_LIFE];
        if(e.vm==own)continue;
        for(uint32_t i=0;i<2;++i)if(nac_overlap(e.iova,e.bytes,far+((uint64_t)i<<32),4)) {NafOther &x=o->other[o->others++];x.half=i;x.e=e;break;}
    }
    naf_ranges(o);
    if(native_adreno_vm_now_us)o->us=(uint32_t)(native_adreno_vm_now_us()-from);
    return true;
}
/* The parts that read much memory. The lock was free in between, so the job is looked up again: gone is said, never guessed. */
bool NativeAdrenoSubmit::faultWords(NafRecord *o,uint32_t part)
{
    if(!o->job)return true;   /* nothing unfinished: said in the first part */
    const uint64_t from=native_adreno_vm_now_us?native_adreno_vm_now_us():0;
    const Job *const job=find(o->fence);
    if(!job || !job->vm || job->vm!=o->vm) {o->gone=1;return true;}
    const NativeAdrenoVm *const own=job->vm;
    if(part==NAF_JOB) {
        for(size_t i=0;i+3<job->word_count;i+=4) {
            if(((job->words[i]>>16)&0x7f)!=SubmitIndirectBuffer)break;   /* the injected wait */
            naf_push(o,nac_u64(job->words+i+1),job->words[i+3]&0xfffffu,NAF_IB,0);
        }
        for(uint32_t s=0;s<o->segs;++s) {   /* grows while it runs */
            NafSeg &g=o->seg[s];
            const uint32_t room=NAF_CMD-o->words;
            g.first=o->words;g.n=g.words<room?g.words:room;
            if(!g.n || own->peekWordsUncached(g.at,o->cmd+g.first,g.n)) {g.n=0;g.unread=1;++o->unread;continue;}
            if(g.n<g.words)++o->unread;
            o->words+=g.n;
            naf_scan(o,o->cmd+g.first,g.n,0,g.n,g.at,g.kind,s);
            naf_follow(o,s);
        }
        naf_stall_fault(o,o->stall_fault);
        for(unsigned i=0;i<32;++i)native_adreno_stall_fault[i]=o->stall_fault[i];
    } else {
        /* The other live buffers: descriptors and constants the words only point to. The last 8 words of a piece are kept for the next. */
        static uint32_t piece[1032];
        for(size_t i=0;i<own->liveSlots();++i) {
            uint64_t handle=0,base=0,bytes=0;
            if(!own->liveAt(i,&handle,&base,&bytes))continue;
            if(bytes>NAF_SMALL) {++o->buffers_big;continue;}
            if(native_adreno_vm_now_us && native_adreno_vm_now_us()-from>NAF_SCAN_US) {++o->buffers_late;continue;}
            const uint32_t words=(uint32_t)(bytes/4);uint32_t kept=0,at=0;bool bad=false;
            while(at<words) {
                const uint32_t n=words-at<1024?words-at:1024;
                if(!own->readLive(i,4ull*at,piece+kept,n)) {bad=true;break;}
                const uint32_t have=kept+n;const bool end=at+n==words;
                naf_scan(o,piece,have,kept?kept-4:0,end?have:have-4,base+4ull*(at-kept),NAF_BUFFER,(uint32_t)handle);
                at+=n;
                if(!end) {memmove(piece,piece+have-8,32);kept=8;}
            }
            if(bad)++o->buffers_unread;else ++o->buffers;
            o->searched+=4ull*at;
        }
    }
    if(native_adreno_vm_now_us)o->us+=(uint32_t)(native_adreno_vm_now_us()-from);
    return true;
}
/* G8b-4: what the GPU's turns look like now, for the overdue-swap row (NativeGOPPresenter.cpp) and -816 (AmethystGpuLive.cpp). part 0: the
 * owner, the drain running, the waiters, the display's last submit, the fences; part 1: the jobs of the last 16 submissions not done yet
 * (oldest first: whose work the GPU runs before a newer one). Read without the driver's lock: a log line, values may be a moment apart. */
static void nat_name(char out[9],uint64_t tag) {memcpy(out,&tag,8);out[8]=0;if(!out[0])strlcpy(out,"-",9);}
extern "C" int native_adreno_turn_snapshot(char *out,unsigned size,unsigned part)
{
    if(!out || !size)return 0;
    const uint64_t now_ms=native_adreno_vm_now_us?native_adreno_vm_now_us()/1000:0;
    /* G8b-5: G8b-4's overdue rows said "(unknown)": the fence read never waits, and the driver's lock was held. Try for up to 20 ms (the
     * callers are the presenter's timer call and the watcher thread: both may sleep), then say the lock was held. */
    uint32_t submitted=0,retired=0,detail[3]={};bool known=false;unsigned tries=0;
    while(&native_adreno_fences_detail && !(known=native_adreno_fences_detail(&submitted,&retired,detail)) && detail[2]==1 && tries<20) {IOSleep(1);++tries;}
    const NativeAdrenoTurn *t=&native_adreno_turn;
    char name[9];int n=0;
    if(!part) {
        nat_name(name,t->owner_tag);
        n=snprintf(out,size,"turn: owner %s for %llu ms; ",t->owner?name:"kernel",t->owner_since_us?(unsigned long long)(now_ms-t->owner_since_us/1000):0ull);
        const uint64_t draining=native_adreno_drain[0];
        if(draining) {nat_name(name,draining);n+=snprintf(out+n,n<(int)size?size-n:0,"draining for %s %llu ms; ",name,(unsigned long long)(now_ms-native_adreno_drain[1]));}
        else n+=snprintf(out+n,n<(int)size?size-n:0,"no drain; ");
        unsigned waiting=0;
        for(unsigned i=0;i<NAT_WAITERS;++i) {
            const NativeAdrenoWaiter &w=t->w[i];
            if(!w.vm)continue;
            nat_name(name,w.tag);
            n+=snprintf(out+n,n<(int)size?size-n:0,"%s%s%s waits %llu ms (drained %llu ms)",waiting?", ":"waiting ",name,w.display?"[display]":"",
                        (unsigned long long)(now_ms-w.since_us/1000),(unsigned long long)(w.waited_us/1000));
            ++waiting;
        }
        if(!waiting)n+=snprintf(out+n,n<(int)size?size-n:0,"no waiter");
        const uint64_t display=nat_tag("backboardd");
        for(unsigned i=0;i<NAT_COSTS;++i)
            if(native_adreno_turn_costs[i].tag==display)
                n+=snprintf(out+n,n<(int)size?size-n:0,"; backboardd's last submit %llu ms ago",(unsigned long long)(now_ms-native_adreno_turn_costs[i].last_submit_ms));
        n+=snprintf(out+n,n<(int)size?size-n:0,"; fences submitted %u retired %u%s",submitted,retired,
                    known?"":detail[2]==1?" (unknown: the driver lock held 20 ms)":" (unknown)");
        if(known && tries)n+=snprintf(out+n,n<(int)size?size-n:0," (driver lock held %u ms)",tries);
        return n;
    }
    const uint32_t count=native_adreno_recent_count;
    unsigned pending=0;
    n=snprintf(out,size,"queue: not done of the last %u submits:",count<16?count:16u);
    for(uint32_t k=count<16?0:count-16;k<count;++k) {
        const volatile uint64_t *r=native_adreno_recent[k&15];
        const uint32_t fence=(uint32_t)r[0];
        if(!known || (int32_t)(fence-retired)<=0)continue;
        nat_name(name,r[1]);
        n+=snprintf(out+n,n<(int)size?size-n:0," %u %s %llu ms",fence,name,(unsigned long long)(now_ms-r[2]));
        ++pending;
    }
    if(!pending)n+=snprintf(out+n,n<(int)size?size-n:0," none");
    return n;
}
