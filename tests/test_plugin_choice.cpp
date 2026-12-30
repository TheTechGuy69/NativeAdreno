// SPDX-License-Identifier: MIT
#include "../NativeAdrenoPluginChoice.h"
#include <cstdio>
#include <cstdlib>
static void need(bool ok,const char *what) {if(!ok) {std::printf("FAIL %s\n",what);std::exit(1);}}
using C=NativeAdrenoPluginChoice;
static C fresh() {C c{};c.on=true;npc_tick(&c,0,0,0,0);return c;}
int main()
{
    int pid[NPC_LISTED];const char *who[NPC_LISTED];
    {   // off: nobody is told NativeMetal, everybody may open, nothing trips
        C c{};
        need(!npc_ask(&c,"backboardd",50,1),"off: ask");
        need(npc_open(&c,"maild",9,2,0) && npc_open(&c,"backboardd",50,2,0),"off: open");
        need(!npc_tick(&c,900000,0,5,9) && !npc_victims(&c,999999,pid,who) && !c.refused,"off: nothing trips");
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
        need(!npc_tick(&c,34999,7,0,0),"29.999 s");
        C d=c;need(npc_tick(&d,35000,7,0,0)==NPC_NO_FRAME,"30 s without a frame");
        need(!npc_tick(&c,35000,8,0,0) && !npc_tick(&c,500000,8,0,0),"one frame is enough, a still screen later is fine");
    }
    {   // told the name, never came
        C c=fresh();
        npc_ask(&c,"backboardd",50,1000);
        need(!npc_tick(&c,60999,0,0,0) && npc_tick(&c,61000,0,0,0)==NPC_NO_OPEN,"no connection in 60 s");
        C s=fresh();npc_ask(&s,"SpringBoard",60,1000);
        need(!npc_tick(&s,900000,0,0,0),"SpringBoard may stay without a connection");
        C n=fresh();need(!npc_tick(&n,900000,0,0,0),"nobody asked yet");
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
        C c{};c.on=true;npc_tick(&c,0,0,4,10);
        npc_ask(&c,"backboardd",50,1);npc_open(&c,"backboardd",50,2,0);
        need(!npc_tick(&c,1000,1,4,12),"old faults and two hangs");
        C d=c;need(npc_tick(&d,1000,1,4,13)==NPC_GPU,"three hangs");
        need(npc_tick(&c,1000,1,5,10)==NPC_GPU,"one fault");
        need(npc_ask(&c,"backboardd",50,1001),"a running process keeps its name and class together");
        need(npc_open(&c,"maild",70,1001,1) && !c.refused,"after the way back everybody may open");
        need(npc_tick(&c,400000,1,5,10)==NPC_GPU && c.trip_ms==1000,"first reason stays");
    }
    {   // who is ended, once, after the grace time
        C c=fresh();
        npc_ask(&c,"backboardd",50,1);npc_ask(&c,"SpringBoard",60,1);
        need(!npc_victims(&c,900000,pid,who),"none without a trip");
        npc_tick(&c,10000,0,1,0);
        need(!npc_victims(&c,11999,pid,who),"the fault's record first");
        need(npc_victims(&c,12000,pid,who)==2 && pid[0]==50 && pid[1]==60 && who[0]==kNpcNames[0] && who[1]==kNpcNames[1],"both");
        need(!npc_victims(&c,13000,pid,who),"once");
        C e=fresh();npc_ask(&e,"SpringBoard",60,1);
        npc_ask(&e,"backboardd",1,10);npc_ask(&e,"backboardd",2,20);npc_ask(&e,"backboardd",3,30);
        need(npc_victims(&e,5000,pid,who)==1 && pid[0]==60,"a process that got Turnip already is left alone");
    }
    std::puts("PASS test_plugin_choice");
}
