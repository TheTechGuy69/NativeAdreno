/* SPDX-License-Identifier: MIT */
/* gr2c: the context reset before every framed job (native_adreno_reset_every), over the real submit and ring code on test_hang.cpp's phone. The same
 * jobs are sent with the switch off and on: the CP must run the same jobs in the same order, with the same fences and the same address-space tables,
 * ban the same processes, and lose none of backboardd's. What it cannot show: what the real CP does in a reset, and what that costs. */
#define main hang_main
#include "test_hang.cpp"
#undef main
#include <string>
extern "C" {extern volatile uint32_t native_adreno_table_switches[];}
struct Trace {
    std::vector<uint64_t> ran,tables;std::vector<uint32_t> fences,resets;uint32_t bans[3],alive[2],count[3],switches;unsigned done,lost,hangs;
    bool same(const Trace &o) const {return ran==o.ran && tables==o.tables && fences==o.fences && !std::memcmp(bans,o.bans,sizeof bans) && !std::memcmp(alive,o.alive,sizeof alive) && done==o.done && lost==o.lost && hangs==o.hangs;}
};
static uint32_t dice;
static uint32_t roll(uint32_t n) {dice=dice*1664525u+1013904223u;return (dice>>8)%n;}
static uint64_t seen_table;
/* as the user client does before each submission: a change of client is a context change (and asks for a reset, switch or not) */
static IOReturn sendAs(Rig *r,Client &c,uint32_t *f,size_t n=1) {r->ring.useContext(&c==&r->bb?1:&c==&r->sb?2:3);return send(r,c,f,n);}
/* 300 steps: jobs of four processes, 1 to 128 buffers, now and then one that never ends (with jobs behind it) and its recovery */
static Trace play(uint32_t every,unsigned table_mode,uint32_t seed)
{
    Trace t{};native_adreno_reset_every=every;const uint32_t switched=native_adreno_table_switches[0];for(auto &v:native_adreno_resets)v=0;
    Rig *r=rig(1,table_mode);dice=seed;gResets=0;gHook=0;seen_table=0;
    Client *who[4]={&r->bb,&r->bb,&r->sb,&r->app};NativeAdrenoRecovery out{};uint32_t f=0;
    auto note=[&](uint32_t fence) {t.fences.push_back(fence);if(r->table!=seen_table) {   /* which process: the address itself differs from run to run */
            seen_table=r->table;uint64_t which=99,i=0;
            for(Client *c:{&r->kernel,&r->bb,&r->web,&r->sb,&r->app}) {if(c->vm.ttbr0()==seen_table)which=i;++i;}
            CHECK(which!=99);t.tables.push_back(which);
        }};
    for(unsigned step=0;step<300;++step) {
        Client &c=*who[roll(4)];const size_t n=roll(10)?1+roll(12):NativeAdrenoSubmitMaxBuffers;
        const bool hang=!roll(40) && &c!=&r->app;
        if(hang)cp.hangs={c.iova};
        IOReturn st=kIOReturnBusy;for(unsigned k=0;k<50 && st==kIOReturnBusy;++k) {st=sendAs(r,c,&f,n);if(st)clock_us+=9000;}
        CHECK(!st);note(f);
        if(hang) {
            CHECK(cp.stuck);
            for(unsigned k=roll(4);k;--k) {Client &b=table_mode?c:*who[roll(4)];CHECK(!sendAs(r,b,&f));note(f);}
            CHECK(detected(ticks(r)));cp.hangs.clear();++t.hangs;
            CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && out.guilty==&c.vm);
        }
        CHECK(fencemem[1]==f && !cp.stuck);
        CHECK(!r->submit.retireCompleted() || !r->submit.outstanding());
    }
    t.ran=cp.ran;t.resets=cp.resets;t.done=r->submit.stats().completed;t.lost=lost(r->bb)+2*lost(r->sb)+4*lost(r->app);
    CHECK(!r->submit.poisoned() && !r->submit.outstanding() && r->submit.stats().submissions==r->submit.stats().completed+r->submit.stats().killed);
    for(unsigned i=0;i<3;++i) {t.bans[i]=native_adreno_bans[i];t.count[i]=native_adreno_resets[i];}
    for(unsigned i=0;i<2;++i)t.alive[i]=native_adreno_alive[i];
    t.switches=native_adreno_table_switches[0]-switched;
    delete r;gRig=nullptr;return t;
}
int main()
{
    unsigned jobs=0,before=0,hangs=0,added=0;
    for(unsigned mode=0;mode<2;++mode)for(uint32_t seed=1;seed<=6;++seed) {
        const Trace off=play(0,mode,seed*7919),on=play(1,mode,seed*7919);
        CHECK(off.same(on));CHECK(!on.lost && !on.bans[0]);   /* backboardd and SpringBoard dropped jobs, never their device */
        CHECK(off.hangs);
        CHECK(!off.count[2] && off.count[1]>100+off.hangs && off.count[1]<off.count[0]-50);                          /* off: as before, only at a change of client */
        CHECK(on.count[0]==off.count[0] && on.count[1]==on.count[0] && on.count[2]==on.count[0]-off.count[1]);   /* on: every one, and the count of the added is right */
        CHECK(on.resets.size()>off.resets.size() && on.resets.size()>=on.fences.size()-on.hangs*5);
        CHECK(on.switches==off.switches);
        for(size_t i=0;i<on.resets.size();++i)CHECK(on.resets[i]!=~0u && (!i || on.resets[i]>=on.resets[i-1]));   /* each waited for the job before it */
        jobs+=on.count[0];before+=off.count[1];hangs+=on.hangs;added+=on.count[2];
    }
    /* each reset waits for the job before it: with a job running nothing behind it is reset */
    for(unsigned mode=0;mode<2;++mode) {
        native_adreno_reset_every=1;Rig *r=rig(1,mode);uint32_t f=0,g=0;
        CHECK(!sendBusy(r,r->bb,&f));const size_t before=cp.resets.size();CHECK(before==1);
        cp.hangs={r->bb.iova};CHECK(!send(r,r->bb,&f));CHECK(cp.stuck && cp.resets.size()==2 && cp.resets[1]==f-1);
        CHECK(!send(r,r->bb,&g) && !send(r,r->bb,&g));CHECK(cp.resets.size()==2 && fencemem[1]==f-1);
        cp.hangs.clear();cpRun();CHECK(fencemem[1]==g && cp.resets.size()==4 && cp.resets[2]==f && cp.resets[3]==f+1);
    }
    /* a full ring: the caller gets Busy (it sends again), no job is lost, cut or run twice; the ring wraps many times */
    unsigned queued[2];
    for(uint32_t every=0;every<2;++every) {
        native_adreno_reset_every=every;Rig *r=rig(1,1);uint32_t f=0;IOReturn st=kIOReturnSuccess;unsigned sent=0;
        for(unsigned round=0;round<20;++round) {
            cp.hangs={r->bb.iova};unsigned n=0;
            while(!(st=send(r,r->bb,&f,round%2?1:NativeAdrenoSubmitMaxBuffers))) {++n;CHECK(n<400);}
            CHECK(st==kIOReturnBusy && n && !r->submit.poisoned());sent+=n;if(!round)queued[every]=n;
            cp.hangs.clear();cpRun();CHECK(fencemem[1]==sent && f==0);
            CHECK(!r->submit.retireCompleted() || !r->submit.outstanding());
        }
        CHECK(!lost(r->bb) && r->submit.stats().submissions==sent && r->submit.stats().completed==sent);
    }
    CHECK(queued[1]>=2 && queued[1]<=queued[0]);
    /* a plain kernel submission (the alive check) never carries it; switched off again: as before */
    {
        native_adreno_reset_every=1;Rig *r=rig(1,0);uint32_t f=0;const uint32_t nop=0x70100000u|1u<<15|1u<<23;(void)nop;
        const uint32_t n0=native_adreno_resets[0];NativeAdrenoRecovery out{};
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && native_adreno_resets[0]==n0);
        native_adreno_reset_every=0;CHECK(!send(r,r->bb,&f) && !send(r,r->bb,&f) && !send(r,r->bb,&f));CHECK(native_adreno_resets[0]==n0+3 && cp.resets.size()==1);
    }
    std::printf("PASS test_reset: the switch off and on run the same jobs in the same order with the same fences, tables and bans (%u jobs, %u hangs with recovery, %u resets at a change of client as before, %u added, table mode 0 and 1); "
                "each reset waits for the job before it; full ring: Busy, nothing lost (%u jobs of 128 buffers fit, before %u); backboardd never banned\n",jobs,hangs,before,added,queued[1],queued[0]);
    return 0;
}
