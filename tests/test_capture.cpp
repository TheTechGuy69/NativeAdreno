/* SPDX-License-Identifier: MIT */
/* gr2: the capture, the buffers' history, the healthy sample, the slow-job rows and the killed count over the real submit, ring, VM and client code.
 * test_hang.cpp's phone (its CP runs the ring; an IB in cp.hangs never ends), plus the A8xx registers as Linux names them. */
#define main hang_main
#include "test_hang.cpp"
#undef main
#include "NativeAdrenoUserClient.h"
#include "AdrenoPM4.h"
extern "C" uint64_t (*native_adreno_vm_now_us)(void);
static uint64_t nowUs() {return clock_us;}
/* ---- the registers behind the selectors; what somebody else left in them ---- */
static const uint32_t Old=0x3000,OldDbg=0x41;
static struct {
    uint32_t aperture,dbg[2],int0,refuse_read;bool refuse_write,sticky,dead_registers;unsigned reads,writes,illegal;
    struct {uint64_t base;uint32_t size,reached;} ib[2][3];
} a8;
static int aread(uint32_t reg,uint32_t *v)
{
    ++a8.reads;
    if(reg==a8.refuse_read)return 1;
    *v=0;
    if(reg==NAC_APERTURE) {*v=a8.aperture;return 0;}
    if(reg==NAC_INT0) {*v=a8.int0;return 0;}
    const int p=a8.aperture==0x1000?0:a8.aperture==0x2000?1:-1;
    const bool behind=reg==NAC_DBG_DATA || reg==NAC_DBG_ADDR || (reg>=0x0900 && reg<=0x0923) || reg==0x08b3 || reg==0x08b7 || reg==0x084f || reg==0x08bb;
    if(behind && p<0) {++a8.illegal;return 0;}
    if(a8.dead_registers && behind && reg!=NAC_DBG_ADDR) {*v=0xdeafbead;return 0;}
    const uint32_t chosen=p<0?0:a8.dbg[p];
    if(reg==NAC_DBG_ADDR)*v=chosen;
    else if(reg==Rptr || reg==0x080a)*v=cp.rptr;
    else if(reg==Wptr)*v=cp.wptr;
    else if(reg>=0x0900 && reg<=0x090b) {
        const auto &i=a8.ib[p][(reg-0x0900)/4];const unsigned k=(reg-0x0900)%4;
        *v=k==0?(uint32_t)i.base:k==1?(uint32_t)(i.base>>32):k==2?i.size-i.reached:i.size;
    } else if(reg==NAC_DBG_DATA && chosen>=NAC_DBG_FIRST && chosen<=NAC_DBG_LAST) {
        const auto &i=a8.ib[p][(chosen-NAC_DBG_FIRST)/4];const unsigned k=(chosen-NAC_DBG_FIRST)%4;
        *v=k==0?(uint32_t)i.base:k==1?(uint32_t)(i.base>>32):k==2?i.size:i.reached;
    }
    return 0;
}
static int awrite(uint32_t reg,uint32_t v)
{
    ++a8.writes;
    if(a8.refuse_write)return 1;
    if(reg==NAC_APERTURE) {CHECK(v==Old || v==0x1000 || v==0x2000);if(!(a8.sticky && v==Old))a8.aperture=v;}
    else if(reg==NAC_DBG_ADDR) {CHECK(a8.aperture!=Old && (v==OldDbg || (v>=NAC_DBG_FIRST && v<=NAC_DBG_LAST)));a8.dbg[a8.aperture==0x2000]=v;}
    else CHECK(!"a write outside the two selectors");
    return 0;
}
static void phone(uint32_t watch)
{
    a8={};a8.aperture=Old;a8.dbg[0]=a8.dbg[1]=OldDbg;native_adreno_watch=watch;native_adreno_capture_io={aread,awrite};native_adreno_vm_now_us=nowUs;
    std::memset((void *)&native_adreno_watched,0,sizeof native_adreno_watched);std::memset((void *)&native_adreno_life,0,sizeof native_adreno_life);
}
static void clean() {CHECK(a8.aperture==Old && a8.dbg[0]==OldDbg && a8.dbg[1]==OldDbg && !a8.illegal);}
/* a hang check, and the board's look after it, as its thread does */
static void check(Rig *r,bool *h) {const unsigned w=a8.writes;CHECK(!r->submit.hangCheck(h) && a8.writes==w);if(native_adreno_watched.look_fence)CHECK(r->submit.slowLook() && a8.writes==w+3);}
static unsigned wait4(Rig *r) {unsigned n=0;bool h=false;while(n<12 && !h) {clock_us+=500000;++n;check(r,&h);}return h?n:0;}
static uint32_t *words(Client &c) {return static_cast<uint32_t *>(c.object.mapping());}
static uint32_t seven(uint32_t op,uint32_t n) {uint32_t h=0;CHECK(AdrenoPM4Type7(op,n,&h)==AdrenoPM4Success);return h;}
static uint32_t four(uint32_t reg,uint32_t n) {uint32_t h=0;CHECK(AdrenoPM4Type4(reg,n,&h)==AdrenoPM4Success);return h;}
static bool counts(Rig *r) {const NativeAdrenoSubmitStats s=r->submit.stats();return s.submissions==s.completed+s.killed+r->submit.outstanding();}
static const NacWaitFact *waitAt(const NacCapture &c,uint64_t at) {for(uint32_t i=0;i<c.waits;++i)if(c.wait[i].w.at==at)return &c.wait[i];return nullptr;}

int main()
{
    uint32_t f=0,g=0;NativeAdrenoRecovery out{};static NacCapture c;
    /* 0. switched off: a hang and its recovery touch no register and keep no list, as before */
    {
        Rig *r=rig(1,0);phone(0);cp.hangs={r->web.iova};
        CHECK(!send(r,r->web,&f) && ticks(r) && !r->submit.capture(&c));
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && out.guilty==&r->web.vm);
        CHECK(!a8.reads && !a8.writes && !native_adreno_life.count && !native_adreno_watched.slow_count && !native_adreno_watched.looks);
    }
    /* 1. WebKit's job waits for a value in its own buffer that the CPU sees and RAM does not hold: everything is in the capture */
    {
        Rig *r=rig(1,0);phone(NAC_WATCH_CAPTURE|NAC_WATCH_SHADOW);
        CHECK(!send(r,r->bb,&f));const uint32_t before=f;
        uint32_t *w=words(r->web);const uint64_t value=r->web.iova+0x1800;
        unsigned n=0;
        w[n++]=four(0x8000,2);w[n++]=seven(0x3c,5);w[n++]=7;   /* a register write whose payload looks like a wait */
        for(unsigned i=0;i<40;++i)w[n++]=seven(0x10,0);
        const unsigned wait=n;w[n++]=seven(0x3c,6);w[n++]=3|1<<4;w[n++]=(uint32_t)value;w[n++]=0;w[n++]=0x55;w[n++]=0xffffffff;w[n++]=16;
        const unsigned after=n;w[n++]=seven(0x26,0);for(unsigned i=0;i<30;++i)w[n++]=seven(0x10,0);
        w[0x1800/4]=0x55;                                                         /* the kernel's view */
        native_adreno_dram_read32=[](uint64_t,uint32_t *v) {*v=0x44;return 0;};    /* RAM */
        cp.hangs={r->web.iova};
        CHECK(!send(r,r->web,&f) && !send(r,r->bb,&g));
        for(unsigned p=0;p<2;++p)a8.ib[p][0]={r->web.iova,1024,p?after+5:after};
        CHECK(wait4(r));clock_us+=100000;
        const uint32_t reads=cp.regs[0];CHECK(r->submit.capture(&c) && c.ok && cp.regs[0]==reads);clean();
        CHECK(c.fence==f && c.done==f-1 && c.last==g && c.before_fence==before && c.before_tag==nat_tag("backboardd") && c.tag==nat_tag("com.apple.WebKit"));
        CHECK(c.age_ms>=2500 && c.age_ms<=3200 && c.ib_count==1 && c.ib[0].iova==r->web.iova && c.ib[0].words==1024 && c.ib[0].live);
        CHECK(c.jobs==2 && c.job[0].fence==f && c.job[1].fence==g && c.job[1].tag==nat_tag("backboardd"));
        CHECK(c.regs[0].ok && c.regs[1].ok && !c.regs[0].left && c.regs[0].aperture_old==Old && c.regs[1].aperture_back==Old && nac_position(&c.regs[0])==nac_position(&c.regs[1]) && c.fault_ok);
        const NacWaitFact *x=waitAt(c,value);
        CHECK(x && x->w.kind==1 && x->w.function==3 && x->w.want==0x55 && x->cpu==0x55 && x->ram==0x44 && x->over==1 && x->live==1 && !x->late);
        CHECK(x->base==r->web.iova && x->bytes==8192 && c.waits==1);
        bool shown=false;
        for(uint32_t i=0;i<c.windows;++i) {
            const NacWindow &q=c.window[i];
            if(q.level==1 && !q.pipe) {
                CHECK(q.ok && q.pos.base==r->web.iova && q.pos.reached==after && q.first==r->web.iova+4*(after-NAC_BACK) && q.word[q.stop]==w[after]);
                CHECK(q.at==(int)NAC_BACK && q.before==(int)(NAC_BACK-(after-wait)));shown=true;
            }
            if(q.level>1)CHECK(!q.ok);
        }
        CHECK(shown);
        /* 1a. gr2b: a buffer is mapped there but reading it fails (gr2 on the phone said "no buffer"): said, and never taken for a good window */
        fixture.cache_fail_call=fixture.cache_calls+1;
        {static NacCapture bad;CHECK(r->submit.capture(&bad));unsigned unread=0,none=0;
         for(uint32_t i=0;i<bad.windows;++i) {const NacWindow &q=bad.window[i];unread+=q.unread;none+=q.pos.base && !q.ok && !q.unread;CHECK(!(q.ok && q.unread));}
         CHECK(unread==1 && !none);}
        fixture.cache_fail_call=0;clean();
        native_adreno_dram_read32=nullptr;
        /* 1b. the recovery: the killed job is counted, and its row says what each rule said */
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && out.guilty==&r->web.vm && r->submit.stats().killed==1);
        CHECK(!r->submit.outstanding() || !r->submit.retireCompleted());CHECK(counts(r) && r->submit.stats().submissions==3 && r->submit.stats().completed==2);
        const NacSlowRow &s=native_adreno_watched.slow[0];
        CHECK(native_adreno_watched.slow_count==1 && s.fence==f && s.end==2 && s.old_ms && s.still_ms && !s.detector_ms && !s.moved && !native_adreno_watched.wrong);
        CHECK(!r->submit.capture(&c));   /* nothing stuck any more */
    }
    /* 2. the fence block: the injected wait is in the ring, its word on the driver's own page; both pipes read to the end of their buffer */
    {
        Rig *r=rig(1,0);phone(NAC_WATCH_CAPTURE);
        CHECK(!r->submit.armInjection() && !send(r,r->web,&f) && cp.stuck);
        a8.ib[0][0]={r->web.iova,2048,2048};
        CHECK(ticks(r) && !a8.reads && !native_adreno_watched.look_fence && r->submit.capture(&c) && c.ok);clean();   /* the new rule off: the checks read nothing */
        const NacWaitFact *x=waitAt(c,FenceIova+NAH_HOLD);
        CHECK(x && x->live==2 && x->w.want==1 && x->cpu!=1 && !x->over);
        CHECK(!native_adreno_watched.slow_count);   /* the shadow rule has its own switch */
    }
    /* 3. registers the board refuses, or an aperture that does not go back: said so, the memory part is still there, and the selectors are put back */
    {
        Rig *r=rig(1,0);phone(NAC_WATCH_CAPTURE);cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f) && ticks(r));
        a8.refuse_read=0x0918;CHECK(r->submit.capture(&c) && !c.ok && c.regs[0].refused==0x0918 && c.fence==f && c.ib_count==1);clean();
        a8.refuse_read=0;a8.refuse_write=true;CHECK(r->submit.capture(&c) && !c.ok && c.regs[0].refused==NAC_APERTURE);
        a8.refuse_write=false;a8.sticky=true;CHECK(r->submit.capture(&c) && c.regs[0].left);
    }
    /* 4. the healthy sample: no write from any check, however many; one look when a job has just begun; right, wrong, not judged */
    {
        uint32_t seen=0;bool h;
        auto begin=[&](Rig *r) {   /* one job ends, the next begins and runs */
            seen=0;CHECK(!send(r,r->bb,&f));CHECK(!r->submit.healthyLook(&seen) && !r->submit.healthyLook(&seen));   /* idle: nothing */
            cp.hangs={r->web.iova};CHECK(!send(r,r->bb,&f) && !send(r,r->web,&f));
        };
        Rig *r=rig(1,0);phone(NAC_WATCH_CAPTURE);
        for(unsigned i=0;i<30;++i) {CHECK(!send(r,r->web,&f));clock_us+=500000;CHECK(!r->submit.hangCheck(&h) && !h);}
        CHECK(!a8.writes && !a8.reads);
        begin(r);a8.ib[0][0]={r->web.iova+64,1008,5};{uint32_t same=f-1;CHECK(!r->submit.healthyLook(&same) && same==f-1);}   /* already running for a while: not this one */
        CHECK(!a8.writes && r->submit.healthyLook(&seen));clean();
        CHECK(native_adreno_watched.sample.done==1 && native_adreno_watched.sample.by==3 && native_adreno_watched.sample.fence==f && a8.writes==2+2*13+1);
        const unsigned w=a8.writes;seen=1;CHECK(!r->submit.healthyLook(&seen) && a8.writes==w);   /* once in a boot */
        r=rig(1,0);phone(NAC_WATCH_CAPTURE);begin(r);a8.dead_registers=true;CHECK(r->submit.healthyLook(&seen));clean();
        CHECK(native_adreno_watched.sample.done==2);
        r=rig(1,0);phone(NAC_WATCH_CAPTURE);begin(r);a8.ib[1][0]={r->web.iova+8192-64,16,16};a8.refuse_read=0x0918;CHECK(r->submit.healthyLook(&seen));clean();
        CHECK(native_adreno_watched.sample.done==3);
        a8.refuse_read=0;const unsigned sent=a8.writes;NacRegs n{};   /* a selector that reads as asleep: no write of it */
        a8.aperture=NAC_ASLEEP;CHECK(!nac_read_regs(&native_adreno_capture_io,&n,1) && n.refused==NAC_APERTURE && a8.writes==sent);a8.aperture=Old;
        a8.dbg[0]=NAC_ASLEEP;CHECK(!nac_read_regs(&native_adreno_capture_io,&n,1) && n.refused==NAC_DBG_ADDR && a8.writes==sent+2 && a8.dbg[0]==NAC_ASLEEP);a8.dbg[0]=OldDbg;clean();
        NacSample s{};n={};n.ok=1;nac_sample_set(&s,&n,0,1,0,0);CHECK(s.done==3);
        s={};nac_sample_set(&s,&n,4,1,9,1);CHECK(s.done==1 && s.by==4);
        r=rig(1,0);phone(NAC_WATCH_SHADOW);begin(r);CHECK(!r->submit.healthyLook(&seen) && !a8.writes);   /* its own switch */
    }
    /* 5. slow jobs. One that moves: the old rule (blind on A8xx) calls it hung, the new one does not; it then finishes by itself */
    {
        Rig *r=rig(0,0);phone(NAC_WATCH_SHADOW);cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));
        unsigned old=0;{bool h;clock_us+=500000;CHECK(!r->submit.hangCheck(&h) && !native_adreno_watched.look_fence && !r->submit.slowLook() && !a8.writes);}   /* new: no look yet */
        for(unsigned n=0;n<12;++n) {bool h=false;clock_us+=500000;a8.ib[0][0]={r->web.iova,1024,n};check(r,&h);old+=h;}
        clean();CHECK(old && !native_adreno_watched.slow_count);
        cp.hangs.clear();cpRun();bool h=false;clock_us+=500000;check(r,&h);CHECK(!r->submit.retireCompleted());
        const NacSlowRow &s=native_adreno_watched.slow[0];
        CHECK(native_adreno_watched.slow_count==1 && s.fence==f && s.end==1 && s.old_ms && !s.new_ms && s.moved>=9 && !s.still_ms && s.ms>=5500);
        CHECK(!native_adreno_watched.wrong && counts(r) && !r->submit.stats().killed);
        /* one that does not move but is only slow: the new rule is wrong about it, and says so (-878) */
        cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));for(unsigned n=0;n<8;++n) {clock_us+=500000;check(r,&h);}
        cp.hangs.clear();cpRun();clock_us+=500000;check(r,&h);
        const NacSlowRow &t=native_adreno_watched.slow[1];
        CHECK(native_adreno_watched.slow_count==2 && t.end==1 && t.new_ms && t.why==2 && native_adreno_watched.wrong==1);
        /* three looks at one place, then the next, ten times over: slow, never "not moving" */
        cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));for(unsigned n=0;n<18;++n) {clock_us+=500000;a8.ib[0][0].reached=300+n/3;check(r,&h);}
        cp.hangs.clear();cpRun();clock_us+=500000;check(r,&h);
        CHECK(native_adreno_watched.slow_count==3 && !native_adreno_watched.slow[2].new_ms && !native_adreno_watched.slow[2].still_ms && native_adreno_watched.slow[2].moved>=5);
        /* the 10 s limit, for one that moves for ever */
        cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));for(unsigned n=0;n<24;++n) {clock_us+=500000;a8.ib[0][0].reached=400+n;check(r,&h);}
        cp.hangs.clear();cpRun();clock_us+=500000;check(r,&h);
        CHECK(native_adreno_watched.slow_count==4 && native_adreno_watched.slow[3].why==3 && native_adreno_watched.slow[3].new_ms>=10000 && native_adreno_watched.wrong==2);
        /* the detector: only a new edge counts; a bit an earlier check already saw never does */
        a8.int0=NAC_INT0_HANG;cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));clock_us+=500000;check(r,&h);clock_us+=500000;check(r,&h);cp.hangs.clear();cpRun();check(r,&h);   /* an earlier job's checks see it */
        cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));
        for(unsigned n=0;n<4;++n) {clock_us+=500000;a8.ib[0][0].reached=100+n;check(r,&h);}
        cp.hangs.clear();cpRun();check(r,&h);CHECK(native_adreno_watched.slow[4].end==1 && !native_adreno_watched.slow[4].detector_ms && !native_adreno_watched.slow[4].new_ms);
        a8.int0=0;cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));
        for(unsigned n=0;n<4;++n) {clock_us+=500000;a8.ib[0][0].reached=200+n;if(n==2)a8.int0=NAC_INT0_HANG;check(r,&h);}
        cp.hangs.clear();cpRun();check(r,&h);CHECK(native_adreno_watched.slow[5].detector_ms && native_adreno_watched.slow[5].why==1);
        /* gr2c, gr2b's hangs 2 and 3: the bit comes within the job's first 500 ms, so its first check already reads it. Clear at the check before: new */
        a8.int0=0;cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));clock_us+=500000;check(r,&h);cp.hangs.clear();cpRun();check(r,&h);
        cp.hangs={r->web.iova};CHECK(!send(r,r->web,&f));a8.int0=NAC_INT0_HANG;
        clock_us+=500000;a8.ib[0][0].reached=500;check(r,&h);CHECK(!native_adreno_watched.slow_count || native_adreno_watched.slow_count==6);
        for(unsigned n=0;n<4;++n) {clock_us+=500000;a8.ib[0][0].reached=501+n;check(r,&h);}
        cp.hangs.clear();cpRun();check(r,&h);
        CHECK(native_adreno_watched.slow_count==7 && native_adreno_watched.slow[6].detector_ms>=500 && native_adreno_watched.slow[6].detector_ms<=600 && native_adreno_watched.slow[6].why==1);
        a8.int0=0;
        /* quick jobs leave no row */
        const uint32_t rows=native_adreno_watched.slow_count;
        const unsigned w=a8.writes;for(unsigned n=0;n<10;++n) {CHECK(!send(r,r->web,&f));clock_us+=500000;check(r,&h);}
        CHECK(native_adreno_watched.slow_count==rows && a8.writes==w && !r->submit.slowLook());clean();
    }
    /* 5b. gr2c, the pure rule: the very first read ever is taken as old (as before); a refused read keeps what was known; after a recovery it is clear */
    {
        NacSlow s{};NacSlowRow o{};const uint32_t H=NAC_INT0_HANG;
        auto job=[&](uint32_t fence,int ok,uint32_t first,uint32_t later)->uint32_t {
            (void)nac_slow_step(&s,fence*1000000ull,fence,1,0,ok,first,&o);(void)nac_slow_step(&s,fence*1000000ull+500000,fence,1,0,1,later,&o);return s.row.detector_ms;};
        CHECK(!job(1,1,H,H));CHECK(!job(2,1,H,H));CHECK(!job(3,1,0,0));CHECK(job(4,1,H,H)==500);CHECK(!job(5,1,H,H));
        CHECK(!job(6,1,0,0));CHECK(!job(7,0,H,H));   /* its first read was refused: no base, not judged */
        CHECK(!job(8,1,0,0));CHECK(job(9,1,H,H)==500);(void)nac_slow_end(&s,9600000,2,&o);CHECK(s.seen_ok && job(10,1,H,H)==500);
        CHECK(!job(11,1,0,0));(void)nac_slow_end(&s,12000000,1,&o);CHECK(s.seen_ok && job(13,1,H,H)==500);
    }
    /* 5c. gr2c: from the start of the boot, before any healthy sample: the shadow rule decides by the detector alone, and nothing is written */
    {
        Rig *r=rig(1,0);phone(NAC_WATCH_CAPTURE|NAC_WATCH_SHADOW);bool h=false;
        cp.hangs={r->bb.iova};CHECK(!send(r,r->bb,&f));clock_us+=500000;CHECK(!r->submit.hangCheck(&h));   /* a job that runs at a check: the bit is seen clear */
        cp.hangs={r->web.iova};cpRun();CHECK(!send(r,r->web,&f));a8.int0=NAC_INT0_HANG;unsigned n=0;
        for(h=false;n<12 && !h;++n) {clock_us+=500000;CHECK(!r->submit.hangCheck(&h));}
        CHECK(h && !a8.writes && !native_adreno_watched.sample.done && r->submit.capture(&c) && c.ok);clean();CHECK(a8.writes);   /* the capture itself only after the hang is found */
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out) && native_adreno_watched.slow_count==1);
        const NacSlowRow &s=native_adreno_watched.slow[0];
        CHECK(s.fence==f && s.end==2 && s.why==1 && s.detector_ms && s.new_ms==s.detector_ms && s.new_ms<s.old_ms);
    }
    /* 5d. gr2c: BV's way to its place: the buffer from its start, and the state groups in force there */
    {
        Rig *r=rig(1,0);phone(NAC_WATCH_CAPTURE);uint32_t *w=words(r->web);const uint64_t base=r->web.iova,data=base+0x1000;
        for(unsigned i=0;i<64;++i)w[0x1000/4+i]=0xc0de0000+i;
        unsigned n=0;auto set=[&](std::vector<uint32_t> v) {w[n++]=seven(0x43,(uint32_t)v.size());for(uint32_t x:v)w[n++]=x;};
        const uint32_t lo=(uint32_t)data;
        set({6u<<24|4,lo,0});
        set({1u<<18,0,0});                                                       /* all off */
        set({2u<<24|7u<<20|5,lo,0, 3u<<24|1u<<20|40,lo+64,0, 40u<<24|4u<<20|2,lo+8,0, 9u<<24|3,0x7f000000,0});
        w[n++]=four(0x9314,2);w[n++]=0x43;w[n++]=0x70438003;                      /* a register write whose payload looks like a packet */
        set({3u<<24|1u<<17|4,lo,0});                                                /* group 3 off again */
        const unsigned place=n;set({5u<<24|4,lo,0});for(unsigned i=0;i<200;++i)w[n++]=seven(0x10,0);
        cp.hangs={base};CHECK(!send(r,r->web,&f) && ticks(r));
        a8.ib[0][0]={base,1024,n};a8.ib[1][0]={base,1024,place};
        CHECK(r->submit.capture(&c) && c.ok);clean();
        CHECK(c.lead_base==base && c.lead_at==base && c.lead_n==place && !c.lead_unread && c.groups_known && !std::memcmp(c.lead,w,4*place));
        unsigned on=0;for(auto &q:c.group)on+=q.set;
        CHECK(on==3 && c.group[2].n==5 && c.group[2].word[4]==0xc0de0004 && !c.group[3].set && c.group[40].n==2 && c.group[40].word[0]==0xc0de0002 && c.group[9].unread && !c.group[9].n && !c.group[5].set);
        /* further on: only the last words, and not from the start; one that fails to read is said */
        a8.ib[1][0]={base,1024,place+150};CHECK(r->submit.capture(&c) && c.lead_n==NAC_LEAD && c.lead_at==base+4*(place+150-NAC_LEAD));
        /* the deepest buffer wins; one that is not mapped is passed over */
        a8.ib[1][1]={0x7f000000,64,9};CHECK(r->submit.capture(&c) && c.lead_base==base);
        a8.ib[1][1]={data,64,4};CHECK(r->submit.capture(&c) && c.lead_base==data && c.lead_n==4 && !c.groups_known);
        a8.ib[1][1]={data,64,0};a8.ib[1][0].reached=0;CHECK(r->submit.capture(&c) && !c.lead_at && !c.lead_n);
        /* a group far longer than the room: cut, its real length is in the header */
        n=0;set({7u<<24|300,lo,0});a8.ib[1][0]={base,1024,n};a8.ib[1][1]={};CHECK(r->submit.capture(&c) && c.group[7].n==NAC_GROUP_WORDS && (c.group[7].header&0xffff)==300);
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out));
    }
    /* 6. buffers: the real client code. Freed while a job runs: kept (asked, not unmapped); the address used again only after the job */
    {
        Rig *r=rig(1,0);phone(NAC_WATCH_CAPTURE);gSelf="com.apple.WebKit";
        NativeAdrenoUserClient *u=new NativeAdrenoUserClient;
        CHECK(!u->open(NativeAdrenoAbiVersion,&r->web.vm,&r->submit,&r->ring,32,40));
        NativeAdrenoAbiQueueReply q{};CHECK(!u->createQueue(&q));
        NativeAdrenoAbiBoAllocReply b[4]{};
        for(unsigned i=0;i<4;++i) {
            NativeAdrenoAbiBoAlloc a{};a.bytes=4096;a.align_log2=12;CHECK(!u->allocBo(&a,&b[i]));
            NativeAdrenoAbiBoMap m{};m.handle=b[i].handle;m.iova=0x860000+0x1000*i;m.permissions=3;m.shareability=2;NativeAdrenoAbiBoMapReply mr{};
            if(i<2)CHECK(!u->mapBo(&m,&mr));
        }
        {   /* switched off: no line */
            native_adreno_watch=0;NativeAdrenoAbiBoMap m{};m.handle=b[3].handle;m.iova=0x864000;m.permissions=3;m.shareability=2;NativeAdrenoAbiBoMapReply mr{};
            CHECK(!u->mapBo(&m,&mr) && native_adreno_life.count==2);native_adreno_watch=NAC_WATCH_CAPTURE;
        }
        CHECK(native_adreno_life.count==2 && native_adreno_life.e[0].kind==NAC_MAPPED && native_adreno_life.e[1].iova==0x861000);
        NativeAdrenoAbiSubmit *s=new NativeAdrenoAbiSubmit{};s->queue=q.queue;s->buffer_count=1;s->buffers[0].handle=b[0].handle;s->buffers[0].iova=0x860000;s->buffers[0].bytes=64;
        NativeAdrenoAbiSubmitReply reply{};cp.hangs={0x860000};CHECK(!u->submit(s,&reply,&ringclock));
        a8.ib[0][0]={0x860000,16,16};
        NativeAdrenoAbiBoFree fr{b[1].handle};CHECK(!u->freeBo(&fr));   /* a buffer the job may read */
        CHECK(native_adreno_life.count==3 && native_adreno_life.e[2].kind==NAC_FREE_ASKED && native_adreno_life.e[2].need==reply.fence);
        NativeAdrenoAbiBoMap m{};m.handle=b[2].handle;m.iova=0x862000;m.permissions=3;m.shareability=2;NativeAdrenoAbiBoMapReply mr{};CHECK(!u->mapBo(&m,&mr));
        CHECK(ticks(r) && r->submit.capture(&c) && c.ok);
        CHECK(c.life.complete && c.life.total[NAC_L_ASKED]==1 && c.life.total[NAC_L_NEW]==1 && !c.life.total[NAC_L_TOO_EARLY] && !c.life.total[NAC_L_PAGE] && c.life.n==2);
        CHECK(!r->submit.recover(reset,nullptr,&ringclock,&out));
        fr.handle=b[2].handle;CHECK(!u->freeBo(&fr));   /* the job is gone: both are unmapped now */
        unsigned unmapped=0;for(uint32_t i=0;i<native_adreno_life.count;++i)unmapped+=native_adreno_life.e[i].kind==NAC_UNMAPPED;
        CHECK(unmapped==2);
    }
    /* 7. the history's classes, on events the driver must never produce, and a list too short to say */
    {
        static NacLifeLog l;int job_vm=0,other=0;const NacJobId j{&job_vm,100,50,10000};static NacLifeView v;
        auto add=[&](uint64_t ms,uint32_t kind,uint64_t handle,uint64_t iova,uint64_t page,const void *vm,uint32_t need,uint32_t done,uint32_t imported) {
            NacLife e{ms,handle,iova,4096,page,vm,need,done,kind,imported};nac_life_add(&l,&e);};
        add(5000,NAC_MAPPED,10,0x1000,0x70000,&job_vm,0,0,0);
        add(5000,NAC_UNMAPPED,9,0x9000,0x72000,&job_vm,90,90,0);      /* long before */
        add(9000,NAC_UNMAPPED,11,0x5000,0x71000,&job_vm,98,98,0);     /* shortly before the job */
        add(10100,NAC_UNMAPPED,12,0x6000,0x73000,&job_vm,100,99,0);   /* too early */
        add(10200,NAC_UNMAPPED,13,0x7000,0x74000,&job_vm,100,100,0);  /* the job was over */
        add(10300,NAC_MAPPED,60,0x5000,0x75000,&job_vm,0,99,0);       /* the freed address again */
        add(10400,NAC_MAPPED,3,0x5000,0x71000,&other,0,99,0);         /* its memory, to another process */
        add(10500,NAC_MAPPED,4,0x5000,0x76000,&other,0,99,0);         /* another process, nothing shared */
        add(10600,NAC_MAPPED,61,0xf000,0x77000,&job_vm,0,99,0);
        nac_life_view(&l,&j,&v);
        CHECK(v.complete && v.total[NAC_L_TOO_EARLY]==1 && v.total[NAC_L_BEFORE]==1 && v.total[NAC_L_ADDRESS]==1 && v.total[NAC_L_PAGE]==1 && v.total[NAC_L_NEW]==1 && v.n==5);
        CHECK(v.cls[0]==NAC_L_TOO_EARLY && v.row[0].handle==12 && v.cls[1]==NAC_L_PAGE && v.row[1].vm==&other);
        NacLife at;CHECK(nac_life_at(&l,&job_vm,0x5010,&at) && at.handle==60 && nac_life_at(&l,&job_vm,0x7000,&at) && at.kind==NAC_UNMAPPED && !nac_life_at(&l,&job_vm,0x20000,&at));
        for(unsigned i=0;i<NAC_LIFE;++i)add(9500+i,NAC_MAPPED,20,0x30000,0x78000,&other,0,99,0);
        nac_life_view(&l,&j,&v);CHECK(!v.complete);
        /* gr2b, hang 1 of gr2: 2908 events in its minute, 116 harmless frees just before it. All of them kept, and no class hides another */
        static NacLifeLog m;l=m;
        add(7900,NAC_MAPPED,20,0x30000,0x78000,&other,0,99,0);
        for(unsigned i=0;i<116;++i)add(8500+i,NAC_UNMAPPED,21+i%20,0x100000+0x1000*i,0x90000+0x1000*i,&job_vm,98,98,0);
        for(unsigned i=0;i<2700;++i)add(8700+i/3,NAC_MAPPED,20,0x30000,0x78000,&other,0,99,0);
        for(unsigned i=0;i<44;++i)add(10100+i,NAC_FREE_ASKED,41,0x200000+0x1000*i,0,&job_vm,100,99,0);
        for(unsigned i=0;i<4;++i)add(10200+i,NAC_MAPPED,70+i,0x300000+0x1000*i,0x200000+0x1000*i,&job_vm,0,99,0);
        nac_life_view(&l,&j,&v);
        CHECK(v.complete && v.total[NAC_L_BEFORE]==116 && v.total[NAC_L_ASKED]==44 && v.total[NAC_L_NEW]==4 && v.n==2*NAC_LIFE_EACH+4);
        CHECK(v.cls[0]==NAC_L_BEFORE && v.row[0].iova==0x100000+0x1000*115 && v.cls[NAC_LIFE_EACH]==NAC_L_ASKED && v.cls[2*NAC_LIFE_EACH]==NAC_L_NEW && v.row[2*NAC_LIFE_EACH].handle==73);
        CHECK(!v.cut);
        /* the most work there can be (half frees, half maps): it stops at the limit, says so, and the totals stay right */
        l=m;
        for(unsigned i=0;i<NAC_LIFE;++i)add(9000,i<NAC_LIFE/2?NAC_UNMAPPED:NAC_MAPPED,i<NAC_LIFE/2?20:60+i,0x1000ull*i,0x1000000ull+0x1000*i,&job_vm,98,98,0);
        nac_life_view(&l,&j,&v);CHECK(v.cut && v.total[NAC_L_BEFORE]==NAC_LIFE/2 && v.total[NAC_L_NEW]==NAC_LIFE/2);
        {uint32_t steps=5;(void)nac_life_class(&l,l.count-1,&j,&steps);CHECK(!steps);steps=NAC_LIFE_STEPS;(void)nac_life_class(&l,l.count-1,&j,&steps);CHECK(steps==NAC_LIFE_STEPS-(NAC_LIFE-1));}
    }
    /* 8. the packets: every header the kit makes is read back, broken parity is not */
    for(uint32_t op=0;op<128;++op)for(uint32_t n:{0u,1u,6u,300u}) {NacPacket p;const uint32_t h=seven(op,n);CHECK(nac_packet(h,&p) && p.type==7 && p.id==op && p.count==n && !nac_packet(h^(1u<<23),&p) && !nac_packet(h^(1u<<15),&p));}
    for(uint32_t reg:{0u,0x0807u,0x8000u,0xae03u})for(uint32_t n:{1u,2u,127u}) {NacPacket p;const uint32_t h=four(reg,n);CHECK(nac_packet(h,&p) && p.type==4 && p.id==reg && p.count==n && !nac_packet(h^(1u<<27),&p));}
    {NacWait w{1,3,5,0xff,0};CHECK(nac_wait_over(&w,0xf05) && !nac_wait_over(&w,6));w.function=5;CHECK(nac_wait_over(&w,6) && !nac_wait_over(&w,4));w.function=4;CHECK(!nac_wait_over(&w,5));}
    std::printf("PASS test_capture: off = no register, no list; the stuck wait named with the CPU's and RAM's value; injected wait on the fence page; refused registers and a stuck aperture "
                "said; healthy sample right/wrong/undecided; slow jobs with both rules' answers; killed job counted; frees, re-used addresses and pages\n");
    return 0;
}
