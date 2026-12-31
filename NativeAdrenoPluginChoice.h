/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PLUGIN_CHOICE_H
#define NATIVE_ADRENO_PLUGIN_CHOICE_H
/* g9a (UniXNU amethyst PLAN-gpu-G9.md 12.6): which Metal plugin a process is told, and the way back to Turnip inside the same boot.
 *  - off: nothing here answers, the accelerator's own properties count, every process may open the GPU.
 *  - on: the processes in kNames are told NativeMetal, each process start once (its name and class answers always belong together); every
 *    other process keeps Turnip's name but gets no GPU.
 *  - back to Turnip for the rest of the boot (trip): no finished frame NPC_FRAME_MS after backboardd's first GPU connection; no connection
 *    NPC_OPEN_MS after it was told the name; a listed process that was started a third time within NPC_EXIT_MS of its second start; a GPU
 *    memory fault; NPC_HANGS different stuck jobs. From then on every process start is told Turnip and every process may open the GPU.
 *  - the processes that still run NativeMetal are then ended by the board (victims), so that they start again with Turnip.
 * NPC_FRAME_MS: five cold starts with Turnip had their first frame 41.4 to 44.8 s after that connection (the 30 s of g9a ended a healthy
 * NativeMetal). A frame counts when the GPU copy finished without an error, also when it came after the display's deadline.
 * Hangs: the hangcheck reports the SAME stuck job again every few seconds until it is recovered (one hang was counted 6 times), so a report
 * counts only when another fence is stuck than at the report before.
 * now may be a little older than a stored time (each caller reads the clock before it waits for the lock): never subtract them.
 * Pure, no locking (the caller holds the lock), no allocation. Host test: tests/test_plugin_choice.cpp. */
#include <stdint.h>
#include <string.h>
enum : uint32_t {NPC_FRAME_MS=90000,NPC_OPEN_MS=60000,NPC_EXIT_MS=120000,NPC_HANGS=3,NPC_LISTED=2,NPC_GRACE_MS=2000};
/* The error codes of ERROR-CODES.md. */
enum : int {NPC_OK=0,NPC_NO_FRAME=-886,NPC_EXITS=-887,NPC_GPU=-888,NPC_NO_OPEN=-889};
static const char *const kNpcNames[NPC_LISTED]={"backboardd","SpringBoard"};   /* [0] draws the screen */
struct NativeAdrenoPluginProcess {
    int pid;                 /* the newest start seen, 0 none */
    bool native,opened;      /* it was told NativeMetal; it has a GPU connection */
    uint32_t starts;         /* different process ids that asked while the choice was on */
    uint64_t asked_ms,opened_ms,frames;   /* frames: finished frames when it opened */
};
struct NativeAdrenoPluginChoice {
    bool on,based;
    int trip;                /* 0 or the reason, never changed again */
    uint64_t trip_ms,refused,faults,hangs;   /* faults: the count when the watch began; hangs: the reports seen so far */
    uint32_t stuck,stuck_fence;   /* different stuck jobs since the watch began; the last one's fence */
    NativeAdrenoPluginProcess p[NPC_LISTED];
};
static inline int npc_find(const char *name)
{
    for(unsigned i=0;name && i<NPC_LISTED;++i)if(!strcmp(name,kNpcNames[i]))return int(i);
    return -1;
}
static inline void npc_trip(NativeAdrenoPluginChoice *c,int why,uint64_t now)
{if(!c->trip) {c->trip=why;c->trip_ms=now;}}
/* A process reads MetalPluginName or MetalPluginClassName. True: tell it NativeMetal. */
static inline bool npc_ask(NativeAdrenoPluginChoice *c,const char *name,int pid,uint64_t now)
{
    const int i=npc_find(name);
    if(!c->on || i<0 || pid<=0)return false;
    NativeAdrenoPluginProcess &p=c->p[i];
    if(p.pid==pid)return p.native;
    const uint64_t before=p.asked_ms;
    const uint32_t starts=p.starts+1;
    if(starts>=3 && p.native && now<=before+NPC_EXIT_MS)npc_trip(c,NPC_EXITS,now);
    p={};p.pid=pid;p.starts=starts;p.asked_ms=now;p.native=!c->trip;
    return p.native;
}
/* A process opens the GPU. False: refuse. frames: finished frames so far. */
static inline bool npc_open(NativeAdrenoPluginChoice *c,const char *name,int pid,uint64_t now,uint64_t frames)
{
    if(!c->on)return true;
    const int i=npc_find(name);
    if(i<0) {
        if(c->trip)return true;
        ++c->refused;
        return false;
    }
    NativeAdrenoPluginProcess &p=c->p[i];
    if(p.pid==pid && !p.opened) {p.opened=true;p.opened_ms=now;p.frames=frames;}
    return true;
}
/* Once a second. frames, faults and hangs only ever grow; hang_fence: the last finished fence at the newest hang report. Returns the reason,
 * 0 while NativeMetal stays. */
static inline int npc_tick(NativeAdrenoPluginChoice *c,uint64_t now,uint64_t frames,uint64_t faults,uint64_t hangs,uint32_t hang_fence)
{
    if(!c->on)return 0;
    if(!c->based) {c->based=true;c->faults=faults;c->hangs=hangs;}
    if(hangs!=c->hangs) {
        if(!c->stuck || hang_fence!=c->stuck_fence)++c->stuck;
        c->stuck_fence=hang_fence;c->hangs=hangs;
    }
    const NativeAdrenoPluginProcess &d=c->p[0];
    if(faults>c->faults || c->stuck>=NPC_HANGS)npc_trip(c,NPC_GPU,now);
    else if(d.native && d.opened && frames==d.frames && now>=d.opened_ms+NPC_FRAME_MS)npc_trip(c,NPC_NO_FRAME,now);
    else if(d.native && !d.opened && now>=d.asked_ms+NPC_OPEN_MS)npc_trip(c,NPC_NO_OPEN,now);
    return c->trip;
}
/* After a trip and NPC_GRACE_MS (the fault's record goes first): the processes that still run NativeMetal, each reported once. */
static inline unsigned npc_victims(NativeAdrenoPluginChoice *c,uint64_t now,int pid[NPC_LISTED],const char *name[NPC_LISTED])
{
    unsigned n=0;
    if(!c->on || !c->trip || now-c->trip_ms<NPC_GRACE_MS)return 0;
    for(unsigned i=0;i<NPC_LISTED;++i)if(c->p[i].native) {pid[n]=c->p[i].pid;name[n++]=kNpcNames[i];c->p[i].native=false;}
    return n;
}
#endif
