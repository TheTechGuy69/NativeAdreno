/* Call 0x4d41 (NativeAdrenoMapHere.h): one view per BO, no view outlives the last lease, a lease held while the view is made. The other thread's steps run
 * at the two points where the real call holds no lock. */
#include "../NativeAdrenoMapHere.h"
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <map>
#define NEED(x) do {if(!(x)) {printf("FAIL line %d: %s\n",__LINE__,#x);exit(1);}} while(0)
struct Map {uint64_t address,bytes;int refs;};
struct Host {
    std::map<uint32_t,unsigned> leases;std::map<uint32_t,Map *> views;
    bool locked=false,has_slot=true,fail=false,zero=false;int live=0,made=0,lock_calls=0;uint64_t next=0x100000000ull;std::function<void()> meanwhile;
    void lock() {NEED(!locked);locked=true;++lock_calls;}
    void unlock() {NEED(locked);locked=false;}
    bool hold(uint32_t t) {NEED(locked);if(!leases[t])return false;++leases[t];return true;}
    unsigned let(uint32_t t) {NEED(locked && leases[t]);return --leases[t];}
    Map **slot(uint32_t t) {NEED(locked);return has_slot?&views[t]:nullptr;}
    Map *make(uint32_t t) {
        NEED(!locked);NEED(leases[t]>=1);   /* never without a lease: the pages could be freed */
        if(meanwhile) {auto f=meanwhile;meanwhile=nullptr;f();}
        NEED(leases[t]>=1);
        if(fail)return nullptr;
        ++live;++made;next+=0x4000;return new Map{zero?0:next,0x3000,1};
    }
    uint64_t address(Map *m) {return m->address;}
    uint64_t bytes(Map *m) {return m->bytes;}
    void drop(Map *m) {NEED(!locked);if(!--m->refs) {--live;delete m;}}
    void dropViews(uint32_t t) {lock();Map *m=views[t];views[t]=nullptr;unlock();if(m)drop(m);}
    void unmapCall(uint32_t t) {lock();const unsigned n=leases[t];unlock();if(n<=1)dropViews(t);lock();--leases[t];unlock();}   /* as run() does it */
    bool freeBo(uint32_t t) {return !leases[t];}   /* a leased BO is never freed */
    uint32_t call(uint32_t t,NativeAdrenoAbiMapHereReply &r,uint32_t reserved=0) {return nativeAdrenoMapHere<Map>(*this,{t,reserved},r);}
};
int main()
{
    NativeAdrenoAbiMapHereReply r,s;
    {Host h;h.leases[3]=1;NEED(!h.call(3,r) && r.address && r.bytes==0x3000 && h.live==1 && h.leases[3]==1);
     h.leases[3]=2;NEED(!h.call(3,s) && s.address==r.address && s.bytes==r.bytes && h.live==1 && h.made==1 && h.leases[3]==2);
     h.unmapCall(3);NEED(h.live==1 && !h.freeBo(3));h.unmapCall(3);NEED(!h.live && h.freeBo(3));}
    {Host h;r={1,1};NEED(h.call(0,r)==NAMH_ARGUMENT && !r.address && !h.lock_calls);h.leases[3]=1;NEED(h.call(3,r,1)==NAMH_ARGUMENT && !h.made);
     NEED(h.call(4,r)==NAMH_NO_LEASE && !r.address && !h.made && !h.leases[4] && !h.locked);}
    for(int k=0;k<3;++k) {Host h;h.leases[3]=1;if(k==0)h.fail=true;else if(k==1)h.zero=true;else h.has_slot=false;
     NEED(h.call(3,r)==NAMH_NO_VIEW && !r.address && !r.bytes && !h.live && h.leases[3]==1 && !h.locked);}
    {Host h;h.leases[3]=2;h.meanwhile=[&] {NEED(!h.call(3,s));};   /* two threads map the same BO */
     NEED(!h.call(3,r) && r.address==s.address && h.live==1 && h.made==2 && h.leases[3]==2);h.unmapCall(3);h.unmapCall(3);NEED(!h.live);}
    {Host h;h.leases[3]=1;h.meanwhile=[&] {h.unmapCall(3);NEED(!h.freeBo(3));};   /* the last lease goes while the view is made */
     NEED(h.call(3,r)==NAMH_GONE && !r.address && !h.live && h.freeBo(3));}
    {Host h;h.leases[3]=1;NEED(!h.call(3,r));h.leases[5]=1;NEED(!h.call(5,s) && s.address!=r.address && h.live==2);h.dropViews(3);h.dropViews(5);NEED(!h.live);}   /* the close */
    puts("PASS map here");
}
