/* SPDX-License-Identifier: MIT */
/* G7f-1e: live BO accounting (native_adreno_bo_live, native_adreno_bo_size) and the power hook of the submit path, over the
 * user client fixture of test_userclient.cpp (software SMMU/CP register peers). No IOKit. */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoUserClient.h"
#include <cstdio>
#include <cstring>
#include <vector>
extern "C" volatile uint32_t native_adreno_io_coherent;
extern "C" volatile uint32_t native_adreno_coherent_skips[4];
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
#define SMMU_BYTES 0x40000
#define CB 0x22000
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    ++fixture.cache_calls;
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
static uint32_t mmio[SMMU_BYTES/4];
static struct {unsigned calls,fail_call,after;} mf;
static ArmSmmu4KIo smmuio;
static ArmSmmu4KStreamState streams;
static ArmSmmu4KStream routes[2]={{2,0},{4,1}};
static ArmSmmu4KStreamResult route_result;
static ArmSmmu4KContextConfig context;
static ArmSmmu4KContextImage context_image;
static int mevent(void){return ++mf.calls==mf.fail_call;}
static int mread32(void *c,size_t at,uint32_t *v)
{CHECK(c==&mf && at%4==0 && at<=SMMU_BYTES-4);if(mevent())return 1;*v=mmio[at/4];return 0;}
static int mread64(void *c,size_t at,uint64_t *v)
{CHECK(c==&mf && at%8==0 && at<=SMMU_BYTES-8);if(mevent())return 1;std::memcpy(v,mmio+at/4,8);return 0;}
static int mwrite32(void *c,size_t at,uint32_t v)
{CHECK(c==&mf && at%4==0 && at<=SMMU_BYTES-4);int f=mevent();if(f && !mf.after)return 1;mmio[at/4]=v;return f;}
static int mwrite64(void *c,size_t at,uint64_t v)
{CHECK(c==&mf && at%8==0 && at<=SMMU_BYTES-8);int f=mevent();if(f && !mf.after)return 1;std::memcpy(mmio+at/4,&v,8);return f;}
static int mbarrier(void *c){CHECK(c==&mf);return mevent();}
struct CpPeer {
    std::vector<uint32_t> regs,writes;
    unsigned publish=0,acquire=0,barriers=0,fail_publish=0;
    CpPeer():regs(0x10000,0){}
};
static CpPeer cp;
static uint64_t clock_us=0;
static uint32_t ringmem[8192],fencemem[1024];
static uint32_t kick_fence;   /* G7f-1f: a CP that finishes this fence only when its write pointer is written again with the same value */
static unsigned rewrites;
static int cwrite(void *c,uint32_t reg,uint32_t v)
{
    CHECK(c==&cp && reg<cp.regs.size());
    if(reg==0x0807 && v==cp.regs[reg]) {++rewrites;if(kick_fence)fencemem[1]=kick_fence;}
    cp.regs[reg]=v;cp.writes.push_back(reg);return 0;
}
static int cread(void *c,uint32_t reg,uint32_t *v)
{CHECK(c==&cp && v && reg<cp.regs.size());*v=cp.regs[reg];return 0;}
static int cbarrier(void *c){CHECK(c==&cp);++cp.barriers;return 0;}
static int cpublish(void *c,const volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes==32768);++cp.publish;return cp.publish==cp.fail_publish;}
static int cacquire(void *c,volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes==4096);++cp.acquire;return 0;}
static uint64_t cnow(void *c){CHECK(c==&cp);return clock_us;}
static int cidle(void *c){CHECK(c==&cp);clock_us+=1000;return 0;}
struct Path {
    NativeAdrenoTablePages tables;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit execbuf;
    NativeAdrenoUserClient client;
};
static NativeAdrenoRingIo ringio{&cp,cwrite,cread,cbarrier,nullptr,nullptr};
static NativeAdrenoRingCache ringcache{&cp,cpublish,cacquire};
static NativeAdrenoRingClock ringclock{&cp,cnow,cidle};
static int timeread(void *c,uint32_t address,uint32_t *value)
{CHECK(c==&cp && value && address<cp.regs.size());*value=cp.regs[address];return 0;}
static NativeAdrenoTimeIo timeio{&cp,timeread};
static void smmuReset(void)
{
    std::memset(mmio,0,sizeof(mmio));mf={};streams=(ArmSmmu4KStreamState){};
    smmuio=(ArmSmmu4KIo){&mf,SMMU_BYTES,mread32,mread64,mwrite32,mwrite64,mbarrier};
    mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;
    mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
    for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
    mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
}
static int exposed(Path &p)
{
    smmuReset();cp=CpPeer{};clock_us=0;
    std::memset(ringmem,0xef,sizeof(ringmem));std::memset(fencemem,0,sizeof(fencemem));
    if(NativeAdrenoPrepareSmmuMemory(&p.tables,32,40,0x800000,65536,0,16,&p.arena,&p.state,&p.visibility))
        return kIOReturnBadArgument;
    context=(ArmSmmu4KContextConfig){.lower=&p.arena.config,.lower_tables=&p.state.tables,
        .id0=mmio[0x20/4],.id2=mmio[0x28/4],.asid=1,.coherent_walk=1,
        .stall_on_fault=0,.continue_after_fault=1};
    ArmSmmu4KContextConfig actual=context;
    CHECK(ArmSmmu4KEncodeContext(&actual,&context_image)==ArmSmmu4KSuccess);
    mmio[0x1008/4]=context_image.cbar;mmio[0x1808/4]=context_image.cba2r;
    mmio[CB/4]=context_image.sctlr;mmio[(CB+0x10)/4]=context_image.tcr2;mmio[(CB+0x30)/4]=context_image.tcr;
    std::memcpy(mmio+(CB+0x20)/4,&context_image.ttbr0,8);
    std::memcpy(mmio+(CB+0x28)/4,&context_image.ttbr1,8);
    mmio[(CB+0x38)/4]=context_image.mair0;
    if(ArmSmmu4KAttachStreams(&smmuio,&streams,routes,2,2,&context,&route_result))return kIOReturnBadArgument;
    NativeAdrenoVmRegion lower={&p.tables,&p.arena,&p.state};
    if(p.vm.attach(&smmuio,&context,&streams,&lower,nullptr,32,1000))return kIOReturnBadArgument;
    if(p.ring.attach(&ringio,&ringcache,ringmem,sizeof(ringmem),0x100000,fencemem,sizeof(fencemem),0x108000))
        return kIOReturnBadArgument;
    if(p.execbuf.attach(&p.vm,&p.ring))return kIOReturnBadArgument;
    return p.client.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,&p.ring,32,40);
}
extern "C" volatile uint32_t native_adreno_bo_live[5][8];
extern "C" volatile uint32_t native_adreno_bo_size[2][8];
extern "C" volatile uint32_t native_adreno_map_wait[4];
extern "C" int (*volatile native_adreno_map_idle)(void *);
extern "C" volatile uint32_t native_adreno_map_refused_ms[8];
/* G7f-1g: the board's idle as the phone has it (ag7f_idle_poll): polls under 5 ms apart are one wait, stopped at 50 ms; and a CP that finishes
 * fence done_at_fence once the clock reaches done_at_us. */
static unsigned merged_polls;static uint64_t done_at_us;static uint32_t done_at_fence;
static void finishWhenDue(){if(done_at_fence && clock_us>=done_at_us)fencemem[1]=done_at_fence;}
static int mergedIdle(void *c){CHECK(c==&cp);clock_us+=20;finishWhenDue();return ++merged_polls>2500?1:0;}
static unsigned own_polls;
static int ownIdle(void *c){CHECK(c==&cp);clock_us+=20;++own_polls;finishWhenDue();return 0;}
extern "C" void (*volatile native_adreno_power_probe)(unsigned why);
static unsigned probes[4];
static void probe(unsigned why) {CHECK(why<4);++probes[why];}
int main()
{
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    volatile uint32_t *l=native_adreno_bo_live[4];   /* an unscoped client counts in the overflow row */
    for(unsigned i=0;i<8;++i)CHECK(!l[i] && !native_adreno_bo_size[0][i] && !native_adreno_bo_size[1][i]);
    /* contiguous 8 KiB (system: no pool reserved here), then a 2 MiB one */
    NativeAdrenoAbiBoAlloc small{8192,12,1},big{2u<<20,12,1};
    NativeAdrenoAbiBoAllocReply a{},b{};
    CHECK(p.client.allocBo(&small,&a)==kIOReturnSuccess && p.client.allocBo(&big,&b)==kIOReturnSuccess);
    CHECK(l[0]==0 && l[1]==8+2048 && l[2]==0 && l[3]==8+2048 && l[4]==2 && l[5]==0);
    CHECK(native_adreno_bo_size[0][0]==1 && native_adreno_bo_size[1][0]==1);   /* 8 KiB: bucket 16 KiB, 1 MiB rounded up */
    CHECK(native_adreno_bo_size[0][4]==1 && native_adreno_bo_size[1][4]==2);   /* 2 MiB: bucket 4 MiB */
    /* a refused request counts nothing */
    NativeAdrenoAbiBoAlloc odd{4097,12,1};NativeAdrenoAbiBoAllocReply o{};
    CHECK(p.client.allocBo(&odd,&o)!=kIOReturnSuccess && l[4]==2 && l[1]==2056);
    /* an unmapped free releases at once */
    NativeAdrenoAbiBoFree fb{b.handle};
    CHECK(p.client.freeBo(&fb)==kIOReturnSuccess && l[1]==8 && l[5]==1 && l[3]==2056);
    /* a mapped BO freed while a submission that used it is outstanding stays live until the fence passes (deferred free) */
    NativeAdrenoAbiBoMap map{a.handle,0x800000,3,0,2,0};NativeAdrenoAbiBoMapReply m{};
    CHECK(p.client.mapBo(&map,&m)==kIOReturnSuccess);
    native_adreno_power_probe=probe;
    NativeAdrenoAbiSubmit submit{};submit.buffer_count=1;submit.buffers[0]={a.handle,0x800000,1024};
    NativeAdrenoAbiSubmitReply reply{};
    CHECK(p.client.submit(&submit,&reply,&ringclock)==kIOReturnSuccess && reply.fence==1);
    CHECK(probes[0]==1 && !probes[1] && !probes[2] && !probes[3]);   /* the first submission is a 64th */
    NativeAdrenoAbiBoFree fa{a.handle};
    CHECK(p.client.freeBo(&fa)==kIOReturnSuccess && l[1]==8 && l[5]==1);   /* deferred: still backed */
    fencemem[1]=1;   /* the CP passed fence 1 */
    CHECK(p.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);
    CHECK(l[0]==0 && l[1]==0 && l[2]==0 && l[3]==2056 && l[4]==2 && l[5]==2 && l[6]==0 && l[7]==0);
    native_adreno_power_probe=nullptr;
    /* G7f-1f: a map at the address of a zombie whose fence the CP only passes after a write pointer kick. The wait runs in 1 ms slices through the
     * submit object, so the early kick (4 ms) rewrites WPTR and the map succeeds; with a CP that never finishes, the map is refused after 500 ms. */
    {
        Path q;CHECK(exposed(q)==kIOReturnSuccess);
        NativeAdrenoAbiParams params{};
        CHECK(q.client.dispatch(NativeAdrenoMethodQuery,nullptr,0,&params,sizeof params,&ringclock)==kIOReturnSuccess);   /* the map wait's clock */
        NativeAdrenoAbiBoAlloc one{8192,12,1};NativeAdrenoAbiBoAllocReply x{},y{};
        CHECK(q.client.allocBo(&one,&x)==kIOReturnSuccess && q.client.allocBo(&one,&y)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap mx{x.handle,0x800000,3,0,2,0},my{y.handle,0x800000,3,0,2,0};NativeAdrenoAbiBoMapReply r{};
        CHECK(q.client.mapBo(&mx,&r)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit job{};job.buffer_count=1;job.buffers[0]={x.handle,0x800000,1024};
        NativeAdrenoAbiSubmitReply done{};
        CHECK(q.client.submit(&job,&done,&ringclock)==kIOReturnSuccess && done.fence);
        NativeAdrenoAbiBoFree fx{x.handle};
        CHECK(q.client.freeBo(&fx)==kIOReturnSuccess);   /* a zombie at 0x800000 until fence done.fence passes */
        kick_fence=done.fence;const unsigned r0=rewrites;
        CHECK(q.client.mapBo(&my,&r)==kIOReturnSuccess && r.iova==0x800000);   /* the early kick finishes the job: the zombie is reaped, the map lands */
        CHECK(native_adreno_map_wait[0]==1 && native_adreno_map_wait[1]==0 && native_adreno_map_wait[3]>=4 && rewrites==r0+1);
        CHECK(native_adreno_map_wait[2]>=4 && native_adreno_map_wait[2]<50);   /* cleared by the 4 ms kick, before stage 1 */
        /* a CP that never finishes: a fresh job and zombie, refused after the 500 ms of slices (the early kick and stage 1 still ran) */
        NativeAdrenoAbiBoAllocReply z{};
        CHECK(q.client.allocBo(&one,&z)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap mz{z.handle,0x800000,3,0,2,0};
        job.buffers[0]={y.handle,0x800000,1024};
        CHECK(q.client.submit(&job,&done,&ringclock)==kIOReturnSuccess);
        NativeAdrenoAbiBoFree fy{y.handle};
        CHECK(q.client.freeBo(&fy)==kIOReturnSuccess);
        kick_fence=0;const uint64_t t0=clock_us;const unsigned before=rewrites;
        CHECK(q.client.mapBo(&mz,&r)==kIOReturnBusy);
        CHECK(native_adreno_map_wait[0]==2 && native_adreno_map_wait[1]==1 && native_adreno_map_wait[2]>=500 && clock_us-t0>=500000 && rewrites>=before+2);
        fencemem[1]=done.fence;
        NativeAdrenoAbiBoFree fz{z.handle};
        CHECK(q.client.freeBo(&fz)==kIOReturnSuccess && q.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);
    }
    /* G7f-1g: with the merged board idle the 1 ms slices end early (the map refused well before 500 ms, as G7f-1f boot 2: 19 ms); with the map's
     * own idle the slices span the 500 ms and the map lands when the job finishes at 200 ms. Each refused wait's length is kept. */
    {
        Path q;CHECK(exposed(q)==kIOReturnSuccess);
        NativeAdrenoRingClock board{&cp,cnow,mergedIdle};
        NativeAdrenoAbiParams params{};
        CHECK(q.client.dispatch(NativeAdrenoMethodQuery,nullptr,0,&params,sizeof params,&board)==kIOReturnSuccess);
        NativeAdrenoAbiBoAlloc one{8192,12,1};NativeAdrenoAbiBoAllocReply a{},b{},c{};
        CHECK(q.client.allocBo(&one,&a)==kIOReturnSuccess && q.client.allocBo(&one,&b)==kIOReturnSuccess && q.client.allocBo(&one,&c)==kIOReturnSuccess);
        NativeAdrenoAbiBoMap ma{a.handle,0x800000,3,0,2,0},mb{b.handle,0x800000,3,0,2,0},mc{c.handle,0x800000,3,0,2,0};NativeAdrenoAbiBoMapReply r{};
        CHECK(q.client.mapBo(&ma,&r)==kIOReturnSuccess);
        NativeAdrenoAbiSubmit job{};job.buffer_count=1;job.buffers[0]={a.handle,0x800000,1024};NativeAdrenoAbiSubmitReply done{};
        CHECK(q.client.submit(&job,&done,&board)==kIOReturnSuccess);
        NativeAdrenoAbiBoFree fa{a.handle};CHECK(q.client.freeBo(&fa)==kIOReturnSuccess);
        const uint32_t waits0=native_adreno_map_wait[0],refused0=native_adreno_map_wait[1];
        kick_fence=0;native_adreno_map_idle=nullptr;merged_polls=0;done_at_fence=done.fence;done_at_us=clock_us+200000;
        uint64_t t0=clock_us;
        CHECK(q.client.mapBo(&mb,&r)==kIOReturnBusy);   /* G7f-1f's behaviour: refused early */
        const uint32_t early=native_adreno_map_refused_ms[refused0%8];
        CHECK(native_adreno_map_wait[1]==refused0+1 && early<100 && clock_us-t0<200000 && fencemem[1]!=done.fence);
        native_adreno_map_idle=ownIdle;own_polls=0;merged_polls=0;t0=clock_us;
        CHECK(q.client.mapBo(&mb,&r)==kIOReturnSuccess && r.iova==0x800000);   /* the own idle: waits until the job finishes */
        CHECK(native_adreno_map_wait[0]==waits0+2 && native_adreno_map_wait[1]==refused0+1 && own_polls>0 && merged_polls==0 && clock_us>=done_at_us);
        /* a job that never finishes: refused after the full 500 ms, and that length is kept */
        job.buffers[0]={b.handle,0x800000,1024};
        CHECK(q.client.submit(&job,&done,&board)==kIOReturnSuccess);
        NativeAdrenoAbiBoFree fb{b.handle};CHECK(q.client.freeBo(&fb)==kIOReturnSuccess);
        done_at_fence=0;t0=clock_us;
        CHECK(q.client.mapBo(&mc,&r)==kIOReturnBusy);
        CHECK(native_adreno_map_wait[1]==refused0+2 && native_adreno_map_refused_ms[(refused0+1)%8]>=500 && clock_us-t0>=500000);
        native_adreno_map_idle=nullptr;fencemem[1]=done.fence;
        NativeAdrenoAbiBoFree fc{c.handle};
        CHECK(q.client.freeBo(&fc)==kIOReturnSuccess && q.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);
    }
    std::puts("test_bo_live: PASS");
    return 0;
}
/* Physical-page maintenance (imported BOs): record it; no host page is touched. */
/* Host double: the page attribute change of user BOs has no host equivalent (no host page is touched). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
