// SPDX-License-Identifier: MIT
#include "../NativeAdrenoPluginChoice.h"
#include <cstdio>
#include <cstdlib>
static void need(bool ok,const char *what) {if(!ok) {std::printf("FAIL %s\n",what);std::exit(1);}}
using C=NativeAdrenoPluginChoice;
static C fresh() {C c{};c.on=true;npc_tick(&c,0,0,0,0,0);return c;}
int main()
{
    int pid[NPC_LISTED];const char *who[NPC_LISTED];
    {   // off: nobody is told NativeMetal, everybody may open, nothing trips
        C c{};
        need(!npc_ask(&c,"backboardd",50,1),"off: ask");
        need(npc_open(&c,"maild",9,2,0) && npc_open(&c,"backboardd",50,2,0),"off: open");
        need(!npc_tick(&c,900000,0,5,9,0) && !npc_victims(&c,999999,pid,who) && !c.refused,"off: nothing trips");
    }
    {   // the list, exact names only
        C c=fresh();
        need(npc_ask(&c,"backboardd",50,10) && npc_ask(&c,"SpringBoard",60,10),"listed");
        need(!npc_ask(&c,"maild",70,10) && !npc_ask(&c,"backboard",71,10) && !npc_ask(&c,"backboardd2",72,10) && !npc_ask(&c,nullptr,73,10) && !npc_ask(&c,"SpringBoard",0,10),"not listed");
        need(!npc_open(&c,"maild",70,11,0) && c.refused==1,"others: no GPU");
        need(npc_open(&c,"backboardd",50,11,0) && npc_open(&c,"SpringBoard",60,11,0),"listed: GPU");
        need(c.p[0].starts==1 && c.p[1].starts==1,"one start each");
    }
    {   // the first frame in time
        C c=fresh();
        npc_ask(&c,"backboardd",50,1000);npc_open(&c,"backboardd",50,5000,7);
        npc_open(&c,"backboardd",50,20000,8);   // a second connection does not start the clock again
        need(!npc_tick(&c,94999,7,0,0,0),"89.999 s");
        C d=c;need(npc_tick(&d,95000,7,0,0,0)==NPC_NO_FRAME,"90 s without a frame");
        need(!npc_tick(&c,95000,8,0,0,0) && !npc_tick(&c,500000,8,0,0,0),"one frame is enough, a still screen later is fine");
    }
    {   // told the name, never came
        C c=fresh();
        npc_ask(&c,"backboardd",50,1000);
        need(!npc_tick(&c,60999,0,0,0,0) && npc_tick(&c,61000,0,0,0,0)==NPC_NO_OPEN,"no connection in 60 s");
        C s=fresh();npc_ask(&s,"SpringBoard",60,1000);
        need(!npc_tick(&s,900000,0,0,0,0),"SpringBoard may stay without a connection");
        C n=fresh();need(!npc_tick(&n,900000,0,0,0,0),"nobody asked yet");
    }
    for(const char *name:kNpcNames) {   // exits
        C c=fresh();
        need(npc_ask(&c,name,1,1000) && npc_ask(&c,name,1,1001) && npc_ask(&c,name,2,500000),"one exit");
        C d=c;need(npc_ask(&d,name,3,620001) && !d.trip,"the next exit after more than 120 s");
        need(!npc_ask(&c,name,3,620000) && c.trip==NPC_EXITS,"two exits within 120 s: this start is Turnip already");
        need(!npc_ask(&c,"backboardd",90,620001) && !npc_ask(&c,"SpringBoard",91,620001),"Turnip for the rest of the boot");
        C e=fresh();need(npc_ask(&e,name,1,1) && npc_ask(&e,name,2,2) && !e.trip,"the second start keeps NativeMetal");
    }
    {   // faults and hangs, counted from the start of the watch
        C c{};c.on=true;npc_tick(&c,0,0,4,10,0);
        npc_ask(&c,"backboardd",50,1);npc_open(&c,"backboardd",50,2,0);
        need(!npc_tick(&c,1000,1,4,11,700) && !npc_tick(&c,1000,1,4,12,800),"old faults and two hangs");
        C d=c;need(npc_tick(&d,1000,1,4,13,900)==NPC_GPU,"three hangs");
        C one=c;for(unsigned i=13;i<40;++i)need(!npc_tick(&one,1000,1,4,i,800),"the same stuck job, reported again and again");
        need(!npc_tick(&c,1000,1,4,12,900),"a new fence without a report");
        need(npc_tick(&c,1000,1,5,12,800)==NPC_GPU,"one fault");
        need(npc_ask(&c,"backboardd",50,1001),"a running process keeps its name and class together");
        need(npc_open(&c,"maild",70,1001,1) && !c.refused,"after the way back everybody may open");
        need(npc_tick(&c,400000,1,5,12,800)==NPC_GPU && c.trip_ms==1000,"first reason stays");
    }
    {   // who is ended, once, after the grace time
        C c=fresh();
        npc_ask(&c,"backboardd",50,1);npc_ask(&c,"SpringBoard",60,1);
        need(!npc_victims(&c,900000,pid,who),"none without a trip");
        npc_tick(&c,10000,0,1,0,0);
        need(!npc_victims(&c,11999,pid,who),"the fault's record first");
        need(npc_victims(&c,12000,pid,who)==2 && pid[0]==50 && pid[1]==60 && who[0]==kNpcNames[0] && who[1]==kNpcNames[1],"both");
        need(!npc_victims(&c,13000,pid,who),"once");
        C e=fresh();npc_ask(&e,"SpringBoard",60,1);
        npc_ask(&e,"backboardd",1,10);npc_ask(&e,"backboardd",2,20);npc_ask(&e,"backboardd",3,30);
        need(npc_victims(&e,5000,pid,who)==1 && pid[0]==60,"a process that got Turnip already is left alone");
    }
    {   // the board read its clock before the process wrote its time
        C c=fresh();npc_ask(&c,"backboardd",50,1000);need(!npc_tick(&c,999,0,0,0,0),"asked meanwhile");
        npc_open(&c,"backboardd",50,2000,0);need(!npc_tick(&c,1999,0,0,0,0),"opened meanwhile");
    }
    {   // the real starts of five boots with Turnip, ms: backboardd's start, its GPU connection, the first GPU frame; its second start (0 none)
        struct {const char *log;uint64_t start,open,frame,again;} boots[]={{"gr2e",78766,85157,126544,404762},{"gr2e-on",275587,283114,324654,0},
            {"gr2f",133222,139604,182463,215700},{"gr2f-log",106008,113646,155483,0},{"noreset",82621,89974,134727,0}};
        for(const auto &b:boots) {
            C c=fresh();npc_ask(&c,"backboardd",52,b.start);
            uint64_t frames=0;uint32_t hangs=0;
            for(uint64_t now=b.start;now<b.start+600000;now+=1000) {
                if(now>=b.open)npc_open(&c,"backboardd",52,b.open,0);
                if(now>=b.frame)++frames;
                if(b.again && now>=b.again) {npc_ask(&c,"backboardd",265,b.again);npc_ask(&c,"SpringBoard",268,b.again+300);if(now>=b.again+7000)npc_open(&c,"backboardd",265,b.again+7000,frames);}
                if(now>=b.frame+60000 && hangs<6)++hangs;   /* gr2e: one stuck job, reported six times */
                if(npc_tick(&c,now,frames,0,hangs,6726)) {std::printf("%s: code %d after %llu ms\n",b.log,c.trip,(unsigned long long)(now-b.start));need(false,"a real start is ended");}
            }
            C n=fresh();npc_ask(&n,"backboardd",52,b.start);npc_open(&n,"backboardd",52,b.open,0);
            need(!npc_tick(&n,b.open+89999,0,0,0,0) && npc_tick(&n,b.open+90000,0,0,0,0)==NPC_NO_FRAME,"the same start without a picture ends after 90 s");
        }
    }
    std::puts("PASS test_plugin_choice");
}
