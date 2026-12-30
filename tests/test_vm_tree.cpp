/* SPDX-License-Identifier: MIT */
/* gr2f: the old sorted array and the new tree of NativeAdrenoVm side by side, over the real memory, page-table and TLB code and a software
 * SMMU. Both get the same steps; every answer, every page-table entry and every refusal must be the same.
 * usage: test_vm_tree random <seed> <steps> | faults | worst <pages>      (built with -fno-access-control: it reads the tree itself) */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoVm.h"
#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s (step %llu)\n",__LINE__,#x,(unsigned long long)gStep);std::exit(1);}}while(0)
static uint64_t gStep;
#define BYTES 0x40000
#define CB 0x22000
extern "C" {extern volatile uint32_t native_adreno_vm_tree,native_adreno_vm_tree_state[2];extern volatile uint64_t native_adreno_vm_unmap_longest,native_adreno_vm_phase_us[2][8];
    extern uint64_t (*native_adreno_vm_now_us)(void);}
static uint64_t nowUs() {return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation)
{CHECK(mapping && bytes);++fixture.cache_calls;return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *) {return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
void NativeAdrenoNotePhase(unsigned,size_t) {}
bool NativeAdrenoPagesUncached(const NativeAdrenoPhysicalSpan *,size_t) {return false;}
extern "C" unsigned int native_pmap_user_mappings(ppnum_t,void **,uint64_t *,char *) {return 0;}

struct World {   /* one address space with registers of its own */
    uint32_t regs[BYTES/4]{};
    unsigned calls=0,fail_call=0;uint64_t tlb=0,syncs=0;
    ArmSmmu4KIo io{};ArmSmmu4KStreamState streams{};ArmSmmu4KContextConfig context{};
    NativeAdrenoTablePages tables;ArmSmmu4KLiveArena arena{};ArmSmmu4KLiveState state{};ArmSmmu4KLiveVisibility visibility{};
    NativeAdrenoVm vm;uint64_t table_next=0;
    bool event() {return ++calls==fail_call;}
    void init(bool tree,size_t pages,unsigned bits,uint64_t base,uint64_t table_base) {
        io={this,BYTES,
            [](void *c,size_t at,uint32_t *v) {World *w=(World *)c;if(w->event())return 1;*v=w->regs[at/4];return 0;},
            [](void *c,size_t at,uint64_t *v) {World *w=(World *)c;if(w->event())return 1;std::memcpy(v,w->regs+at/4,8);return 0;},
            [](void *c,size_t at,uint32_t v) {World *w=(World *)c;if(w->event())return 1;if(at==CB+0x610 || at==CB+0x618)++w->tlb;if(at==CB+0x7f0)++w->syncs;w->regs[at/4]=v;return 0;},
            [](void *c,size_t at,uint64_t v) {World *w=(World *)c;if(w->event())return 1;if(at==CB+0x620)++w->tlb;std::memcpy(w->regs+at/4,&v,8);return 0;},
            [](void *c) {return (int)((World *)c)->event();}};
        regs[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;regs[0x24/4]=0x40000010;regs[0x28/4]=bits==48?0x1533:0x1433;regs[0]=0x436;
        for(unsigned i=0;i<8;++i)regs[(0xc00+4*i)/4]=0x20000;
        regs[0x800/4]=1u<<31|9;regs[0xc00/4]=3;
        const uint64_t keep=fixture.next_physical;fixture.next_physical=table_base;
        CHECK(!NativeAdrenoPrepareSmmuMemory(&tables,bits,40,base,pages*4096,0,pages,&arena,&state,&visibility));
        table_next=fixture.next_physical;fixture.next_physical=keep;
        context=(ArmSmmu4KContextConfig){.lower=&arena.config,.lower_tables=&state.tables,.id0=regs[0x20/4],.id2=regs[0x28/4],.asid=1,.coherent_walk=1,
            .stall_on_fault=0,.continue_after_fault=1};
        ArmSmmu4KContextConfig actual=context;ArmSmmu4KContextImage image;CHECK(ArmSmmu4KEncodeContext(&actual,&image)==ArmSmmu4KSuccess);
        regs[0x1008/4]=image.cbar;regs[0x1808/4]=image.cba2r;regs[CB/4]=image.sctlr;regs[(CB+0x10)/4]=image.tcr2;regs[(CB+0x30)/4]=image.tcr;
        std::memcpy(regs+(CB+0x20)/4,&image.ttbr0,8);std::memcpy(regs+(CB+0x28)/4,&image.ttbr1,8);regs[(CB+0x38)/4]=image.mair0;
        static ArmSmmu4KStream routes[2]={{2,0},{4,1}};ArmSmmu4KStreamResult r;
        CHECK(ArmSmmu4KAttachStreams(&io,&streams,routes,2,2,&context,&r)==ArmSmmu4KSuccess);
        NativeAdrenoVmRegion lower={&tables,&arena,&state};
        native_adreno_vm_tree=tree;
        CHECK(!vm.attach(&io,&context,&streams,&lower,nullptr,1048576,1000));CHECK(vm.tree_==tree);
        native_adreno_vm_tree=!tree;   /* a later change of the switch must not reach a living address space */
    }
    /* A map takes its table pages from this world's own physical range, so both worlds see the same physical memory otherwise. */
    IOReturn map(NativeAdrenoMemory *m,unsigned upper,uint64_t iova,unsigned p,unsigned wb,unsigned sh,uint64_t *h) {
        const uint64_t keep=fixture.next_physical;fixture.next_physical=table_next;
        const IOReturn r=vm.map(m,upper,iova,p,wb,sh,h);
        table_next=fixture.next_physical;fixture.next_physical=keep;return r;
    }
    uint64_t entry(uint64_t va) {   /* the page-table entry as the GPU's walker finds it */
        const ArmSmmu4KTablePages *p=arena.pages;uint64_t at=arena.config.table_physical;
        for(unsigned level=state.tables.start_level;;++level) {
            const volatile uint64_t *t=p->find(p->cookie,at);CHECK(t);
            const unsigned shift=39-9*level;const uint64_t v=t[(va>>shift)&511];
            if(level==3 || !v)return v;
            at=v&UINT64_C(0x0000fffffffff000);
        }
    }
    /* The tree itself: every live mapping once, addresses rising, priorities a heap. Returns the depth. */
    unsigned tree(uint32_t n,uint64_t low,uint64_t high,size_t *count) {
        if(!n)return 0;
        const auto &m=vm.mappings_[n-1];CHECK(m.memory && m.iova>=low && m.iova+m.memory->bytes()-1<=high);++*count;
        for(uint32_t c:{m.left,m.right})if(c)CHECK(vm.mappings_[c-1].priority<=m.priority);
        const unsigned a=m.iova?tree(m.left,low,m.iova-1,count):0,b=tree(m.right,m.iova+m.memory->bytes(),high,count);
        return 1+(a>b?a:b);
    }
};
struct Object {uint64_t iova=0,physical=0,handle=0;size_t pages=0;unsigned p=0,wb=0,sh=0,jobs=0;NativeAdrenoMemory memory[2];};

static bool same(World &a,World &b)
{
    const auto x=a.vm.lastResult(),y=b.vm.lastResult();
    return x.operation==y.operation && x.quarantine==y.quarantine && x.completed_spans==y.completed_spans && x.complete==y.complete &&
        a.vm.objectCount()==b.vm.objectCount() && a.vm.spanCount()==b.vm.spanCount() && a.vm.poisoned()==b.vm.poisoned() && a.vm.nextHandle()==b.vm.nextHandle() &&
        a.state.generation==b.state.generation && a.state.tables.leaf_pages==b.state.tables.leaf_pages && a.state.tables.table_pages==b.state.tables.table_pages &&
        a.tlb==b.tlb && a.syncs==b.syncs && !std::memcmp(a.vm.class_spans_,b.vm.class_spans_,sizeof a.vm.class_spans_) &&
        !std::memcmp(a.vm.import_spans_,b.vm.import_spans_,sizeof a.vm.import_spans_);
}
static void everything(World *w,std::map<uint64_t,std::unique_ptr<Object>> &live)
{
    std::vector<ArmSmmu4KRange> all;
    for(auto &[iova,o]:live)for(size_t i=0;i<o->memory[0].spanCount();++i) {
        const auto &s=o->memory[0].spans()[i],&t=o->memory[1].spans()[i];CHECK(s.physical==t.physical && s.bytes==t.bytes);
        all.push_back({iova+s.offset,s.physical,s.bytes,o->p,o->wb,o->sh});
    }
    /* The kit's own audit also refuses pages shared across classes, which the driver allows for its own buffers (exclusivePages): the same in both. */
    ArmSmmu4KStatus audit[2];
    for(int k=0;k<2;++k) {ArmSmmu4KLiveResult r;audit[k]=ArmSmmu4KLiveAudit(&w[k].arena,&w[k].state,all.data(),all.size(),&r);CHECK(audit[k]==ArmSmmu4KSuccess || audit[k]==ArmSmmu4KOverlap);}
    CHECK(audit[0]==audit[1]);
    size_t at=0;   /* every page of the address space: the entry is its span's, or zero */
    for(uint64_t va=w[0].arena.iova;va<w[0].arena.iova+w[0].arena.bytes;va+=4096) {
        while(at<all.size() && va>=all[at].iova+all[at].bytes)++at;
        const bool in=at<all.size() && va>=all[at].iova;const uint64_t e=w[1].entry(va);
        CHECK(w[0].entry(va)==e && (e!=0)==in && (!in || (e&UINT64_C(0x0000fffffffff000))==all[at].physical+(va-all[at].iova)));
    }
    CHECK(w[0].vm.spanCount()==all.size());
    for(size_t i=0;i<all.size();++i)CHECK(w[0].vm.ranges_[i].iova==all[i].iova && w[0].vm.ranges_[i].physical==all[i].physical);
    size_t n=0;const unsigned depth=w[1].tree(w[1].vm.root_,0,UINT64_MAX,&n);CHECK(n==live.size() && depth<=64);
}
static void randomSteps(unsigned seed,uint64_t steps)
{
    std::mt19937_64 rng(seed);auto pick=[&](uint64_t n) {return rng()%n;};
    constexpr size_t Pages=16384;constexpr uint64_t Base=0x40000000;
    auto w=std::make_unique<World[]>(2);
    w[0].init(false,Pages,32,Base,0x1000000000);w[1].init(true,Pages,32,Base,0x1800000000);
    std::map<uint64_t,std::unique_ptr<Object>> live;
    uint64_t n[12]{};
    for(gStep=1;gStep<=steps;++gStep) {
        const unsigned op=pick(100);
        const bool many=live.size()>(gStep/20000%2?400:40);
        auto any=[&]() {auto it=live.lower_bound(Base+pick(Pages)*4096);return it==live.end()?live.begin():it;};
        if(op<(many?20u:45u)) {
            auto o=std::make_unique<Object>();
            o->pages=pick(400)==0?1025+pick(1500):pick(200)==0?513+pick(200):pick(4)==0?1+pick(64):1+pick(8);
            const bool import=pick(2),scattered=pick(4)!=0;
            o->physical=0x100000000ull+pick(1u<<20)*4096*4;
            if(!live.empty() && pick(10)==0)o->physical=any()->second->physical+pick(4)*4096;   /* pages another buffer already has */
            o->p=pick(3)?3:1;if(pick(40)==0)o->p|=8;
            o->wb=pick(30)==0;o->sh=pick(30)==0?3:2;
            for(int k=0;k<2;++k) {
                fixture.next_physical=o->physical;fixture.mode=scattered?Scattered:Contiguous;
                static int task;
                const IOReturn r=import?o->memory[k].importTask(&task,0x10000000,o->pages*4096,40,o->pages*4096):o->memory[k].allocate(o->pages*4096,40,false,o->pages*4096);
                CHECK(!r);fixture.mode=Contiguous;
            }
            const uint64_t align=UINT64_C(4096)<<(pick(3)?0:pick(12));uint64_t at[2]={1,1};
            IOReturn f[2];for(int k=0;k<2;++k)f[k]=w[k].vm.findAddress(0,o->pages*4096,align,&at[k]);
            CHECK(f[0]==f[1] && at[0]==at[1]);
            uint64_t iova=at[0];
            if(f[0] || pick(3)==0)iova=Base+pick(Pages+8)*4096;   /* a place of its own choice: free, partly taken, taken or past the end */
            if(pick(200)==0)iova+=1;
            const unsigned upper=pick(300)==0?1+pick(2):0,wb=pick(300)==0?2:o->wb;
            const bool starve=pick(gStep<2000?4:100)==0;   /* no memory for a page table */
            IOReturn r[2];uint64_t h[2]={9,9};
            for(int k=0;k<2;++k) {fixture.allocation_fail=starve;r[k]=w[k].map(&o->memory[k],upper,iova,o->p,wb,o->sh,&h[k]);fixture.allocation_fail=false;}
            CHECK(r[0]==r[1] && h[0]==h[1] && same(w[0],w[1]));
            ++n[r[0]==0?0:r[0]==kIOReturnBusy?1:r[0]==kIOReturnBadArgument?2:3];
            if(!r[0]) {o->iova=iova;o->handle=h[0];live.emplace(iova,std::move(o));}
            else for(int k=0;k<2;++k)CHECK(!o->memory[k].deviceReferences() && !o->memory[k].release());
        } else if(op<70 && !live.empty()) {
            const bool bogus=pick(50)==0;auto it=any();Object &o=*it->second;
            const uint64_t h=bogus?o.handle+100000000:o.handle;
            const uint64_t tlb=w[1].tlb;const uint64_t before=w[1].entry(o.iova);
            IOReturn r[2];for(int k=0;k<2;++k)r[k]=w[k].vm.unmap(h);
            CHECK(r[0]==r[1] && same(w[0],w[1]) && r[0]==(bogus?kIOReturnBadArgument:o.jobs?kIOReturnBusy:kIOReturnSuccess));
            ++n[r[0]?5:4];
            if(r[0]) {CHECK(w[1].entry(o.iova)==before && w[1].tlb==tlb);if(!bogus)for(int k=0;k<2;++k)CHECK(o.memory[k].release()==kIOReturnBusy);}
            else {
                CHECK(w[1].tlb>tlb);   /* the TLB was told before the memory may go */
                for(size_t i=0;i<o.pages;++i)CHECK(!w[1].entry(o.iova+i*4096));
                for(int k=0;k<2;++k)CHECK(!o.memory[k].deviceReferences() && !o.memory[k].release());
                live.erase(it);
            }
        } else if(op<76 && !live.empty()) {
            Object &o=*any()->second;const bool hold=o.jobs?pick(8)==0:pick(3)==0;IOReturn r[2];
            for(int k=0;k<2;++k)r[k]=hold?w[k].vm.holdJob(o.handle):w[k].vm.retireJobAfterCompletion(o.handle);
            CHECK(r[0]==r[1]);if(!r[0])o.jobs+=hold?1:-1;++n[6];
        } else {
            const uint64_t va=Base-8*4096+pick(Pages+16)*4096+(pick(4)==0?4095:pick(4096));
            uint64_t h[2]={},b[2]={},s[2]={};uint32_t own[2]={};bool found[2];
            for(int k=0;k<2;++k) {found[k]=w[k].vm.mappingAt(va,&h[k],&b[k],&s[k],&own[k]);CHECK(w[k].vm.handleAt(va)==h[k]);}
            auto it=live.upper_bound(va);const Object *o=nullptr;
            if(it!=live.begin()) {--it;if(va<it->first+it->second->pages*4096)o=it->second.get();}
            CHECK(found[0]==found[1] && found[0]==(o!=nullptr) && h[0]==h[1] && b[0]==b[1] && s[0]==s[1]);
            if(o)CHECK(h[0]==o->handle && b[0]==o->iova);
            if(va>=Base && va<Base+Pages*4096) {
                const uint64_t e=w[1].entry(va);CHECK(w[0].entry(va)==e && (e!=0)==(o!=nullptr));
                const uint32_t node=w[1].vm.nodeAt(va);const size_t at=w[0].vm.rangeAt(va);
                CHECK((node==0)==(at==w[0].vm.spanCount()));if(node)CHECK(w[1].vm.mappings_[node-1].handle==w[0].vm.handleAt(w[0].vm.ranges_[at].iova));
            }
            for(uint64_t handle:{o?o->handle:uint64_t(77),h[0]+12345678}) {
                uint64_t i[2]={};size_t by[2]={};unsigned p[2]={};
                CHECK(w[0].vm.describe(handle,&i[0],&by[0],&p[0])==w[1].vm.describe(handle,&i[1],&by[1],&p[1]) && i[0]==i[1] && by[0]==by[1] && p[0]==p[1]);
            }
            /* The first gap for a size nobody has yet, up to more than the whole space. */
            const size_t want=(1+(pick(2)?pick(Pages+4):pick(600)))*4096;const uint64_t al=UINT64_C(4096)<<pick(16);uint64_t g[2]={};
            CHECK(w[0].vm.findAddress(0,want,al,&g[0])==w[1].vm.findAddress(0,want,al,&g[1]) && g[0]==g[1]);
            ++n[7];
        }
        if(gStep%4096==0) {everything(w.get(),live);++n[8];}
    }
    everything(w.get(),live);
    for(auto &[iova,o]:live) {for(;o->jobs;--o->jobs)for(int k=0;k<2;++k)CHECK(!w[k].vm.retireJobAfterCompletion(o->handle));
        for(int k=0;k<2;++k)CHECK(!w[k].vm.unmap(o->handle) && !o->memory[k].release());}
    live.clear();
    for(int k=0;k<2;++k) {CHECK(!w[k].vm.root_ && !w[k].vm.objectCount() && !w[k].vm.spanCount());CHECK(!w[k].vm.detach() && !w[k].tables.release());}
    CHECK(fixture.live.empty() && fixture.metadata.empty() && !fixture.imports_live && !native_adreno_vm_tree_state[1]);
    std::printf("seed %u: %llu steps the same: maps %llu, refused: taken %llu, not allowed %llu, no memory %llu; frees %llu, refused %llu; jobs %llu; lookups %llu; whole tables compared %llu times\n",seed,
        (unsigned long long)steps,(unsigned long long)n[0],(unsigned long long)n[1],(unsigned long long)n[2],(unsigned long long)n[3],(unsigned long long)n[4],(unsigned long long)n[5],
        (unsigned long long)n[6],(unsigned long long)n[7],(unsigned long long)n[8]);
}
/* Every register access of a free fails once: memory whose translation may still live is never let go, by either code. */
static void faults()
{
    unsigned held=0;
    for(unsigned pages:{2u,600u})for(unsigned fail=1;;++fail) {
        auto w=std::make_unique<World[]>(2);Object o,other;IOReturn r[2];uint64_t h[2],g[2];bool reached=false;
        for(int k=0;k<2;++k) {
            w[k].init(k==1,4096,32,0x40000000,k?0x1800000000:0x1000000000);
            fixture.mode=Scattered;fixture.next_physical=0x100000000;CHECK(!o.memory[k].allocate(pages*4096,40,false,pages*4096));
            CHECK(!other.memory[k].allocate(4096,40,false,4096));fixture.mode=Contiguous;
            CHECK(!w[k].map(&o.memory[k],0,0x40000000,3,0,2,&h[k]) && !w[k].map(&other.memory[k],0,0x40800000,3,0,2,&g[k]));
            w[k].fail_call=w[k].calls+fail;r[k]=w[k].vm.unmap(h[k]);reached|=w[k].calls>=w[k].fail_call;
        }
        CHECK(r[0]==r[1] && same(w[0],w[1]) && w[0].calls==w[1].calls);
        for(int k=0;k<2;++k) {
            if(r[k]) {++held;CHECK(w[k].vm.poisoned() && o.memory[k].deviceReferences() && o.memory[k].release()==kIOReturnBusy && o.memory[k].quarantined() && other.memory[k].quarantined());}
            else CHECK(!o.memory[k].deviceReferences() && !o.memory[k].release());
        }
        if(!reached)break;
        CHECK(r[0]);
    }
    /* A mapping the tree lost: refused before a page-table entry changes, counted for -884, nothing let go. */
    {
        auto w=std::make_unique<World>();Object o;uint64_t h=0;
        w->init(true,4096,32,0x40000000,0x1800000000);fixture.next_physical=0x100000000;CHECK(!o.memory[0].allocate(8192,40,false,8192));
        CHECK(!w->map(&o.memory[0],0,0x40000000,3,0,2,&h));const uint64_t e=w->entry(0x40000000);
        w->vm.root_=0;CHECK(w->vm.unmap(h)==kIOReturnIOError && w->vm.poisoned() && native_adreno_vm_tree_state[1]==1);
        CHECK(e && w->entry(0x40000000)==e && o.memory[0].release()==kIOReturnBusy);(void)w.release();
    }
    /* A cache failure inside a map: both give up the same way and keep the memory. */
    {
        auto w=std::make_unique<World[]>(2);Object o;uint64_t h[2];
        for(int k=0;k<2;++k) {w[k].init(k==1,4096,32,0x40000000,k?0x1800000000:0x1000000000);fixture.next_physical=0x100000000;CHECK(!o.memory[k].allocate(8192,40,false,8192));
            fixture.cache_fail_call=fixture.cache_calls+1;CHECK(w[k].map(&o.memory[k],0,0x40000000,3,0,2,&h[k])==kIOReturnIOError);fixture.cache_fail_call=0;CHECK(o.memory[k].deviceReferences());}
        CHECK(same(w[0],w[1]));
    }
    std::printf("every failing register access of a free: memory kept in %u of %u cases, old and new the same; a lost mapping is refused before the tables change\n",held,held);
}
/* total pages mapped as about 5,000 buffers, then the 272 buffers of late frame 2 (583 MiB) are freed. */
static void worst(size_t total)
{
    double free_ms[2],long_us[2],map_ms[2];size_t table[2];size_t buffers=0;
    for(int tree=0;tree<2;++tree) {
        auto w=std::make_unique<World>();w->init(tree,size_t(1)<<26,48,UINT64_C(1)<<32,0x1000000000);
        struct One {NativeAdrenoMemory memory;uint64_t handle=0,iova=0;bool freed=false;};
        std::vector<std::unique_ptr<One>> all;std::mt19937_64 rng(5);std::vector<size_t> sizes;size_t sum=0;
        for(int i=0;i<272;++i) {sizes.push_back(549);sum+=549;}
        while(sum<total) {size_t s=rng()%4?1+rng()%64:64+rng()%1400;if(s>total-sum)s=total-sum;sizes.push_back(s);sum+=s;}
        std::vector<size_t> order(sizes.size());for(size_t i=0;i<order.size();++i)order[i]=i;
        std::shuffle(order.begin(),order.end(),rng);
        std::vector<One *> release(272);uint64_t iova=UINT64_C(1)<<32,physical=0x100000000;static int task;
        std::vector<uint64_t> place(sizes.size());for(size_t i:order) {place[i]=iova;iova+=sizes[i]*4096;}
        const uint64_t m0=nowUs();
        for(size_t i=0;i<sizes.size();++i) {
            all.push_back(std::make_unique<One>());One &o=*all.back();fixture.next_physical=physical;physical+=2*sizes[i]*4096;
            CHECK(!o.memory.importTask(&task,0x10000000,sizes[i]*4096,40,sizes[i]*4096));
            CHECK(!w->map(&o.memory,0,place[i],3,0,2,&o.handle));if(i<272)release[i]=&o;
        }
        map_ms[tree]=(nowUs()-m0)/1000.0;CHECK(w->vm.spanCount()==total);buffers=sizes.size();table[tree]=w->vm.capacity_*(sizeof(ArmSmmu4KRange)+4);
        std::shuffle(release.begin(),release.end(),rng);
        using clk=std::chrono::steady_clock;double sum_us=0;long_us[tree]=0;
        for(One *o:release) {const auto a=clk::now();CHECK(!w->vm.unmap(o->handle));const double us=std::chrono::duration<double,std::micro>(clk::now()-a).count();sum_us+=us;if(us>long_us[tree])long_us[tree]=us;o->freed=true;}
        free_ms[tree]=sum_us/1000;
        for(auto &o:all) {if(!o->freed)CHECK(!w->vm.unmap(o->handle));CHECK(!o->memory.release());}
        CHECK(!w->vm.detach() && !w->tables.release());
    }
    std::printf("%zu pages in %zu buffers, 272 buffers of 2.1 MiB freed: old %.1f ms (longest %.0f us), new %.1f ms (longest %.0f us), %.0f times; mapping them all: old %.0f ms, new %.0f ms; list memory: old %.1f MiB, new %.2f MiB\n",
        total,buffers,free_ms[0],long_us[0],free_ms[1],long_us[1],free_ms[0]/free_ms[1],map_ms[0],map_ms[1],table[0]/1048576.0,table[1]/1048576.0);
    CHECK(free_ms[1]<free_ms[0]);
}
int main(int argc,char **argv)
{
    CHECK(argc>1);const std::string what=argv[1];
    if(what=="random" && argc==4)randomSteps((unsigned)std::atoi(argv[2]),std::strtoull(argv[3],nullptr,10));
    else if(what=="faults")faults();
    else if(what=="worst" && argc==3)worst(std::strtoull(argv[2],nullptr,10));
    else return 2;
}
