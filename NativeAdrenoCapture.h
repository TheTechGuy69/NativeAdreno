/* SPDX-License-Identifier: MIT */
/* gr2 (UniXNU-amethyst PLAN-min-boots.md, boot 1): what the GPU was doing when a job hung, and the new hang rule beside the old one. Log only:
 * nothing here decides anything. Everything is off (no register is touched, no list is kept) until the board sets native_adreno_watch.
 * This header is pure: host-tested by tests/test_capture.cpp. A8xx register numbers: Linux a6xx.xml (variants A8XX-) and a8xx_gpu.c. */
#ifndef NATIVE_ADRENO_CAPTURE_H
#define NATIVE_ADRENO_CAPTURE_H
#include <stdint.h>
#include <string.h>
enum : uint32_t {NAC_WATCH_CAPTURE=1u,NAC_WATCH_SHADOW=2u};   /* native_adreno_watch */
/* The board's register access for the capture: every read and write goes through its own allow list. Nonzero: refused, nothing touched. */
struct NacIo {int (*read)(uint32_t reg,uint32_t *value);int (*write)(uint32_t reg,uint32_t value);};
enum : uint32_t {NAC_APERTURE=0x081c,NAC_DBG_ADDR=0x08f8,NAC_DBG_DATA=0x08f9,NAC_INT0=0x006a,NAC_INT0_HANG=1u<<23,NAC_ASLEEP=0xdeafbeadu,NAC_DBG_FIRST=0x7005,NAC_DBG_LAST=0x7010};
static const uint32_t nac_aperture_of[2]={0x1000u,0x2000u};   /* BR, BV (CP_APERTURE_CNTL_HOST PIPEID, bits 12-15) */
/* The registers outside a pipe, then the ones read once per pipe behind the aperture. The board's read list is exactly these plus DBG_DATA and the
 * aperture itself. */
#define NAC_GLOBALS 7
#define NAC_PIPES 26
static const uint32_t nac_global_regs[NAC_GLOBALS]={0x0012,0x0013,0x0015,0x0016,0x001e,0x006a,0x08b5};   /* RBBM STATUS, STATUS1, GFX, GFX1, MISC, INT_0, CP INT global */
static const uint32_t nac_pipe_regs[NAC_PIPES]={0x0806,0x0807,0x080a,0x08b3,0x08b7,0x084f,0x08bb,   /* RPTR, WPTR, BV RPTR, HW fault, INT pipe, protect, SQE status */
    0x0900,0x0901,0x0902,0x0903,0x0904,0x0905,0x0906,0x0907,0x0908,0x0909,0x090a,0x090b,            /* IB1..IB3: base lo, hi, left, size */
    0x0918,0x0919,0x091a,0x091b,0x0921,0x0922,0x0923};                                             /* ROQ left RB, IB1..IB3; ROQ status IB1..IB3 */
static const uint32_t nac_status_reg[2]={0x001a,0x001c};   /* RBBM_GFX_BR_STATUS, _BV_STATUS */
struct NacPipe {uint32_t status,reg[NAC_PIPES],dbg[NAC_DBG_LAST-NAC_DBG_FIRST+1];};
/* refused: the register the board refused, 0 none. aperture_old: what the pipe choice was before; left: 1 = it (or the debug choice) was not put back. */
struct NacRegs {uint32_t ok,refused,global[NAC_GLOBALS];struct NacPipe pipe[2];uint32_t aperture_old,aperture_back,left,debug;};
/* One look: everything once, then the selectors get their old values back whatever happened. debug 0: without the debug words (3 writes in all:
 * BR, BV, the old value); 1: with them. Called only from native_adreno_healthy_look, _slow_look and _hang_capture, never from the hang check. */
static inline int nac_read_regs(const struct NacIo *io,struct NacRegs *r,int debug)
{
    memset(r,0,sizeof *r);r->debug=debug!=0;
    if(!io || !io->read || !io->write)return 0;
    uint32_t bad=0;
    for(unsigned i=0;i<NAC_GLOBALS && !bad;++i)if(io->read(nac_global_regs[i],&r->global[i]))bad=nac_global_regs[i];
    for(unsigned p=0;p<2 && !bad;++p)if(io->read(nac_status_reg[p],&r->pipe[p].status))bad=nac_status_reg[p];
    if(!bad && (io->read(NAC_APERTURE,&r->aperture_old) || r->aperture_old==NAC_ASLEEP))bad=NAC_APERTURE;   /* no old value, no write */
    bool touched=false;
    for(unsigned p=0;p<2 && !bad;++p) {
        struct NacPipe *q=&r->pipe[p];
        if(io->write(NAC_APERTURE,nac_aperture_of[p])) {bad=NAC_APERTURE;break;}
        touched=true;
        for(unsigned i=0;i<NAC_PIPES && !bad;++i)if(io->read(nac_pipe_regs[i],&q->reg[i]))bad=nac_pipe_regs[i];
        if(!debug || bad)continue;
        uint32_t old=0,back=0;
        if(io->read(NAC_DBG_ADDR,&old) || old==NAC_ASLEEP) {bad=NAC_DBG_ADDR;continue;}
        for(uint32_t d=NAC_DBG_FIRST;d<=NAC_DBG_LAST && !bad;++d)
            if(io->write(NAC_DBG_ADDR,d) || io->read(NAC_DBG_DATA,&q->dbg[d-NAC_DBG_FIRST]))bad=NAC_DBG_ADDR;
        if(io->write(NAC_DBG_ADDR,old) || io->read(NAC_DBG_ADDR,&back) || back!=old)r->left=1;
    }
    if(touched) {
        const int w=io->write(NAC_APERTURE,r->aperture_old);
        if(io->read(NAC_APERTURE,&r->aperture_back) || w || r->aperture_back!=r->aperture_old)r->left=1;
    }
    r->refused=bad;r->ok=!bad;
    return !bad;
}
static inline uint64_t nac_u64(const uint32_t *at) {return (uint64_t)at[1]<<32|at[0];}
/* Where a pipe is in IB level 1..3. source 0: CP_IBn registers (base, left, size); 1: the SQE debug words (base, size, offset), as a8xx_gpu.c. */
struct NacPos {uint64_t base;uint32_t size,reached;};
static inline struct NacPos nac_pos(const struct NacPipe *p,unsigned level,unsigned source)
{
    struct NacPos o={0,0,0};
    if(source) {const uint32_t *d=&p->dbg[(level-1)*4];o.base=nac_u64(d);o.size=d[2]&0xfffffu;o.reached=d[3]&0xfffffu;return o;}
    const uint32_t *r=&p->reg[7+(level-1)*4];
    o.base=nac_u64(r);o.size=r[3]&0xfffffu;
    const uint32_t left=r[2]&0xfffffu;
    o.reached=left<=o.size?o.size-left:0;
    return o;
}
/* One number that changes when either pipe moves: IB bases, words left, debug offsets, ring read pointers, what the ROQ holds. */
static inline uint64_t nac_position(const struct NacRegs *r)
{
    uint64_t h=0xcbf29ce484222325ull;
    for(unsigned p=0;p<2;++p) {
        const struct NacPipe *q=&r->pipe[p];
        for(unsigned i=0;i<NAC_PIPES;++i)if(i==0 || i==2 || (i>=7 && i<23))h=(h^q->reg[i])*0x100000001b3ull;
        for(unsigned i=0;i<12;++i)h=(h^q->dbg[i])*0x100000001b3ull;
    }
    return h;
}

/* ---- the commands ---- */
static inline uint32_t nac_odd(uint32_t v) {uint32_t p=1;while(v) {p^=1;v&=v-1;}return p;}
struct NacPacket {uint32_t type,id,count;};
static inline int nac_packet(uint32_t w,struct NacPacket *p)
{
    if((w>>28)==7u) {
        p->type=7;p->id=(w>>16)&0x7f;p->count=w&0x3fff;
        return !(w&0x0f004000u) && ((w>>15)&1)==nac_odd(p->count) && ((w>>23)&1)==nac_odd(p->id);
    }
    if((w>>28)==4u) {
        p->type=4;p->id=(w>>8)&0x3ffff;p->count=w&0x7f;
        return p->count && !(w&0x04000000u) && ((w>>7)&1)==nac_odd(p->count) && ((w>>27)&1)==nac_odd(p->id);
    }
    return 0;
}
/* The packet that holds word pos, and the one before it: the first start from which the headers chain up to pos. -1: none. */
static inline void nac_find(const uint32_t *w,unsigned n,unsigned pos,int *at,int *before)
{
    *at=*before=-1;
    for(unsigned s=0;s<=pos && s<n;++s) {
        int last=-1;
        for(unsigned i=s;i<n;) {
            struct NacPacket p;
            if(!nac_packet(w[i],&p))break;
            if(i+1+p.count>pos) {*at=(int)i;*before=last;return;}
            last=(int)i;i+=1+p.count;
        }
    }
}
/* A wait: 1 CP_WAIT_REG_MEM on memory, 2 the same on a register, 3 CP_WAIT_TIMESTAMP; 0 none. */
struct NacWait {uint32_t kind,function,want,mask;uint64_t at;};
static inline int nac_wait(const uint32_t *w,unsigned n,int at,struct NacWait *o)
{
    struct NacPacket p;
    memset(o,0,sizeof *o);
    if(at<0 || !nac_packet(w[at],&p) || p.type!=7 || (unsigned)at+1+p.count>n)return 0;
    const uint32_t *a=w+at+1;
    if(p.id==0x3c && p.count>=5) {
        o->kind=((a[0]>>4)&3)==1?1u:2u;o->function=a[0]&7;o->at=nac_u64(a+1);o->want=a[3];o->mask=a[4];return 1;
    }
    if(p.id==0x14 && p.count>=4) {o->kind=3;o->function=5;o->at=nac_u64(a+1);o->want=a[3];o->mask=0xffffffffu;return 1;}
    return 0;
}
static inline int nac_wait_over(const struct NacWait *w,uint32_t value)
{
    const uint32_t v=value&w->mask,r=w->want;
    switch(w->function) {case 1:return v<r;case 2:return v<=r;case 3:return v==r;case 4:return v!=r;case 5:return v>=r;case 6:return v>r;default:return 1;}
}
static inline const char *nac_name(uint32_t type,uint32_t id)
{
    if(type==4)return "register write";
    switch(id) {
    case 0x10:return "NOP";case 0x12:return "WAIT_MEM_WRITES";case 0x13:return "WAIT_FOR_ME";case 0x14:return "WAIT_TIMESTAMP";case 0x17:return "THREAD_CONTROL";
    case 0x1f:return "RESET_CONTEXT_STATE";case 0x26:return "WAIT_FOR_IDLE";case 0x33:return "EXEC_CS";case 0x38:return "DRAW_INDX_OFFSET";case 0x3c:return "WAIT_REG_MEM";
    case 0x3d:return "MEM_WRITE";case 0x3f:return "INDIRECT_BUFFER";case 0x43:return "SET_DRAW_STATE";case 0x46:return "EVENT_WRITE";
    case 0x53:return "SMMU_TABLE_UPDATE";case 0x65:return "SET_MARKER";case 0x73:return "MEM_TO_MEM";default:return "other";
    }
}

/* ---- buffers and surfaces: a list of the last maps, frees and unmaps of every process ---- */
enum : uint32_t {NAC_MAPPED=1,NAC_FREE_ASKED=2,NAC_UNMAPPED=3};
struct NacLife {
    uint64_t ms,handle,iova,bytes,page;   /* handle: the address space's own (they count up, never reused); page: the physical address of the first page */
    const void *vm;
    uint32_t need,done;                   /* frees and unmaps: the process's newest submission then, and the newest finished fence then */
    uint32_t kind,imported;               /* imported: an app's surface or no-copy buffer */
};
#define NAC_LIFE 4096   /* gr2b: 512 did not reach back 2 s before hang 1 of gr2 (2908 events in that minute, 8915 in the busiest) */
struct NacLifeLog {struct NacLife e[NAC_LIFE];uint32_t count;uint8_t cls[NAC_LIFE];};   /* cls: nac_life_view's own notes */
static inline void nac_life_add(struct NacLifeLog *l,const struct NacLife *e) {l->e[l->count%NAC_LIFE]=*e;l->count=l->count+1;}
static inline int nac_overlap(uint64_t a,uint64_t an,uint64_t b,uint64_t bn) {return a<b+bn && b<a+an;}
/* What an event means for the stuck job, the worst first. */
enum : uint32_t {NAC_L_NONE=0,NAC_L_TOO_EARLY=1,NAC_L_PAGE=2,NAC_L_ADDRESS=3,NAC_L_BEFORE=4,NAC_L_ASKED=5,NAC_L_NEW=6,NAC_L_CLASSES=7};
static inline const char *nac_life_text(uint32_t c)
{
    static const char *const t[NAC_L_CLASSES]={"-","UNMAPPED WHILE THE JOB COULD STILL USE IT","its memory was given to another buffer while the job ran",
        "a new buffer at an address freed shortly before","freed in the 2 s before the job was sent","freed after the job was sent, kept until it ends","mapped after the job was sent"};
    return c<NAC_L_CLASSES?t[c]:"?";
}
struct NacJobId {const void *vm;uint32_t fence;uint64_t vm_next,sent_ms;};
/* need: the process's newest submission at the free. At or after the job's fence: the job may name that buffer, so it must stay until then. */
#define NAC_LIFE_STEPS 1000000u   /* comparisons in one view: it runs before the recovery, under the driver's lock (without the limit up to 4.2 million) */
static inline uint32_t nac_life_class(const struct NacLifeLog *l,uint32_t index,const struct NacJobId *j,uint32_t *steps)
{
    const struct NacLife *e=&l->e[index%NAC_LIFE];
    const uint32_t first=l->count>NAC_LIFE?l->count-NAC_LIFE:0;
    if(e->vm==j->vm && e->kind==NAC_UNMAPPED) {
        if((int32_t)(e->need-j->fence)>=0 && (int32_t)(e->done-j->fence)<0 && e->handle<j->vm_next)return NAC_L_TOO_EARLY;
        return e->ms<=j->sent_ms && j->sent_ms-e->ms<=2000?NAC_L_BEFORE:NAC_L_NONE;
    }
    if(e->vm==j->vm && e->kind==NAC_FREE_ASKED)return (int32_t)(e->need-j->fence)>=0?NAC_L_ASKED:NAC_L_NONE;
    if(e->kind!=NAC_MAPPED || (e->vm==j->vm?e->handle<j->vm_next:e->ms<j->sent_ms))return NAC_L_NONE;
    uint32_t c=e->vm==j->vm?NAC_L_NEW:NAC_L_NONE;
    for(uint32_t k=index;k-->first;) {   /* mapped while the job ran: over something the process gave up shortly before it or since? */
        const struct NacLife *u=&l->e[k%NAC_LIFE];
        if(u->ms+2000<j->sent_ms)break;   /* in order of time: nothing older counts */
        if(!*steps)break;
        --*steps;
        if(u->vm!=j->vm || u->kind!=NAC_UNMAPPED)continue;
        if(u->page && u->page==e->page && !(u->imported && e->imported))return NAC_L_PAGE;
        if(e->vm==j->vm && nac_overlap(u->iova,u->bytes,e->iova,e->bytes))c=NAC_L_ADDRESS;
    }
    return c;
}
#define NAC_LIFE_ROWS 48
#define NAC_LIFE_EACH 8   /* rows per class (gr2b: 116 harmless frees had used up all 24 rows), the newest */
struct NacLifeView {uint32_t n,total[NAC_L_CLASSES],complete,cut;struct NacLife row[NAC_LIFE_ROWS];uint32_t cls[NAC_LIFE_ROWS];};   /* complete: the list reaches back 2 s before the job; cut: NAC_LIFE_STEPS used up, the newest events were not all compared */
static inline void nac_life_view(struct NacLifeLog *l,const struct NacJobId *j,struct NacLifeView *v)
{
    memset(v,0,sizeof *v);
    const uint32_t first=l->count>NAC_LIFE?l->count-NAC_LIFE:0;
    v->complete=!first || l->e[first%NAC_LIFE].ms+2000<=j->sent_ms;
    uint32_t steps=NAC_LIFE_STEPS;
    for(uint32_t k=first;k!=l->count;++k) {const uint32_t c=nac_life_class(l,k,j,&steps);l->cls[k%NAC_LIFE]=(uint8_t)c;if(c)++v->total[c];}
    v->cut=!steps;
    for(uint32_t want=1;want<NAC_L_CLASSES;++want) {
        uint32_t shown=0;
        for(uint32_t k=l->count;k-->first && shown<NAC_LIFE_EACH && shown<v->total[want];)
            if(l->cls[k%NAC_LIFE]==want && v->n<NAC_LIFE_ROWS) {v->row[v->n]=l->e[k%NAC_LIFE];v->cls[v->n++]=want;++shown;}
    }
}
/* The newest event over one address of one process: what is, or was, there. */
static inline int nac_life_at(const struct NacLifeLog *l,const void *vm,uint64_t iova,struct NacLife *out)
{
    const uint32_t first=l->count>NAC_LIFE?l->count-NAC_LIFE:0;
    for(uint32_t k=l->count;k-->first;) {
        const struct NacLife *e=&l->e[k%NAC_LIFE];
        if(e->vm==vm && nac_overlap(e->iova,e->bytes,iova,4)) {*out=*e;return 1;}
    }
    return 0;
}

/* ---- the capture ---- */
#define NAC_WORDS 48
#define NAC_BACK 28
#define NAC_WINDOWS 14   /* per pipe: the ring, then IB1..IB3 by the registers and by the debug words */
struct NacWindow {uint32_t ok,unread,pipe,level,source;struct NacPos pos;uint64_t first;uint32_t n,stop,word[NAC_WORDS];int32_t at,before;};   /* stop: the index in word[] the CP reached; unread: a buffer is mapped there, reading it failed (not ok) */
struct NacWaitFact {uint32_t window;struct NacWait w;uint32_t cpu,ram,over,live,late;uint64_t handle,base,bytes;uint32_t history;struct NacLife last;};   /* over: bit 0 by the CPU's value, bit 1 by RAM's */
#define NAC_WAITS 4
/* gr2c: how the job got there, from memory (no register): the words of the buffer BV stands in, up to its place, and the state groups these words set
 * (groups set earlier, in another buffer or before these words, are not in it) (CP_SET_DRAW_STATE: the registers of the next draw), each group's first words. */
#define NAC_LEAD 128
#define NAC_GROUPS 64   /* the id has 6 bits since A750 */
#define NAC_GROUP_WORDS 24
struct NacGroup {uint32_t set,header,n,unread;uint64_t at;uint32_t word[NAC_GROUP_WORDS];};   /* set: 1 = in force; header: count in bits 0-15, group in 24-29 */
static inline void nac_groups(const uint32_t *w,unsigned n,struct NacGroup g[NAC_GROUPS],uint32_t *known)
{
    memset(g,0,sizeof *g*NAC_GROUPS);*known=0;
    for(unsigned s=0;s<n;++s) {   /* the first start from which the headers chain to the end; a packet the place lies inside counts as not run */
        unsigned i=s;struct NacPacket p;
        while(i<n && nac_packet(w[i],&p) && i+1+p.count<=n)i+=1+p.count;
        if(i<n && !nac_packet(w[i],&p))continue;
        for(i=s;i<n && nac_packet(w[i],&p) && i+1+p.count<=n;i+=1+p.count) {
            if(p.type!=7 || p.id!=0x43)continue;
            for(unsigned k=i+1;k+3<=i+1+p.count;k+=3) {
                struct NacGroup *q=&g[(w[k]>>24)&63u];
                if(w[k]&(1u<<18)) {memset(g,0,sizeof *g*NAC_GROUPS);continue;}   /* DISABLE_ALL_GROUPS */
                q->header=w[k];q->at=nac_u64(w+k+1);q->set=!(w[k]&(1u<<17)) && (w[k]&0xffffu) && q->at;
            }
        }
        *known=1;return;
    }
}
#define NAC_IBS 16
#define NAC_JOBS 16
struct NacCapture {
    uint32_t ok,fence,done,last,pid;char name[20];
    const void *vm;uint64_t sent_ms;        /* the job's address space (a name only, never followed) and when it was sent */
    uint64_t tag,before_tag;uint32_t before_fence,age_ms;
    uint32_t fault_ok,fault[4];
    uint32_t ib_count;struct {uint64_t iova;uint32_t words,live;} ib[NAC_IBS];
    struct NacRegs regs[2];
    uint32_t windows;struct NacWindow window[NAC_WINDOWS];
    uint32_t waits;struct NacWaitFact wait[NAC_WAITS];
    uint32_t jobs;struct {uint32_t fence,age_ms,ibs;uint64_t tag;} job[NAC_JOBS];
    struct NacLifeView life;
    uint32_t lead_n,lead_unread,groups_known;uint64_t lead_at,lead_base;uint32_t lead[NAC_LEAD];struct NacGroup group[NAC_GROUPS];   /* gr2c */
};

/* ---- the healthy sample: ONE look at an ordinary job that has just started, at a fixed time of the boot, to prove the registers ---- */
struct NacSample {uint32_t done,fence,by,left;uint64_t base;struct NacRegs regs;uint32_t pid;char name[20];};   /* pid, name: whose job (native_adreno_healthy_look) */   /* done: 1 right, 2 wrong, 3 the job ended first (not judged); by: bit 0 the registers, bit 1 the debug words: inside a job's buffers; bit 2: in another buffer of the process */
static inline void nac_sample_set(struct NacSample *s,const struct NacRegs *r,uint32_t inside,uint32_t fence,uint64_t base,int still_running)
{
    if(s->done)return;
    s->regs=*r;s->fence=fence;s->by=inside;s->base=base;s->left=r->left;
    s->done=!r->ok?3u:inside?1u:still_running?2u:3u;
}

/* ---- the new hang rule beside the old one ---- */
#define NAC_SLOW_CHECKS 3u          /* a row for a job seen unfinished at this many checks (500 ms apart) */
#define NAC_LOOK_CHECKS 2u          /* looks (selector writes) only from this check on: the job is at least 0.5 s old */
#define NAC_STILL_LOOKS 4u          /* the same place at so many looks (the board leaves 400 ms between them) */
#define NAC_LOOKS_MAX 30u           /* looks at one job */
#define NAC_LIMIT_US 10000000u
struct NacSlowRow {uint32_t fence;uint64_t tag;uint32_t ms,old_ms,new_ms,why,detector_ms,still_ms,moved,reads,unread,end;};   /* *_ms: 0 = never said so; why: 1 detector, 2 not moving, 3 limit; end: 1 finished, 2 killed */
struct NacSlow {uint32_t seen_ok,seen;   /* gr2c: the detector's bit at the last check that read it, whatever job ran then; kept from job to job */
    uint32_t fence,checks,still,int_base,base_ok,have_pos;uint64_t tag,since_us,pos;struct NacSlowRow row;};
static inline uint32_t nac_ms(uint64_t from,uint64_t to) {const uint64_t m=(to-from)/1000;return m?(uint32_t)m:1u;}
/* The watched job ended. 1: *out is its row. */
static inline int nac_slow_end(struct NacSlow *s,uint64_t now,uint32_t end,struct NacSlowRow *out)
{
    const int row=s->fence && s->checks>=NAC_SLOW_CHECKS;
    if(row) {*out=s->row;out->fence=s->fence;out->tag=s->tag;out->ms=nac_ms(s->since_us,now);out->end=end;}
    const uint32_t ok=s->seen_ok,seen=s->seen;
    memset(s,0,sizeof *s);
    s->seen_ok=ok || end==2;s->seen=end==2?0:seen;   /* a recovery resets the GPU and with it the bit (gr2b: clear at t=780 after three hangs) */
    return row;
}
static inline void nac_slow_decide(struct NacSlow *s,uint64_t now)
{
    if(s->row.new_ms)return;
    const uint32_t why=s->row.detector_ms?1u:s->row.still_ms?2u:now-s->since_us>=NAC_LIMIT_US?3u:0u;
    if(why) {s->row.new_ms=nac_ms(s->since_us,now);s->row.why=why;}
}
/* One hang check: reads only. fence: the oldest unfinished job (0 none), old_says: the old rule called it hung at this check, int_ok/int0: the
 * detector's bit (kept from before the job: only a new one counts, only a GPU reset clears it). gr2c: "before the job" is the last check before
 * its first one, not the first one itself: in gr2b's hangs 2 and 3 the bit came within the job's first 500 ms and was taken for an old one. 1: *out is the row of the job that ended before this one. */
static inline int nac_slow_step(struct NacSlow *s,uint64_t now,uint32_t fence,uint64_t tag,int old_says,int int_ok,uint32_t int0,struct NacSlowRow *out)
{
    int row=0;
    if(fence!=s->fence) {
        row=nac_slow_end(s,now,1,out);
        if(!fence)return row;
        s->fence=fence;s->tag=tag;s->since_us=now;s->checks=1;s->base_ok=int_ok!=0;s->int_base=int0&NAC_INT0_HANG&(s->seen_ok?s->seen:~0u);
        if(int_ok) {s->seen_ok=1;s->seen=int0&NAC_INT0_HANG;}
        return row;
    }
    if(!fence)return 0;
    ++s->checks;
    if(int_ok) {s->seen_ok=1;s->seen=int0&NAC_INT0_HANG;}
    if(int_ok && s->base_ok && !s->int_base && (int0&NAC_INT0_HANG) && !s->row.detector_ms)s->row.detector_ms=nac_ms(s->since_us,now);
    if(old_says && !s->row.old_ms)s->row.old_ms=nac_ms(s->since_us,now);
    nac_slow_decide(s,now);
    return row;
}
/* The job a look is wanted for: slow already, and the new rule has not decided yet. 0: none. */
static inline uint32_t nac_slow_wants(const struct NacSlow *s)
{
    return s->fence && s->checks>=NAC_LOOK_CHECKS && !s->row.new_ms && s->row.reads+s->row.unread<NAC_LOOKS_MAX?s->fence:0;
}
static inline void nac_slow_look(struct NacSlow *s,uint64_t now,int pos_ok,uint64_t pos)
{
    if(!pos_ok) {++s->row.unread;return;}
    ++s->row.reads;
    if(s->have_pos && s->pos==pos) {if(++s->still>=NAC_STILL_LOOKS && !s->row.still_ms)s->row.still_ms=nac_ms(s->since_us,now);}
    else {if(s->have_pos)++s->row.moved;s->still=1;}
    s->pos=pos;s->have_pos=1;
    nac_slow_decide(s,now);
}
#define NAC_SLOW_ROWS 32
/* What the board prints (memory reads only): the sample, and the rows of ended slow jobs (count: all of them; [i % NAC_SLOW_ROWS]). wrong: jobs the
 * new rule called hung that then finished by themselves (-878). */
struct NacWatch {struct NacSample sample;struct NacSlowRow slow[NAC_SLOW_ROWS];uint32_t slow_count,wrong,look_fence,looks,left;};   /* look_fence: the slow job a look is wanted for; left: looks whose selectors were not put back */
#endif
