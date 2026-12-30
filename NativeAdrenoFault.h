/* SPDX-License-Identifier: MIT */
/* gr2f-log (UniXNU-amethyst PLAN-min-boots.md 24): the record of a GPU memory fault, taken once, before the service closes. Read only: it writes no
 * GPU register and changes no mapping. Question it answers: the hardware reported an address below 4 GiB, where no process buffer can be. Which
 * buffer lies at the same address with the upper half it should have had, and where in the job's words does that address stand with a zero there?
 * Everything here is pure (tests/test_fault.cpp); it costs nothing until a fault. */
#ifndef NATIVE_ADRENO_FAULT_H
#define NATIVE_ADRENO_FAULT_H
#include "NativeAdrenoCapture.h"
/* Read by the board before it asks for the record: the SMMU context's FSR, FAR, FSYNR0, FSYNR1, TTBR0, CONTEXTIDR, the stream, and the GPU's
 * UCHE_CLIENT_PF (0x0e11). bad: a bit per register that could not be read, 0 nothing (the board: AmethystGpuCxProbe.cpp g2FaultFirst). */
struct NafRegs {uint32_t bad,fsr,far_lo,far_hi,fsynr0,fsynr1,ttbr_lo,ttbr_hi,contextidr,sid,client;};
static inline uint64_t naf_far(const struct NafRegs *r) {return (uint64_t)r->far_hi<<32|r->far_lo;}
/* Who read or wrote: Linux a8xx_fault_block (FSYNR1 bits 0-7) and a8xx_uche_fault_block (UCHE_CLIENT_PF bits 0-6). */
static inline const char *naf_unit(uint32_t fsynr1,uint32_t client)
{
    static const char *const uche[]={"BR_VFD","BR_SP","BR_VSC","BR_VPC","BR_HLSQ","BR_PC","BR_LRZ","BR_TP","BV_VFD","BV_SP","BV_VSC","BV_VPC","BV_HLSQ","BV_PC","BV_LRZ","BV_TP","STCHE"};
    static const char *const unit[]={"CP","UCHE","UCHE_LPAC","","CCU","Flag cache","PREFETCH","GMU","LPAC","UCHE_HPAC"};
    const uint32_t mid=fsynr1&0xffu,who=client&0x7fu;
    if(mid==3)return who<sizeof uche/sizeof uche[0]?uche[who]:"UCHE (client unknown)";
    return mid<sizeof unit/sizeof unit[0]?unit[mid]:"unknown";
}
#define NAF_HALVES 8      /* the lookup: the address as reported, then with 1 to 7 more in the upper half (gr2e's backboardd had 8814 MiB) */
#define NAF_OTHERS 8
#define NAF_SEGS 256
#define NAF_CMD 49152     /* words of the job kept: its buffers, the buffers they call and its state groups */
#define NAF_HITS 24
#define NAF_AROUND 8      /* words shown around a hit: 3 before, the address (2), 3 after */
#define NAF_SMALL 0x100000u          /* other live buffers up to this size are searched (descriptors, constants), */
#define NAF_SCAN_US 400000u          /* for this long at most */
#define NAF_NEAR 0x10000u /* without a buffer at the same low half: addresses up to this far below the fault */
struct NafLook {uint64_t at;uint32_t live,owner;uint64_t handle,base,bytes;uint32_t history;struct NacLife last;};
struct NafOther {uint32_t half;char name[20];struct NacLife e;};        /* the same address in another process */
enum : uint32_t {NAF_IB=1,NAF_NESTED=2,NAF_GROUP=3,NAF_BUFFER=4};
struct NafSeg {uint64_t at;uint32_t words,first,n,kind,parent,unread;};  /* n words from cmd[first]; n < words: no room, or unread */
struct NafHit {uint64_t at;uint32_t kind,seg,high,want,n,pos,word[NAF_AROUND];};   /* want: the upper half of the buffer found there; ~0 not known */
struct NafRange {uint32_t low,bytes,high;};
struct NafRecord {
    struct NafRegs regs;
    uint32_t done,last,waiting,job,same_table,fence,context,pid;uint64_t tag,age_ms,table;const void *vm;char name[20];
    struct NafLook look[NAF_HALVES];struct NafOther other[NAF_OTHERS];uint32_t others;
    struct NafRange range[NAF_HALVES];uint32_t ranges;
    struct NafSeg seg[NAF_SEGS];uint32_t segs,segs_lost,words,unread;
    struct NafHit zero[NAF_HITS],whole[NAF_HITS];uint32_t zeros,wholes;   /* the address with a zero upper half; with the right one */
    uint32_t buffers,buffers_big,buffers_late,buffers_unread,us;uint64_t searched;
    uint32_t gone;             /* the job was no longer there when a later part of the record was asked for */
    uint32_t stall_fault[32];  /* naf_stall_fault() */
    uint32_t cmd[NAF_CMD];
};
/* The record is taken in parts, so the board can save each one before the next begins. */
enum : uint32_t {NAF_WHO=0,NAF_JOB=1,NAF_BUFFERS=2,NAF_PARTS=3};   /* who had the address; the job's words; the other buffers */
/* Which addresses to look for: each buffer found (live, else freed) by its low half; and, always, up to NAF_NEAR below the fault. */
static inline void naf_ranges(struct NafRecord *o)
{
    o->ranges=0;
    for(uint32_t i=1;i<NAF_HALVES;++i) {
        const struct NafLook *l=&o->look[i];
        const uint64_t base=l->live?l->base:l->history?l->last.iova:0,bytes=l->live?l->bytes:l->history?l->last.bytes:0;
        if(!bytes)continue;
        struct NafRange *r=&o->range[o->ranges++];
        const uint64_t room=0x100000000ull-(uint32_t)base;
        r->low=(uint32_t)base;r->high=(uint32_t)(base>>32);r->bytes=(uint32_t)(bytes<room?bytes:room-1);
    }
    struct NafRange *r=&o->range[o->ranges++];   /* at most NAF_HALVES-1 before it */
    const uint32_t low=o->regs.far_lo,back=low<NAF_NEAR?low:NAF_NEAR;
    r->low=low-back;r->bytes=back+1;r->high=~0u;
}
/* 0: not one of the addresses; 1: with a zero upper half; 2: with the buffer's. Descriptors keep other fields from bit 17 of the upper word on. */
static inline int naf_match(const struct NafRecord *o,uint32_t low,uint32_t high,uint32_t *want)
{
    const uint32_t half=high&0x1ffffu;
    for(uint32_t i=0;i<o->ranges;++i) {
        const struct NafRange *r=&o->range[i];
        if(low-r->low>=r->bytes)continue;
        *want=r->high;
        if(!half)return 1;
        if(r->high==~0u?half<NAF_HALVES:half==r->high)return 2;
    }
    return 0;
}
/* Looks at words [from, to) of w[0..n), each with the word after it. */
static inline void naf_scan(struct NafRecord *o,const uint32_t *w,uint32_t n,uint32_t from,uint32_t to,uint64_t at,uint32_t kind,uint32_t seg)
{
    for(uint32_t i=from;i<to && i+1<n;++i) {
        uint32_t want=0;
        if(!w[i])continue;
        const int m=naf_match(o,w[i],w[i+1],&want);
        if(!m)continue;
        uint32_t *count=m==1?&o->zeros:&o->wholes;const struct NafHit *list=m==1?o->zero:o->whole;bool seen=false;
        for(uint32_t k=0;k<*count && k<NAF_HITS;++k)if(list[k].at==at+4ull*i)seen=true;   /* the job's own words lie in a live buffer too */
        if(seen)continue;
        if(*count<NAF_HITS) {
            struct NafHit *h=m==1?&o->zero[*count]:&o->whole[*count];
            const uint32_t first=i<3?0:i-3;
            h->at=at+4ull*i;h->kind=kind;h->seg=seg;h->high=w[i+1];h->want=want;h->pos=i-first;h->n=n-first<NAF_AROUND?n-first:NAF_AROUND;
            memcpy(h->word,w+first,4u*h->n);
        }
        ++*count;
    }
}
static inline void naf_push(struct NafRecord *o,uint64_t at,uint32_t words,uint32_t kind,uint32_t parent)
{
    if(!at || !words)return;
    for(uint32_t i=0;i<o->segs;++i)if(o->seg[i].at==at && o->seg[i].words>=words)return;
    if(o->segs==NAF_SEGS) {++o->segs_lost;return;}
    struct NafSeg *s=&o->seg[o->segs++];
    memset(s,0,sizeof *s);s->at=at;s->words=words;s->kind=kind;s->parent=parent;
}
/* The buffers and state groups one buffer names: CP_INDIRECT_BUFFER (0x3f) and CP_SET_DRAW_STATE (0x43). */
static inline void naf_follow(struct NafRecord *o,uint32_t seg)
{
    const uint32_t n=o->seg[seg].n,*w=o->cmd+o->seg[seg].first;struct NacPacket p;
    for(uint32_t i=0;i<n && nac_packet(w[i],&p) && i+1+p.count<=n;i+=1+p.count) {
        if(p.type!=7)continue;
        if(p.id==0x3f && p.count>=3)naf_push(o,nac_u64(w+i+1),w[i+3]&0xfffffu,NAF_NESTED,seg);
        if(p.id==0x43)for(uint32_t k=i+1;k+3<=i+1+p.count;k+=3)if(!(w[k]&(3u<<17)))naf_push(o,nac_u64(w+k+1),w[k]&0xffffu,NAF_GROUP,seg);
    }
}
/* native_adreno_stall_fault, with the meaning of the newer upstream driver (asteroids NativeAdrenoSubmit.cpp findFault), from the words kept here:
 * [0] words equal to the fault's low half, [1] of those followed by 0, [2] level of the first (1 the job's buffer, 2 one it calls, 3 a state group,
 * which upstream does not search), [3..4] that buffer, [5] offset, [6..15] eight words before, it, the one after. [16] the nearest word at most
 * 1 MiB below the fault and followed by 0, [17] its distance, [18] level, [19..20] buffer, [21] offset, [22..29] six before, it, the one after.
 * [30] buffers, [31] words. deadbeef: outside the buffer. Only for a fault whose upper half is 0. */
static inline void naf_stall_fault(const struct NafRecord *o,uint32_t out[32])
{
    const uint32_t far=o->regs.far_lo;uint32_t best=0xffffffffu;
    memset(out,0,32*sizeof out[0]);
    if(o->regs.far_hi || !far)return;
    for(uint32_t s=0;s<o->segs;++s) {
        const struct NafSeg *g=&o->seg[s];const uint32_t *w=o->cmd+g->first;
        if(!g->n)continue;
        ++out[30];out[31]+=g->n;
        for(uint32_t k=0;k<g->n;++k) {
            const uint32_t next=k+1<g->n?w[k+1]:1;
            uint32_t to=0,back=0,n=0;
            if(w[k]==far) {if(!out[0]) {to=2;back=8;n=10;}++out[0];if(!next)++out[1];}
            else if(w[k]<far && far-w[k]<=(1u<<20) && !next && far-w[k]<best) {best=far-w[k];out[16]=w[k];out[17]=best;to=18;back=6;n=8;}
            if(!to)continue;
            out[to]=g->kind;out[to+1]=(uint32_t)g->at;out[to+2]=(uint32_t)(g->at>>32);out[to+3]=k;
            for(uint32_t i=0;i<n;++i)out[to+4+i]=k+i>=back && k+i-back<g->n?w[k+i-back]:0xdeadbeefu;
        }
    }
}
/* What is missing in the record, 0 nothing: bit 0 a register, 1 no unfinished job, 2 words of the job, 3 the search of the other buffers ended early
 * or could not read one, 4 the job was gone before the record was complete. The board prints -885 with it. */
static inline uint32_t naf_missing(const struct NafRecord *o)
{
    return (o->regs.bad?1u:0u)|(o->job?0u:2u)|(o->segs_lost || o->unread?4u:0u)|(o->buffers_late || o->buffers_unread?8u:0u)|(o->gone?16u:0u);
}
#endif
