/* SPDX-License-Identifier: MIT */
/* gr2f-log: a made-up memory fault over the real submit, ring, VM and history code. backboardd's buffers lie above 4 GiB as on the phone; the hardware
 * reports the address of one of them with a zero upper half, as in gr2f. */
#define main hang_main
#include "test_hang.cpp"
#undef main
#include "AdrenoPM4.h"
extern "C" uint64_t (*native_adreno_vm_now_us)(void);
static uint64_t nowUs() {return clock_us;}
static unsigned late_us;
static uint64_t slowUs() {return clock_us+=late_us;}
static uint32_t seven(uint32_t op,uint32_t n) {uint32_t h=0;CHECK(AdrenoPM4Type7(op,n,&h)==AdrenoPM4Success);return h;}
static const uint64_t Base4G=0x100000000ull;
static void high(Client &c,const char *name)   /* setup() with a 48-bit address space that starts at 4 GiB */
{
    std::memset(c.mmio,0,sizeof c.mmio);c.name=name;c.iova=Base4G+0x0f000000;
    c.io=(ArmSmmu4KIo){c.mmio,SMMU_BYTES,r32,r64,w32,w64,wb};
    uint32_t *m=c.mmio;
    m[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;m[0x24/4]=0x40000010;m[0x28/4]=0x1533;m[0]=0x436;
    for(unsigned i=0;i<8;++i)m[(0xc00+4*i)/4]=0x20000;
    m[0x800/4]=1u<<31|9;m[0xc00/4]=3;
    CHECK(!NativeAdrenoPrepareSmmuMemory(&c.tables,48,40,Base4G,0x10000000,0,65536,&c.arena,&c.state,&c.visibility));
    c.context=(ArmSmmu4KContextConfig){.lower=&c.arena.config,.lower_tables=&c.state.tables,.id0=m[0x20/4],.id2=m[0x28/4],.asid=9,.coherent_walk=1,.stall_on_fault=0,.continue_after_fault=1};
    ArmSmmu4KContextConfig actual=c.context;CHECK(ArmSmmu4KEncodeContext(&actual,&c.image)==ArmSmmu4KSuccess);
    m[0x1008/4]=c.image.cbar;m[0x1808/4]=c.image.cba2r;m[CB/4]=c.image.sctlr;m[(CB+0x10)/4]=c.image.tcr2;m[(CB+0x30)/4]=c.image.tcr;
    std::memcpy(m+(CB+0x20)/4,&c.image.ttbr0,8);std::memcpy(m+(CB+0x28)/4,&c.image.ttbr1,8);m[(CB+0x38)/4]=c.image.mair0;
    CHECK(!ArmSmmu4KAttachStreams(&c.io,&c.streams,c.routes,2,2,&c.context,&c.routed));
    NativeAdrenoVmRegion lower={&c.tables,&c.arena,&c.state};
    CHECK(!c.vm.attach(&c.io,&c.context,&c.streams,&lower,nullptr,1024,1000));
    CHECK(!c.object.allocate(0x8000,40,false,0x8000));CHECK(!c.vm.map(&c.object,0,c.iova,3,0,2,&c.handle));
}
static NafRecord o;
static bool take(NativeAdrenoSubmit &s,const NafRegs *regs,NafRecord *out) {return s.fault(regs,out,NAF_WHO) && s.fault(regs,out,NAF_JOB) && s.fault(regs,out,NAF_BUFFERS);}
extern "C" {extern volatile uint32_t native_adreno_stall_fault[32];}
static NafRegs regsFor(uint64_t far,const NativeAdrenoVm &vm)
{return {0,0x80000402,(uint32_t)far,(uint32_t)(far>>32),0x00150002,3,(uint32_t)vm.ttbr0(),(uint32_t)(vm.ttbr0()>>32),0,0,0x81};}
int main()
{
    CHECK(!strcmp(naf_unit(0,0),"CP") && !strcmp(naf_unit(3,0x81),"BR_SP") && !strcmp(naf_unit(3,7),"BR_TP") && !strcmp(naf_unit(3,16),"STCHE") && !strcmp(naf_unit(3,17),"UCHE (client unknown)") &&
          !strcmp(naf_unit(4,1),"CCU") && !strcmp(naf_unit(9,0),"UCHE_HPAC") && !strcmp(naf_unit(10,0),"unknown") && !strcmp(naf_unit(0x103,8),"BV_VFD"));
    static Client hi;static NativeAdrenoMemory texture,constants,far_buffer;uint32_t f=0,g=0;
    Rig *r=rig(1,0);native_adreno_vm_now_us=nowUs;native_adreno_watch=NAC_WATCH_CAPTURE;std::memset((void *)&native_adreno_life,0,sizeof native_adreno_life);
    high(hi,"backboardd");
    /* a texture at 4 GiB + 0x0f440000 (gr2f's fault lies in it), a constants buffer, and one buffer too big to search */
    const uint64_t tex=Base4G+0x0f440000,con=Base4G+0x0f100000,fault=0x0f44e180;uint64_t th=0,ch=0,bh=0;
    CHECK(!texture.allocate(0x10000,40,false,0x10000) && !hi.vm.map(&texture,0,tex,1,0,2,&th));
    CHECK(!constants.allocate(0x4000,40,false,0x4000) && !hi.vm.map(&constants,0,con,1,0,2,&ch));
    CHECK(!far_buffer.allocate(0x104000,40,false,0x104000) && !hi.vm.map(&far_buffer,0,Base4G+0x0f200000,1,0,2,&bh));
    uint32_t *w=static_cast<uint32_t *>(hi.object.mapping()),*k=static_cast<uint32_t *>(constants.mapping());
    std::memset(w,0,0x8000);std::memset(k,0,0x4000);std::memset(texture.mapping(),0,0x10000);std::memset(far_buffer.mapping(),0,0x104000);
    /* the job: a nested buffer, whose state group 5 names the texture correctly and group 6 with a zero upper half; group 7 is switched off */
    const uint64_t nested=hi.iova+0x1000,g5=hi.iova+0x2000,g6=hi.iova+0x2100,g7=hi.iova+0x2200;unsigned n=0;
    w[n++]=seven(0x10,0);w[n++]=seven(0x3f,3);w[n++]=(uint32_t)nested;w[n++]=(uint32_t)(nested>>32);w[n++]=16;w[n++]=seven(0x10,0);
    n=0x400;w[n++]=seven(0x43,9);w[n++]=5u<<24|8;w[n++]=(uint32_t)g5;w[n++]=(uint32_t)(g5>>32);w[n++]=6u<<24|8;w[n++]=(uint32_t)g6;w[n++]=(uint32_t)(g6>>32);
    w[n++]=7u<<24|1u<<17|8;w[n++]=(uint32_t)g7;w[n++]=(uint32_t)(g7>>32);
    w[0x802]=(uint32_t)tex+0x40;w[0x803]=1|3u<<17;                          /* right, with other fields above bit 17 */
    w[0x842]=(uint32_t)tex+0x80;w[0x843]=5u<<17;w[0x841]=0x77;                /* the culprit: upper half 0 */
    w[0x846]=(uint32_t)tex+0x100;w[0x847]=1;                               /* the last two words of that group */
    k[1023]=(uint32_t)tex;k[1024]=0;                                        /* another one, across two pieces of the search */
    k[4095]=(uint32_t)tex;                                                  /* the last word: nothing after it, never read past the end */
    static_cast<uint32_t *>(far_buffer.mapping())[8]=(uint32_t)tex;
    /* another process had a buffer at the reported address */
    NacLife e={};e.ms=5;e.handle=77;e.iova=0x0f400000;e.bytes=0x100000;e.vm=&r->web.vm;e.kind=NAC_UNMAPPED;nac_life_add(&native_adreno_life,&e);
    /* and backboardd one at +2 * 4 GiB that is gone */
    e.handle=88;e.iova=2*Base4G+0x0f440000;e.vm=&hi.vm;nac_life_add(&native_adreno_life,&e);
    e.handle=th;e.iova=tex;e.bytes=0x10000;e.kind=NAC_MAPPED;nac_life_add(&native_adreno_life,&e);   /* its own texture: not another process's */
    cp.hangs={hi.iova};
    CHECK(!send(r,r->web,&f));CHECK(!send(r,hi,&f) && !send(r,r->web,&g) && cp.stuck);
    clock_us+=70000;
    const NafRegs regs=regsFor(fault,hi.vm);
    const unsigned calls=fixture.cache_calls;
    CHECK(take(r->submit,&regs,&o));
    CHECK(o.job && o.fence==f && o.done==f-1 && o.last==g && o.waiting==2 && o.same_table && o.vm==&hi.vm && o.age_ms==70 && o.tag==nat_tag("backboardd"));
    CHECK(!o.look[0].live && !o.look[0].history && o.look[1].live && o.look[1].base==tex && o.look[1].bytes==0x10000 && o.look[1].handle==th && o.look[1].at==Base4G+fault);
    CHECK(!o.look[2].live && o.look[2].history && o.look[2].last.handle==88 && o.look[2].last.kind==NAC_UNMAPPED && !o.look[3].live && !o.look[3].history);
    CHECK(o.others==1 && o.other[0].e.handle==77 && o.other[0].half==0);
    CHECK(o.ranges==3 && o.segs==4 && o.seg[0].kind==NAF_IB && o.seg[1].kind==NAF_NESTED && o.seg[1].at==nested && o.seg[2].kind==NAF_GROUP && o.seg[2].at==g5 && o.seg[3].at==g6 && o.seg[3].parent==1);
    CHECK(o.words==1024+16+16 && !o.unread && !o.segs_lost && !std::memcmp(o.cmd,w,4096));
    CHECK(o.zeros==2 && o.zero[0].at==g6+8 && o.zero[0].kind==NAF_GROUP && o.zero[0].seg==3 && o.zero[0].want==1 && o.zero[0].word[o.zero[0].pos]==(uint32_t)tex+0x80 && o.zero[0].word[o.zero[0].pos-1]==0x77);
    CHECK(o.zero[1].at==con+4*1023 && o.zero[1].kind==NAF_BUFFER && o.zero[1].seg==(uint32_t)ch && o.zero[1].word[o.zero[1].pos]==(uint32_t)tex);
    CHECK(o.wholes==2 && o.whole[0].at==g5+8 && o.whole[1].at==g6+24 && o.whole[1].kind==NAF_GROUP && o.buffers==3 && o.buffers_big==1 && !o.buffers_late && !o.buffers_unread && !naf_missing(&o));
    CHECK(fixture.cache_calls>calls);
    /* upstream's 32 words, for the fault at tex+0xe180. A descriptor with other fields above bit 17 is not a 0 word: only the search above finds it */
    CHECK(!o.stall_fault[0] && !o.stall_fault[16] && o.stall_fault[30]==4 && o.stall_fault[31]==o.words);
    /* with a plain 0: no word equals the fault; the nearest base below it is group 6's tex+0x80 */
    w[0x843]=0;CHECK(take(r->submit,&regs,&o));
    CHECK(!o.stall_fault[0] && o.stall_fault[16]==(uint32_t)tex+0x80 && o.stall_fault[17]==0xe100 && o.stall_fault[18]==NAF_GROUP && o.stall_fault[19]==(uint32_t)g6 && o.stall_fault[20]==1);
    CHECK(o.stall_fault[21]==2 && o.stall_fault[22]==0xdeadbeef && o.stall_fault[25]==0xdeadbeef && !o.stall_fault[26] && o.stall_fault[27]==0x77 && o.stall_fault[28]==(uint32_t)tex+0x80 && !o.stall_fault[29]);
    CHECK(o.stall_fault[30]==4 && o.stall_fault[31]==o.words);
    for(unsigned i=0;i<32;++i)CHECK(native_adreno_stall_fault[i]==o.stall_fault[i]);
    {NafRegs x=regsFor((uint32_t)tex+0x80,hi.vm);CHECK(take(r->submit,&x,&o) && o.stall_fault[0]==1 && o.stall_fault[1]==1 && o.stall_fault[2]==NAF_GROUP && o.stall_fault[3]==(uint32_t)g6 && o.stall_fault[4]==1 &&
        o.stall_fault[5]==2 && o.stall_fault[6]==0xdeadbeef && o.stall_fault[13]==0x77 && o.stall_fault[14]==(uint32_t)tex+0x80 && !o.stall_fault[15] && !o.stall_fault[16]);}
    {NafRegs x=regsFor(Base4G+tex%Base4G+0x80,hi.vm);CHECK(take(r->submit,&x,&o) && !o.stall_fault[30]);}   /* a whole address: nothing to search */
    {   /* a nearer base before a farther one; an equal word that no 0 follows; one that is the last word of its buffer */
        const uint32_t k4=w[0x804],k5=w[0x805],k6=w[0x806],k7=w[0x807],last=w[0x847];
        w[0x804]=(uint32_t)tex+0x90;w[0x805]=0;w[0x806]=(uint32_t)tex+0x200;w[0x807]=7;w[0x847]=(uint32_t)tex+0x200;
        CHECK(take(r->submit,&regs,&o) && o.stall_fault[16]==(uint32_t)tex+0x90 && o.stall_fault[19]==(uint32_t)g5);
        {NafRegs x=regsFor((uint32_t)tex+0x200,hi.vm);CHECK(take(r->submit,&x,&o) && o.stall_fault[0]==2 && !o.stall_fault[1] && o.stall_fault[5]==6 && o.stall_fault[15]==7);}
        w[0x806]=0;CHECK(take(r->submit,&regs,&o));
        {NafRegs x=regsFor((uint32_t)tex+0x200,hi.vm);CHECK(take(r->submit,&x,&o) && o.stall_fault[0]==1 && o.stall_fault[5]==7 && o.stall_fault[14]==(uint32_t)tex+0x200 && o.stall_fault[15]==0xdeadbeef);}
        w[0x804]=k4;w[0x805]=k5;w[0x806]=k6;w[0x807]=k7;w[0x847]=last;
    }
    w[0x843]=5u<<17;CHECK(take(r->submit,&regs,&o));
    /* the parts: the first alone has who and where, and no words; a job that is gone in between is said and nothing of it is read */
    CHECK(r->submit.fault(&regs,&o,NAF_WHO) && o.job && o.look[1].live && !o.segs && !o.words && !o.buffers);
    CHECK(r->submit.fault(&regs,&o,NAF_JOB) && o.segs==4 && !o.buffers && o.stall_fault[30]==4);
    {const uint32_t was=o.fence;o.fence=g+9;CHECK(r->submit.fault(&regs,&o,NAF_BUFFERS) && o.gone && !o.buffers && (naf_missing(&o)&16));o.fence=was;}
    {CHECK(r->submit.fault(&regs,&o,NAF_WHO));o.vm=&r->web.vm;CHECK(r->submit.fault(&regs,&o,NAF_JOB) && o.gone && !o.segs);}
    CHECK(!r->submit.fault(&regs,&o,NAF_PARTS));
    /* the time limit; an unreadable buffer; a register that could not be read: all said */
    native_adreno_vm_now_us=slowUs;late_us=150000;CHECK(take(r->submit,&regs,&o) && o.buffers_late && (naf_missing(&o)&8) && o.zeros);
    native_adreno_vm_now_us=nowUs;
    fixture.cache_fail_call=fixture.cache_calls+1;CHECK(take(r->submit,&regs,&o) && o.seg[0].unread && o.unread==1 && (naf_missing(&o)&4));
    {const unsigned before=fixture.cache_calls;fixture.cache_fail_call=0;CHECK(take(r->submit,&regs,&o));fixture.cache_fail_call=fixture.cache_calls+(fixture.cache_calls-before);}
    CHECK(take(r->submit,&regs,&o) && o.buffers_unread==1 && naf_missing(&o)==8);fixture.cache_fail_call=0;
    {NafRegs bad=regs;bad.bad=1u<<5;CHECK(take(r->submit,&bad,&o) && naf_missing(&o)==1);}
    /* the table of the other process: its job is named, not the oldest; a table nobody has: the oldest */
    {NafRegs x=regsFor(fault,r->web.vm);CHECK(take(r->submit,&x,&o) && o.fence==g && o.same_table && o.vm==&r->web.vm && o.look[0].history && o.look[0].last.handle==77);}
    {NafRegs x=regs;x.ttbr_lo^=0x1000;CHECK(take(r->submit,&x,&o) && o.fence==f && !o.same_table);}
    /* nothing lies one or more halves higher: addresses just below the fault still count */
    CHECK(!hi.vm.unmap(ch));w[0x842]=0x0e000010;
    {NafRegs x=regsFor(0x0e000100,hi.vm);CHECK(take(r->submit,&x,&o) && o.ranges==1 && o.zeros==1 && o.zero[0].want==~0u);}
    /* nothing unfinished: no job, but who had the address is still said */
    cp.hangs.clear();cpRun();CHECK(take(r->submit,&regs,&o) && !o.job && !o.waiting && o.others==2 && (naf_missing(&o)&2));
    CHECK(!take(r->submit,nullptr,&o) && !take(r->submit,&regs,nullptr));
    /* the record changes nothing: the next job runs */
    CHECK(!send(r,hi,&f) && fencemem[1]==f && !r->submit.poisoned());
    std::puts("PASS fault record: gr2f's address found 4 GiB higher, the zero upper half found in a state group and in a constants buffer, freed and foreign buffers named, limits and unreadable parts said, nothing changed");
}
