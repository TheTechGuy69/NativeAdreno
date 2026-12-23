/* SPDX-License-Identifier: MIT */
/* GR-1a2: the sink (NativeAdrenoSink.h) over the real user client, VM, ring and submit with software SMMU/CP peers: after a failed
 * reset no client call reaches the GPU (no SMMU access, no CP register, no ring word), fences complete, new BOs are zeroed. No IOKit. */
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
static int cwrite(void *c,uint32_t reg,uint32_t v)
{CHECK(c==&cp && reg<cp.regs.size());cp.regs[reg]=v;cp.writes.push_back(reg);return 0;}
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
static uint32_t ringmem[8192],fencemem[1024];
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
#include "NativeAdrenoSink.h"
extern "C" volatile uint32_t native_adreno_sink;
extern "C" volatile uint64_t native_adreno_sink_counts[NAS_COUNTS];
extern "C" volatile uint32_t native_adreno_sink_fence;
static NativeAdrenoAbiSubmit gSubmit;
static IOReturn call(Path &p,uint32_t method,const void *in,size_t in_size,void *out,size_t out_size)
{return p.client.dispatch(method,in,in_size,out,out_size,&ringclock);}
int main()
{
    /* the pure rules */
    for(uint32_t m=0;m<32;++m)CHECK(nas_route(0,m)==NAS_REAL);
    const uint32_t fake[]={NativeAdrenoMethodSubmit,NativeAdrenoMethodWaitFence,NativeAdrenoMethodBoMap,NativeAdrenoMethodBoFree,
                           NativeAdrenoMethodGetTimestamp,NativeAdrenoMethodBoAlloc,NativeAdrenoMethodCloseQueue};
    unsigned nfake=0;
    for(uint32_t m=0;m<32;++m) {
        bool want=false;for(uint32_t f:fake)want|=f==m;
        CHECK(nas_route(1,m)==(want?NAS_FAKE:NAS_REAL));nfake+=want;
    }
    CHECK(nfake==7);
    {uint32_t last=0xfffffffeu;CHECK(nas_next_fence(&last)==0xffffffffu && nas_next_fence(&last)==1u && nas_next_fence(&last)==2u && last==2u);}
    CHECK(nas_ticks(0)==0 && nas_ticks(5)==96 && nas_ticks(1000000)==19200000u && nas_ticks(7)==134u);
    CHECK(nas_free_releases(0,0) && nas_free_releases(1,0) && !nas_free_releases(1,7));
    /* a live client: one BO mapped and submitted for real, then the sink */
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    NativeAdrenoAbiBoAlloc alloc{8192,12,0};
    NativeAdrenoAbiBoAllocReply a{};
    CHECK(call(p,NativeAdrenoMethodBoAlloc,&alloc,sizeof alloc,&a,sizeof a)==kIOReturnSuccess && a.handle);
    NativeAdrenoAbiBoMap map{a.handle,0x800000,3,0,2,0};
    NativeAdrenoAbiBoMapReply mapped{};
    CHECK(call(p,NativeAdrenoMethodBoMap,&map,sizeof map,&mapped,sizeof mapped)==kIOReturnSuccess);
    gSubmit=NativeAdrenoAbiSubmit{};gSubmit.buffer_count=1;gSubmit.buffers[0]={a.handle,0x800000,1024};
    NativeAdrenoAbiSubmitReply reply{};
    CHECK(call(p,NativeAdrenoMethodSubmit,&gSubmit,sizeof gSubmit,&reply,sizeof reply)==kIOReturnSuccess && reply.fence==1);
    CHECK(mf.calls>0 && !cp.writes.empty());   /* the real path reached both peers */
    NativeAdrenoAbiQueueReply q{};NativeAdrenoAbiQueue qin{};
    CHECK(call(p,NativeAdrenoMethodCreateQueue,&qin,sizeof qin,&q,sizeof q)==kIOReturnSuccess && q.queue);
    gSubmit.queue=q.queue;
    CHECK(call(p,NativeAdrenoMethodSubmit,&gSubmit,sizeof gSubmit,&reply,sizeof reply)==kIOReturnSuccess && reply.fence==2);   /* never completes */
    /* the reset failed: the sink from here on (fence 1 and 2 never completed: the GPU is gone) */
    native_adreno_sink=1;
    const unsigned smmu_calls=mf.calls;const size_t cp_writes=cp.writes.size();const unsigned publishes=cp.publish,barriers=cp.barriers;
    static uint32_t ring_before[8192];std::memcpy(ring_before,ringmem,sizeof ringmem);
    const std::vector<uint32_t> regs_before=cp.regs;
    /* new memory: zeroed, mapped without the VM */
    NativeAdrenoAbiBoAllocReply b{};
    CHECK(call(p,NativeAdrenoMethodBoAlloc,&alloc,sizeof alloc,&b,sizeof b)==kIOReturnSuccess && b.handle);
    NativeAdrenoMemory *mb=p.client.memoryOf(b.handle);
    CHECK(mb && !mb->imported());
    /* the same allocator as before the sink: a pool chunk is zeroed by allocatePooled, system memory is the VM's zero-filled pages */
    if(mb->mapping()) {const uint8_t *bytes=static_cast<const uint8_t *>(mb->mapping());for(size_t i=0;i<8192;++i)CHECK(bytes[i]==0);}
    map={b.handle,0x900000,3,0,2,0};
    CHECK(call(p,NativeAdrenoMethodBoMap,&map,sizeof map,&mapped,sizeof mapped)==kIOReturnSuccess && mapped.iova==0x900000);
    CHECK(call(p,NativeAdrenoMethodBoMap,&map,sizeof map,&mapped,sizeof mapped)==kIOReturnBusy);   /* the same rules as a real map */
    map.permissions=0;CHECK(call(p,NativeAdrenoMethodBoMap,&map,sizeof map,&mapped,sizeof mapped)==kIOReturnBadArgument);
    /* 1000 frames: submit, wait; fences go on from the ring's last, complete at once */
    uint32_t last=2;
    gSubmit.buffer_count=2;gSubmit.buffers[1]={b.handle,0x900000,4096};
    for(unsigned i=0;i<1000;++i) {
        CHECK(call(p,NativeAdrenoMethodSubmit,&gSubmit,sizeof gSubmit,&reply,sizeof reply)==kIOReturnSuccess && reply.fence==last+1);
        last=reply.fence;
        NativeAdrenoAbiWaitFence w{reply.fence,0};
        CHECK(call(p,NativeAdrenoMethodWaitFence,&w,sizeof w,nullptr,0)==kIOReturnSuccess);
    }
    {NativeAdrenoAbiWaitFence w{1,0};CHECK(call(p,NativeAdrenoMethodWaitFence,&w,sizeof w,nullptr,0)==kIOReturnSuccess);}   /* the lost ones too */
    {NativeAdrenoAbiWaitFence w{0,0};CHECK(call(p,NativeAdrenoMethodWaitFence,&w,sizeof w,nullptr,0)==kIOReturnBadArgument);}
    gSubmit.buffers[1].handle=0x5555;CHECK(call(p,NativeAdrenoMethodSubmit,&gSubmit,sizeof gSubmit,&reply,sizeof reply)==kIOReturnBadArgument);
    gSubmit.buffers[1].handle=b.handle;
    clock_us=1000000;
    NativeAdrenoAbiTimestamp t{};
    CHECK(call(p,NativeAdrenoMethodGetTimestamp,nullptr,0,&t,sizeof t)==kIOReturnSuccess && t.ticks==19200000u);
    /* the queue with a job the GPU will never finish closes */
    NativeAdrenoAbiQueue cq{q.queue};
    CHECK(call(p,NativeAdrenoMethodCloseQueue,&cq,sizeof cq,nullptr,0)==kIOReturnSuccess);
    /* frees: b (sink-mapped) is released; a (mapped for real before) keeps its pages, its handle goes */
    NativeAdrenoAbiBoFree fb{b.handle},fa{a.handle};
    CHECK(call(p,NativeAdrenoMethodBoFree,&fb,sizeof fb,nullptr,0)==kIOReturnSuccess && !p.client.memoryOf(b.handle));
    CHECK(call(p,NativeAdrenoMethodBoFree,&fa,sizeof fa,nullptr,0)==kIOReturnSuccess && !p.client.memoryOf(a.handle));
    CHECK(call(p,NativeAdrenoMethodBoFree,&fa,sizeof fa,nullptr,0)==kIOReturnBadArgument);
    /* the real CPU-side methods still answer */
    NativeAdrenoAbiParams params{};
    CHECK(call(p,NativeAdrenoMethodQuery,nullptr,0,&params,sizeof params)==kIOReturnSuccess && params.abi_version==NativeAdrenoAbiVersion);
    /* nothing reached the GPU: no SMMU access, no CP register write, no ring word, no publish, no barrier */
    CHECK(mf.calls==smmu_calls && cp.writes.size()==cp_writes && cp.publish==publishes && cp.barriers==barriers && cp.regs==regs_before);
    CHECK(!std::memcmp(ring_before,ringmem,sizeof ringmem));
    CHECK(native_adreno_sink_counts[NAS_SUBMITS]==1000 && native_adreno_sink_counts[NAS_WAITS]==1001 && native_adreno_sink_counts[NAS_MAPS]==1 &&
          native_adreno_sink_counts[NAS_ALLOCS]==1 && native_adreno_sink_counts[NAS_FREES]==1 && native_adreno_sink_counts[NAS_FREES_KEPT]==1 &&
          native_adreno_sink_counts[NAS_TIMESTAMPS]==1 && native_adreno_sink_counts[NAS_QUEUES_CLOSED]==1 && native_adreno_sink_fence==last);
    std::printf("PASS test_sink: after a failed reset 1000 submits, 1001 waits, a map, an alloc (zeroed), 2 frees, a timestamp and a queue close "
                "answered with no SMMU, CP or ring access; fences %u..%u\n",3u,last);
    return 0;
}
