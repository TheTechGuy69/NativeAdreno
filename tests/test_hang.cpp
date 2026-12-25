/* SPDX-License-Identifier: MIT */
/* GR-1b: hang recovery over the real submit, ring and VM code. The CP is a small interpreter of the ring's packets: an injected wait really
 * holds it, the alive job really has to write its words, a replayed job really has to run. Each client has its own software SMMU peer. */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoSubmit.h"
#include <cstdio>
#include <cstring>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
#define SMMU_BYTES 0x40000
#define CB 0x22000
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation) {return ++fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;}
static const char *gSelf="";
extern "C" void proc_selfname(char *b,int n) {std::snprintf(b,(size_t)n,"%s",gSelf);}

/* ---- the CP ---- */
enum : uint32_t {Base=0x0800,Wptr=0x0807,Rptr=0x0806,RingIova=0x100000,FenceIova=0x108000};
static uint32_t ringmem[8192],fencemem[1024];
static uint64_t clock_us;
static struct {
    uint32_t regs[0x10000];
    uint32_t rptr,wptr;
    bool dead,bad_copy,stuck;
    std::vector<uint64_t> ran;          /* the IBs the CP ran, in order */
    std::vector<uint64_t> hangs;        /* IBs that never end */
    unsigned waits;
    uint32_t waited;                    /* the fence of the last CP_WAIT_TIMESTAMP since a job ended; ~0 none */
    std::vector<uint32_t> resets;       /* gr2c: each CP_RESET_CONTEXT_STATE, with that fence */
} cp;
static uint32_t *mem(uint64_t iova) {return iova>=FenceIova && iova<FenceIova+sizeof fencemem?&fencemem[(iova-FenceIova)/4]:nullptr;}
static void cpRun()
{
    if(cp.dead)return;
    cp.stuck=false;
    while(cp.rptr!=cp.wptr) {
        const uint32_t h=ringmem[cp.rptr&8191];
        const bool seven=(h>>28)==7;
        const uint32_t count=seven?h&0x3fff:h&0x7f,op=seven?(h>>16)&0x7f:0;
        CHECK(seven || (h>>28)==4);
        uint32_t p[16]={};for(uint32_t i=0;i<count && i<16;++i)p[i]=ringmem[(cp.rptr+1+i)&8191];
        const uint64_t at=(uint64_t)p[2]<<32|p[1];
        if(op==0x3f) {
            const uint64_t ib=(uint64_t)p[1]<<32|p[0];
            for(uint64_t h2:cp.hangs)if(h2==ib) {cp.stuck=true;return;}
            cp.ran.push_back(ib);
        } else if(op==0x3c && ((p[0]>>4)&3)==1) {   /* a wait on memory */
            CHECK((p[0]&7)==3 && mem(at) && p[4]==0xffffffffu);
            ++cp.waits;
            if(*mem(at)!=p[3]) {cp.stuck=true;return;}
        } else if(op==0x14) {CHECK(mem(at));if(*mem(at)<p[3]) {cp.stuck=true;return;}cp.waited=p[3];}
        else if(op==0x1f)cp.resets.push_back(cp.waited);
        else if(op==0x3d) {const uint64_t to=(uint64_t)p[1]<<32|p[0];CHECK(mem(to));*mem(to)=p[2];}
        else if(op==0x73) {const uint64_t from=(uint64_t)p[4]<<32|p[3];CHECK(p[0]==0 && mem(at) && mem(from));*mem(at)=cp.bad_copy?0:*mem(from);}
        else if(op==0x46 && count==4 && (p[0]&(1u<<27))) {CHECK(mem(at));*mem(at)=p[3];cp.waited=~0u;}   /* a job's end: a wait before it is no wait for it */
        cp.rptr=(cp.rptr+1+count)&8191;
    }
}
static int cwrite(void *,uint32_t reg,uint32_t v)
{
    CHECK(reg<0x10000);cp.regs[reg]=v;
    if(reg==Base)cp.rptr=cp.wptr=0;
    if(reg==Wptr) {cp.wptr=v;cpRun();}
    return 0;
}
static int cread(void *,uint32_t reg,uint32_t *v)
{*v=reg==Rptr?cp.rptr:reg==0x0928?(uint32_t)cp.ran.size():cp.regs[reg];return 0;}
static int cbarrier(void *) {return 0;}
static int cpublish(void *,const volatile uint32_t *,size_t) {return 0;}
static int cacquire(void *,volatile uint32_t *,size_t) {return 0;}
static uint64_t cnow(void *) {return clock_us;}
static int cidle(void *) {clock_us+=1000;cpRun();return 0;}
static NativeAdrenoRingIo ringio{&cp,cwrite,cread,cbarrier,nullptr,nullptr};
static NativeAdrenoRingCache ringcache{&cp,cpublish,cacquire};
static NativeAdrenoRingClock ringclock{&cp,cnow,cidle};

/* ---- the clients ---- */
struct Client {
    uint32_t mmio[SMMU_BYTES/4];
    ArmSmmu4KIo io;ArmSmmu4KStreamState streams{};ArmSmmu4KStream routes[2]={{2,0},{4,1}};
    ArmSmmu4KStreamResult routed;ArmSmmu4KContextConfig context;ArmSmmu4KContextImage image;
    NativeAdrenoTablePages tables;NativeAdrenoMemory object;ArmSmmu4KLiveArena arena;ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;NativeAdrenoVm vm;uint64_t handle=0,iova=0;const char *name="";
};
static int r32(void *c,size_t at,uint32_t *v) {*v=static_cast<uint32_t *>(c)[at/4];return 0;}
static int r64(void *c,size_t at,uint64_t *v) {std::memcpy(v,static_cast<uint32_t *>(c)+at/4,8);return 0;}
static int w32(void *c,size_t at,uint32_t v) {static_cast<uint32_t *>(c)[at/4]=v;return 0;}
static int w64(void *c,size_t at,uint64_t v) {std::memcpy(static_cast<uint32_t *>(c)+at/4,&v,8);return 0;}
static int wb(void *) {return 0;}
static void setup(Client &c,const char *name,unsigned n)
{
    std::memset(c.mmio,0,sizeof c.mmio);c.name=name;c.iova=0x800000+0x10000*n;
    c.io=(ArmSmmu4KIo){c.mmio,SMMU_BYTES,r32,r64,w32,w64,wb};
    uint32_t *m=c.mmio;
    m[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;m[0x24/4]=0x40000010;m[0x28/4]=0x1433;m[0]=0x436;
    for(unsigned i=0;i<8;++i)m[(0xc00+4*i)/4]=0x20000;
    m[0x800/4]=1u<<31|9;m[0xc00/4]=3;
    CHECK(!NativeAdrenoPrepareSmmuMemory(&c.tables,32,40,0x800000,65536*8,0,128,&c.arena,&c.state,&c.visibility));
    c.context=(ArmSmmu4KContextConfig){.lower=&c.arena.config,.lower_tables=&c.state.tables,.id0=m[0x20/4],.id2=m[0x28/4],.asid=(uint16_t)(1+n),
        .coherent_walk=1,.stall_on_fault=0,.continue_after_fault=1};
    ArmSmmu4KContextConfig actual=c.context;
    CHECK(ArmSmmu4KEncodeContext(&actual,&c.image)==ArmSmmu4KSuccess);
    m[0x1008/4]=c.image.cbar;m[0x1808/4]=c.image.cba2r;m[CB/4]=c.image.sctlr;m[(CB+0x10)/4]=c.image.tcr2;m[(CB+0x30)/4]=c.image.tcr;
    std::memcpy(m+(CB+0x20)/4,&c.image.ttbr0,8);std::memcpy(m+(CB+0x28)/4,&c.image.ttbr1,8);m[(CB+0x38)/4]=c.image.mair0;
    CHECK(!ArmSmmu4KAttachStreams(&c.io,&c.streams,c.routes,2,2,&c.context,&c.routed));
    NativeAdrenoVmRegion lower={&c.tables,&c.arena,&c.state};
    CHECK(!c.vm.attach(&c.io,&c.context,&c.streams,&lower,nullptr,32,1000));
    CHECK(!c.object.allocate(8192,40,false,8192));
    CHECK(!c.vm.map(&c.object,0,c.iova,3,0,2,&c.handle));
}
struct Rig {
    Client kernel,bb,web,sb,app;   /* backboardd, WebKit, SpringBoard, another app */
    NativeAdrenoRing ring;NativeAdrenoSubmit submit;
    uint64_t table=0;
};
static Rig *gRig;
extern "C" const char *native_adreno_vm_owner(const void *vm)
{
    for(Client *c:{&gRig->kernel,&gRig->bb,&gRig->web,&gRig->sb,&gRig->app})if(&c->vm==vm)return c->name;
    return "?";
}
static IOReturn writeTable(void *c,uint64_t v) {static_cast<Rig *>(c)->table=v;return kIOReturnSuccess;}
static Rig *rig(uint32_t recovery,unsigned table_mode)
{
    std::memset(ringmem,0xef,sizeof ringmem);std::memset(fencemem,0,sizeof fencemem);
    std::memset(cp.regs,0,sizeof cp.regs);cp.rptr=cp.wptr=0;cp.dead=cp.bad_copy=cp.stuck=false;cp.ran.clear();cp.hangs.clear();cp.waits=0;cp.waited=0;cp.resets.clear();clock_us=1000000;
    native_adreno_recovery_on=recovery;
    for(auto &v:native_adreno_alive)v=0;
    for(auto &v:native_adreno_bans)v=0;
    Rig *r=gRig=new Rig;
    setup(r->kernel,"kernel",0);setup(r->bb,"backboardd",1);setup(r->web,"com.apple.WebKit",2);setup(r->sb,"SpringBoard",3);setup(r->app,"MobileNotes",4);
    CHECK(!r->ring.attach(&ringio,&ringcache,ringmem,sizeof ringmem,RingIova,fencemem,sizeof fencemem,FenceIova));
    CHECK(!r->submit.attach(&r->kernel.vm,&r->ring));
    if(table_mode)CHECK(!r->submit.setTableSwitching(table_mode,writeTable,r));
    return r;
}
static IOReturn send(Rig *r,Client &c,uint32_t *fence,size_t count=1)
{
    static NativeAdrenoSubmitBuffer b[NativeAdrenoSubmitMaxBuffers];
    for(size_t i=0;i<count;++i)b[i]={c.handle,c.iova,4096};
    gSelf=c.name;
    return r->submit.submit(&c.vm,b,count,0,fence,&ringclock);
}
static unsigned ran(const Client &c) {unsigned n=0;for(uint64_t i:cp.ran)n+=i==c.iova;return n;}
static unsigned gResets;
static IOReturn gHook;
static IOReturn reset(void *,NativeAdrenoRing *ring,uint32_t completed)
{++gResets;if(gHook)return gHook;return ring->restart(completed);}
/* hangcheck ticks until it reports a hang; 0 = none in 10 ticks */
static unsigned ticks(Rig *r)
{
    for(unsigned n=1;n<=10;++n) {bool hung=false;clock_us+=500000;cpRun();CHECK(!r->submit.hangCheck(&hung));if(hung)return n;}
    return 0;
}
static bool detected(unsigned n) {return n>=5 && n<=6;}   /* fence seen, maybe one CP state change, 4 still: 2.5 to 3 s */
static IOReturn sendBusy(Rig *r,Client &c,uint32_t *f)
{
    IOReturn st=kIOReturnBusy;
    for(unsigned n=0;n<50 && st==kIOReturnBusy;++n) {st=send(r,c,f);if(st)clock_us+=9000;}
    return st;
}
static bool lost(const Client &c) {return c.vm.unusable() || c.vm.faults();}

int main()
{
    uint32_t f=0,g=0;
    NativeAdrenoRecovery out{};
    CHECK(nah_target("com.apple.WebKit") && nah_target("com.apple.WebKit.GPU") && !nah_target("backboardd") && !nah_target("") && !nah_target(nullptr) && !nah_target("com.apple.Web"));
    CHECK(nah_bannable("com.apple.WebKit") && nah_bannable("MobileNotes") && nah_bannable("SpringBoardX") && !nah_bannable("backboardd") && !nah_bannable("SpringBoard") &&
          !nah_bannable("kernel") && !nah_bannable("?") && !nah_bannable("") && !nah_bannable(nullptr));

    /* 1. everything off (A9): no injection, no alive job, no ban, the same words as before */
    {
        Rig *r=rig(0,0);
        CHECK(r->submit.armInjection()==kIOReturnNotReady && r->submit.injection()==NAH_OFF);
        CHECK(!send(r,r->web,&f) && f==1 && cp.waits==0 && fencemem[1]==1);
        cp.hangs={r->web.iova};
        CHECK(!send(r,r->web,&f) && !send(r,r->bb,&g) && detected(ticks(r)));
        gResets=0;gHook=0;
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && gResets==1 && out.guilty==&r->web.vm && out.replayed==1);
        CHECK(!lost(r->web) && !native_adreno_alive[0] && !native_adreno_bans[0] && !native_adreno_bans[1] && fencemem[NAH_ALIVE/4]==0);
        cp.hangs.clear();CHECK(!send(r,r->web,&f) && fencemem[1]==f);
    }
    /* 2. the injected hang: only WebKit's next submission, only WebKit banned, everyone else's queued work runs exactly once */
    {
        Rig *r=rig(1,0);
        CHECK(r->submit.armInjection()==kIOReturnSuccess);
        CHECK(!send(r,r->bb,&f) && !send(r,r->sb,&f) && r->submit.injection()==NAH_ARMED && cp.waits==0 && fencemem[1]==2);
        CHECK(!send(r,r->web,&f) && f==3 && r->submit.injection()==NAH_INJECTED && r->submit.injectedFence()==3 && r->submit.injectedVm()==&r->web.vm);
        CHECK(cp.stuck && fencemem[1]==2 && ran(r->web)==1);   /* its own work ran; the wait behind it holds the CP */
        uint32_t w2=0,b2=0,s2=0;
        CHECK(!send(r,r->bb,&b2) && !send(r,r->web,&w2) && !send(r,r->sb,&s2) && s2==6 && fencemem[1]==2);
        CHECK(r->submit.armInjection()==kIOReturnBusy);
        CHECK(detected(ticks(r)));
        gResets=0;gHook=0;
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && gResets==1 && out.fence==3 && out.guilty==&r->web.vm && out.replayed==3);
        CHECK(fencemem[1]==6 && ran(r->bb)==2 && ran(r->sb)==2 && ran(r->web)==1);   /* w2 never ran, its fence is done */
        CHECK(r->web.vm.unusable() && r->web.vm.faults()==1 && !lost(r->bb) && !lost(r->sb) && !lost(r->app) && !lost(r->kernel));
        CHECK(native_adreno_bans[0]==1 && !native_adreno_bans[1] && native_adreno_alive[0]==1 && native_adreno_alive[1]==1);
        CHECK(send(r,r->web,&f)==kIOReturnNotPermitted);
        CHECK(!send(r,r->bb,&f) && fencemem[1]==f && !r->submit.poisoned() && r->submit.injection()==NAH_OFF);
        CHECK(!r->submit.wait(w2,&ringclock,1000));
        r->submit.retireCompleted();CHECK(r->submit.outstanding()==0);
    }
    /* 3. two suspects at once: the hung job in front is blamed, the other one only when it hangs itself */
    {
        Rig *r=rig(1,0);
        CHECK(!r->submit.armInjection() && !send(r,r->web,&f));
        cp.hangs={r->app.iova};
        CHECK(!send(r,r->bb,&f) && !send(r,r->app,&f) && !send(r,r->sb,&g) && g==4 && ticks(r));
        gResets=0;
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && out.guilty==&r->web.vm && out.fence==1);
        CHECK(r->web.vm.unusable() && !lost(r->app) && !lost(r->bb) && !lost(r->sb) && fencemem[1]==2 && ran(r->bb)==1);
        CHECK(ticks(r));
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && gResets==2 && out.guilty==&r->app.vm && out.fence==3 && out.replayed==1);
        CHECK(r->app.vm.unusable() && !lost(r->bb) && !lost(r->sb) && fencemem[1]==4 && ran(r->sb)==1 && native_adreno_bans[0]==2);
        CHECK(native_adreno_alive[0]==2 && native_adreno_alive[1]==2);
    }
    /* 4. a hung job of backboardd or SpringBoard is dropped, its owner keeps the device */
    for(unsigned who=0;who<2;++who) {
        Rig *r=rig(1,0);Client &c=who?r->sb:r->bb;
        cp.hangs={c.iova};
        CHECK(!send(r,c,&f) && !send(r,r->web,&g) && ticks(r));
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && out.guilty==&c.vm && !lost(c) && !lost(r->web) && fencemem[1]==2);
        CHECK(!native_adreno_bans[0] && native_adreno_bans[1]==1);
        cp.hangs.clear();CHECK(!send(r,c,&f) && fencemem[1]==f);
    }
    /* 5. a reset that "worked" on a dead GPU, and one that writes wrong results: not alive, no client job runs, the submit object stops */
    for(unsigned kind=0;kind<2;++kind) {
        Rig *r=rig(1,0);
        CHECK(!r->submit.armInjection() && !send(r,r->web,&f) && !send(r,r->bb,&g) && ticks(r));
        static unsigned mode;mode=kind;
        const uint64_t before=clock_us;
        const IOReturn st=r->submit.recover([](void *,NativeAdrenoRing *ring,uint32_t n)->IOReturn {const IOReturn s=ring->restart(n);if(mode)cp.bad_copy=true;else cp.dead=true;return s;},nullptr,&ringclock,&out);
        CHECK(st==(kind?kIOReturnIOError:kIOReturnTimeout) && out.status==st && r->submit.poisoned() && ran(r->bb)==0);
        CHECK(native_adreno_alive[0]==1 && native_adreno_alive[1]==0 && clock_us-before<=NAH_ALIVE_US+2000);
        CHECK(send(r,r->bb,&f)==kIOReturnNotReady);
    }
    /* 6. the restart hook fails: nothing runs, stopped */
    {
        Rig *r=rig(1,0);
        CHECK(!r->submit.armInjection() && !send(r,r->web,&f) && !send(r,r->bb,&g) && ticks(r));
        gHook=kIOReturnIOError;
        CHECK(r->submit.recover(reset,nullptr,&ringclock,&out)==kIOReturnIOError && r->submit.poisoned() && !native_adreno_alive[0] && ran(r->bb)==0);
        gHook=0;
    }
    /* 7. a planned reset with nothing queued, then the hang in the same boot; each alive job has its own value */
    {
        Rig *r=rig(1,0);
        CHECK(!send(r,r->bb,&f));gResets=0;
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && !out.guilty && !out.replayed && native_adreno_alive[1]==1 && !native_adreno_bans[0]);
        const uint32_t first=native_adreno_alive[2];
        CHECK((first>>16)==0xa11e && native_adreno_alive[3]==first && native_adreno_alive[4]==first && native_adreno_alive[5]==first);
        CHECK(!ticks(r));
        CHECK(!r->submit.armInjection() && !send(r,r->web,&f) && f==2 && ticks(r));
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && gResets==2 && out.guilty==&r->web.vm && native_adreno_alive[1]==2 && native_adreno_alive[2]!=first);
        CHECK(!send(r,r->sb,&f) && fencemem[1]==f && !lost(r->sb));
    }
    /* 8. table mode 1 (this board): while the job is stuck the others get Busy, never a real error, until 10 s; without recovery the error stays */
    for(uint32_t on=0;on<2;++on) {
        Rig *r=rig(on,1);
        CHECK(!send(r,r->bb,&f));
        cp.hangs={r->web.iova};
        IOReturn st=kIOReturnBusy;
        for(unsigned n=0;n<50 && st==kIOReturnBusy;++n) {st=send(r,r->web,&g);clock_us+=9000;}
        CHECK(!st);
        const uint64_t start=clock_us;uint64_t until=0;
        for(unsigned n=0;n<4000 && !until;++n) {
            bool hung=false;if(!(n%8))(void)r->submit.hangCheck(&hung);
            st=send(r,r->bb,&f);CHECK(st==kIOReturnBusy || st==kIOReturnTimeout);
            if(st==kIOReturnTimeout)until=clock_us-start;
            clock_us+=60000;
        }
        if(on)CHECK(until>=10000000u && until<14000000u && native_adreno_bans[2]>0);
        else CHECK(until && until<=7000000u && !native_adreno_bans[2]);
        if(on) {
            CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && out.guilty==&r->web.vm && r->table==r->kernel.vm.ttbr0());
            st=kIOReturnBusy;for(unsigned n=0;n<50 && st==kIOReturnBusy;++n) {st=send(r,r->bb,&f);clock_us+=9000;}
            CHECK(!st && fencemem[1]==f && r->table==r->bb.vm.ttbr0());
        }
    }
    /* 8b. the board's mode (1) end to end: the injected hang, then another process hangs in the same boot. Only one address space is queued at
     * a time, so the second suspect waits with Busy, and is blamed by its own hang. */
    {
        Rig *r=rig(1,1);
        CHECK(!sendBusy(r,r->bb,&f) && !r->submit.armInjection() && !sendBusy(r,r->web,&f) && r->submit.injection()==NAH_INJECTED);
        const uint32_t hung=f;
        CHECK(!send(r,r->web,&g) && g==hung+1 && fencemem[1]==hung-1);   /* WebKit's second job, queued behind its hang */
        cp.hangs={r->app.iova};
        CHECK(send(r,r->app,&f)==kIOReturnBusy && send(r,r->bb,&f)==kIOReturnBusy && send(r,r->sb,&f)==kIOReturnBusy);
        CHECK(detected(ticks(r)));gResets=0;gHook=0;
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && out.guilty==&r->web.vm && out.fence==hung && out.replayed==1);
        CHECK(r->web.vm.unusable() && !lost(r->app) && !lost(r->bb) && !lost(r->sb) && fencemem[1]==g && ran(r->web)==1);
        CHECK(!sendBusy(r,r->bb,&f) && fencemem[1]==f && r->table==r->bb.vm.ttbr0());
        CHECK(!sendBusy(r,r->app,&g) && g==f+1 && fencemem[1]==f && ticks(r));
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && gResets==2 && out.guilty==&r->app.vm && r->app.vm.unusable());
        CHECK(!lost(r->bb) && !lost(r->sb) && !sendBusy(r,r->sb,&f) && fencemem[1]==f && !sendBusy(r,r->bb,&f) && fencemem[1]==f && native_adreno_bans[0]==2);
    }
    /* 9. the way out: the CPU ends the wait, nothing is reset or banned; it cannot be armed again (its word is spent) */
    {
        Rig *r=rig(1,0);
        CHECK(r->submit.releaseInjection()==kIOReturnNotReady);
        CHECK(!r->submit.armInjection() && !send(r,r->web,&f) && !send(r,r->bb,&g) && fencemem[1]==0);
        CHECK(!r->submit.releaseInjection() && r->submit.injection()==NAH_RELEASED);cpRun();
        CHECK(fencemem[1]==2 && !lost(r->web) && r->submit.armInjection()==kIOReturnBusy && !ticks(r));
    }
    /* 10. disarmed: WebKit's submission is untouched; the largest submission has room for the wait */
    {
        Rig *r=rig(1,0);
        CHECK(!r->submit.armInjection());r->submit.disarmInjection();
        CHECK(!send(r,r->web,&f) && fencemem[1]==1 && cp.waits==0);
        CHECK(!r->submit.armInjection() && !send(r,r->web,&f,NativeAdrenoSubmitMaxBuffers) && cp.stuck && fencemem[1]==1);
    }
    std::printf("PASS test_hang: off = as before; 1 injected hang (WebKit alone banned, 3 jobs replayed once), 2 suspects in 2 recoveries, backboardd and "
                "SpringBoard never banned, dead GPU and wrong result caught, failed hook, planned + hang in one boot, Busy until 10 s, release, disarm\n");
    return 0;
}
