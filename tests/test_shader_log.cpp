// SPDX-License-Identifier: MIT
#include "../NativeAdrenoShaderLog.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>
static void need(bool ok,const char *what) {if(!ok) {std::printf("FAIL %s\n",what);std::exit(1);}}
using L=NativeAdrenoShaderLog;
static uint32_t miss(L &l,uint32_t n,const char *who="backboardd",uint32_t hits=0)
{const NativeAdrenoAbiShaderNote q={NSL_MISS,n,n*3+1,n^0x5a5a,n%7?0u:9u,hits};return nsl_note(&l,who,&q,sizeof q);}
static bool whole(const NativeAdrenoShaderRow &r) {return r.us==r.hash*3+1 && r.bytes==(r.hash^0x5a5a) && r.status==(r.hash%7?0u:9u);}
int main(int argc,char **argv)
{
    NativeAdrenoShaderRow r[NSL_ROWS];NativeAdrenoShaderTotals t;
    if(argc<2 || strcmp(argv[1],"threads")) {
        {auto l=std::make_unique<L>();need(miss(*l,1)==NSL_OFF && !l->head && !l->misses,"off: refused, nothing kept");}
        auto l=std::make_unique<L>();nsl_setup(l.get());
        NativeAdrenoAbiShaderNote q={NSL_HITS,0,0,0,0,32};
        need(nsl_note(l.get(),"x",&q,23)==NSL_ARGUMENT && nsl_note(l.get(),"x",&q,25)==NSL_ARGUMENT && nsl_note(l.get(),"x",nullptr,24)==NSL_ARGUMENT,"size");
        for(uint32_t k:{0u,7u,0x80000001u,0xffffffffu}) {q.kind=k;need(nsl_note(l.get(),"x",&q,24)==NSL_ARGUMENT && !l->hits && !l->head,"kind");}
        q.kind=NSL_HITS;need(nsl_note(l.get(),"x",&q,24)==NSL_OK && !l->head && l->hits==32,"hits are only counted");
        need(miss(*l,5,"backboardd",8)==NSL_OK && miss(*l,7,"a process with a long name")==NSL_OK && miss(*l,8,nullptr)==NSL_OK,"kept");
        need(!nsl_read(l.get(),r,NSL_ROWS,&t),"only what was there at the last look");
        need(nsl_read(l.get(),r,NSL_ROWS,&t)==3 && r[0].hash==5 && whole(r[0]) && whole(r[1]) && !strcmp(r[0].name,"backboardd") && !strcmp(r[1].name,"a process with ") && !r[2].name[0],"rows");
        need(t.misses==3 && t.us==16+22+25 && t.hits==40 && !t.lost,"totals");
        need(!nsl_read(l.get(),r,NSL_ROWS,&t),"each row once");
        for(uint32_t i=0;i<NSL_ROWS+10;++i)miss(*l,100+i);   // ten too many: the oldest go
        nsl_read(l.get(),r,0,&t);
        need(nsl_read(l.get(),r,4,&t)==4 && r[0].hash==110 && t.lost==10,"the oldest are overwritten and counted");
        need(nsl_read(l.get(),r,NSL_ROWS,&t)==NSL_ROWS-4 && r[0].hash==114 && r[NSL_ROWS-5].hash==100+NSL_ROWS+9 && t.lost==10,"a few at a time, in order");
        {   // refused: a row of its own kind, not counted as compiled; a compiled one cannot look refused
            auto s=std::make_unique<L>();nsl_setup(s.get());
            for(const NativeAdrenoAbiShaderNote &n:{NativeAdrenoAbiShaderNote{NSL_PIPELINE,550,1,0,0,3},{NSL_TEXTURE,551,8,0,7,0},{NSL_MISS,9,28,9^0x5a5a,0x80000003u,0}})need(nsl_note(s.get(),"backboardd",&n,sizeof n)==NSL_OK,"refused: taken");
            nsl_read(s.get(),r,0,&t);
            need(nsl_read(s.get(),r,NSL_ROWS,&t)==3 && r[0].hash==550 && r[0].us==1 && r[0].status==(NSL_REFUSED|NSL_PIPELINE) && r[1].hash==551 && r[1].us==8 && r[1].status==(NSL_REFUSED|NSL_TEXTURE) && r[2].status==3,"refused: rows");
            need(t.refused==2 && t.misses==1 && t.us==28 && t.hits==3,"refused: totals");
        }
        {   // g9a-nm-fix-2: the switches for videos, and rows about them
            auto s=std::make_unique<L>();const auto say=[&](uint32_t kind,uint32_t hash,uint32_t status=0) {const NativeAdrenoAbiShaderNote n={kind,hash,2,3,status,9};return nsl_note(s.get(),"backboardd",&n,sizeof n);};
            need(say(NSL_ASK,0)==NSL_OFF && say(NSL_TOLD,1)==NSL_OFF,"video: all off");
            nsl_setup(s.get());for(uint32_t i=0;i<40;++i)need(say(NSL_ASK,i)==NSL_OFF,"video: off with the shader rows on");
            need(say(NSL_TOLD,1)==NSL_OFF && !s->head && !s->hits,"video: no row");
            s=std::make_unique<L>();nsl_pictures(s.get(),5);
            for(uint32_t i=0;i<40;++i)need(say(NSL_ASK,i)==(i==0 || i==2?NSL_OK:NSL_OFF),"video: each switch for itself");
            need(say(NSL_ASK,0xffffffffu)==NSL_OFF && !s->head,"video: a question is no row");
            need(say(NSL_MISS,1)==NSL_OFF && say(NSL_HITS,1)==NSL_OFF && say(NSL_TEXTURE,1)==NSL_OFF && say(7,1)==NSL_OFF && !s->head && !s->misses && !s->hits && !s->refused,"video: shader rows stay off");
            need(say(NSL_TOLD,77,0xff123456u)==NSL_OK,"video: told");nsl_setup(s.get());need(say(NSL_MISS,1,0xfffffff7u)==NSL_OK && say(7,1)==NSL_ARGUMENT,"video: beside a shader");
            nsl_read(s.get(),r,0,&t);need(nsl_read(s.get(),r,NSL_ROWS,&t)==2 && r[0].hash==77 && r[0].us==2 && r[0].bytes==3 && r[0].status==0x57123456u && nsl_picture(r[0]) && !nsl_picture(r[1]) && !strcmp(r[0].name,"backboardd"),"video: row");
            need(t.misses==1 && t.hits==9 && !t.refused,"video: in no total");
        }
        {   // g9a-nm-fix-6: the time of an RGB copy
            auto s=std::make_unique<L>();auto h=std::make_unique<NativeAdrenoHandOvers>();uint32_t a=9,b=9;nsl_pictures(s.get(),33);
            need(!nsl_since_hand_over(h.get(),0,5,&a,&b) && !nsl_since_hand_over(h.get(),7,5,&a,&b),"copy time: no hand-over yet");
            nsl_handed_over(h.get(),7,1000,1300);nsl_handed_over(h.get(),8,1,2);
            need(nsl_since_hand_over(h.get(),7,9300,&a,&b) && a==300 && b==8000,"copy time: this thread's own");need(!nsl_since_hand_over(h.get(),7,1299,&a,&b),"copy time: never negative");
            nsl_handed_over(h.get(),7,2000,2010);need(nsl_since_hand_over(h.get(),7,2110,&a,&b) && a==10 && b==100,"copy time: the last one");
            need(nsl_since_hand_over(h.get(),7,uint64_t(1)<<40,&a,&b) && b==0xffffffffu,"copy time: longest");
            nsl_handed_over(h.get(),7+NSL_HANDS,3000,3001);need(!nsl_since_hand_over(h.get(),7,4000,&a,&b),"copy time: another thread in the place");
            h->at[8].stamp|=1;need(!nsl_since_hand_over(h.get(),8,4000,&a,&b),"copy time: a place being written");nsl_handed_over(h.get(),8,5,6);need(h->at[8].begin_us==1,"copy time: left alone");
            nsl_handed_over(h.get(),7,1000,1300);
            const auto tell=[&](uint32_t kind,uint32_t hash,uint32_t status,uint64_t size,uint64_t thread) {const NativeAdrenoAbiShaderNote n={kind,hash,2,3,status,0};nsl_copy_time(s.get(),h.get(),"backboardd",&n,size,thread,9300);};
            tell(NSL_TOLD,1,0x531,24,7);tell(NSL_TOLD,0x10000,0x530,24,7);tell(NSL_MISS,0x10000,0x531,24,7);tell(NSL_TOLD,0x10000,0x531,20,7);nsl_copy_time(s.get(),h.get(),"x",nullptr,24,7,9300);need(!s->head,"copy time: only after a copy that was made");
            tell(NSL_TOLD,0x10000,0x531,24,7);tell(NSL_TOLD,0x10000,0x631,24,9);
            nsl_read(s.get(),r,0,&t);need(nsl_read(s.get(),r,NSL_ROWS,&t)==2 && r[0].hash==300 && r[0].us==8000 && r[0].bytes==1 && r[0].status==0x57000532u && r[1].bytes==0 && r[1].status==0x57000632u,"copy time: the row");
        }
        {   // a writer that got stuck in its place: nobody waits, the next one there gives up, both count as lost
            auto s=std::make_unique<L>();nsl_setup(s.get());
            s->row[0].stamp=1;s->head=1;
            for(uint32_t i=1;i<=NSL_ROWS;++i)need(miss(*s,i)==NSL_OK,"stuck: answers");
            need(s->row[0].stamp==1 && !s->row[0].word[2],"stuck: its place is left alone");
            nsl_read(s.get(),r,0,&t);need(nsl_read(s.get(),r,NSL_ROWS,&t)==NSL_ROWS-1 && t.lost==2,"stuck: both lost");
        }
        {   // a writer from a lap ago must not overwrite a newer row
            auto s=std::make_unique<L>();nsl_setup(s.get());s->row[0].stamp=2*NSL_ROWS+2;miss(*s,1);need(s->row[0].stamp==2*NSL_ROWS+2,"a newer row stays");
        }
        {   // a row that is overwritten while it is read (the test cannot stop there): the stamp says so
            auto s=std::make_unique<L>();nsl_setup(s.get());miss(*s,1);nsl_read(s.get(),r,0,&t);s->row[0].stamp=2*NSL_ROWS+1;
            need(!nsl_read(s.get(),r,1,&t) && t.lost==1,"a row in work is not shown");
        }
        std::puts("ok");return 0;
    }
    constexpr unsigned kThreads=6,kEach=60000;   // about 100 times round
    auto l=std::make_unique<L>();nsl_setup(l.get());
    std::atomic<unsigned> left{kThreads};std::vector<std::thread> w;std::vector<unsigned char> seen(kThreads*kEach);
    uint64_t got=0;
    for(unsigned k=0;k<kThreads;++k)w.emplace_back([&,k] {for(unsigned i=0;i<kEach;++i) {miss(*l,k*kEach+i,"SpringBoard",1);if(i%512==0)std::this_thread::yield();}left.fetch_sub(1);});
    const auto take=[&](unsigned n) {for(unsigned i=0;i<n;++i) {need(whole(r[i]) && !strcmp(r[i].name,"SpringBoard"),"threads: a mixed row");need(r[i].hash<seen.size() && !seen[r[i].hash]++,"threads: twice");}got+=n;};
    while(left.load())take(nsl_read(l.get(),r,NSL_ROWS,&t));
    for(auto &x:w)x.join();
    for(int i=0;i<3;++i)take(nsl_read(l.get(),r,NSL_ROWS,&t));
    need(t.misses==kThreads*kEach && t.hits==kThreads*kEach && got+t.lost==t.misses && got>=NSL_ROWS/2,"threads: read + lost = all");
    std::printf("ok read %llu lost %llu\n",(unsigned long long)got,(unsigned long long)t.lost);
}
