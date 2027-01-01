/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_SHADER_LOG_H
#define NATIVE_ADRENO_SHADER_LOG_H
/* g9a (UniXNU amethyst PLAN-gpu-G9.md 15): which shaders NativeMetal had to compile on the phone. Call 0x4d42, one row per compiled shader: a number
 * made from its cache key, the time, the size, the status; the process name comes from the connection. Shaders from a cache are only counted. No shader
 * text, no function or file name. Kinds 3 and 4: a pipeline or a texture that it refused: value, why and where (NMV2RefusalNote.h there), a row as well.
 * Kinds 5 and 6 (g9a-nm-fix-2, NMV2Picture.h there): "is switch number hash on?" (kept = yes, refused = no) and a row about how a video was drawn. They have
 * their own switch, nsl_pictures, and work with the shader rows off; picture rows are no shaders and count in no total.
 * Fixed ring, no allocation, no lock, nothing waits: a writer takes the next place and the oldest row is overwritten; if another writer still has that
 * place, the row is given up. The one reader (the board, once a second) reads only places handed out before its last look, so each row was either
 * complete by then or counts as lost, exactly once. Without nsl_setup every call is refused. Host test: tests/test_shader_log.cpp. */
#include <stdint.h>
#include <string.h>
enum : uint32_t {NativeAdrenoMethodShaderNote=0x4d42,NSL_ROWS=512,NSL_MISS=1,NSL_HITS=2,NSL_PIPELINE=3,NSL_TEXTURE=4,NSL_ASK=5,NSL_TOLD=6,NSL_PICTURE=0x57000000u,NSL_REFUSED=0x80000000u};
enum NativeAdrenoShaderNoteResult : uint32_t {NSL_OK=0,NSL_OFF,NSL_ARGUMENT};
struct NativeAdrenoAbiShaderNote {uint32_t kind,hash,us,bytes,status,hits;};   /* hits: since this process's last note. Refused: hash the value, us why, bytes where */
static_assert(sizeof(NativeAdrenoAbiShaderNote)==24,"NativeMetal ABI, call 0x4d42");
struct NativeAdrenoShaderRow {char name[16]; uint32_t hash,us,bytes,status;};   /* status: NSL_REFUSED + kind, or NSL_PICTURE + 24 bits, when it is not a compiled shader */
static_assert(sizeof(NativeAdrenoShaderRow)==32,"four words");
struct NativeAdrenoShaderTotals {uint64_t misses,us,hits,lost,refused;};
struct NativeAdrenoShaderLog {
    uint32_t on,pictures;                             /* pictures: the switches for videos, as bits; 0 = nobody asks or tells */
    uint64_t head,misses,us,hits,refused;
    struct {uint64_t stamp,word[4];} row[NSL_ROWS];   /* stamp: 2n+1 while row n is written, 2n+2 when it is complete */
    uint64_t next,ready,lost;                         /* the reader's own */
};
static inline void nsl_setup(NativeAdrenoShaderLog *l) {__atomic_store_n(&l->on,1u,__ATOMIC_RELEASE);}
static inline void nsl_pictures(NativeAdrenoShaderLog *l,uint32_t switches) {__atomic_store_n(&l->pictures,switches,__ATOMIC_RELEASE);}
/* Whether a row is about a video. A compiled shader's status is a small number or a negative one without its top bit: never 0x57 on top. */
static inline bool nsl_picture(const NativeAdrenoShaderRow &r) {return (r.status&0xff000000u)==NSL_PICTURE;}
static inline uint32_t nsl_note(NativeAdrenoShaderLog *l,const char *name,const void *input,uint64_t size)
{
    const uint32_t on=__atomic_load_n(&l->on,__ATOMIC_ACQUIRE),pictures=__atomic_load_n(&l->pictures,__ATOMIC_ACQUIRE);
    if(!on && !pictures)return NSL_OFF;
    NativeAdrenoAbiShaderNote q;
    if(!input || size!=sizeof q)return NSL_ARGUMENT;
    memcpy(&q,input,sizeof q);
    if(q.kind==NSL_ASK)return q.hash<32 && (pictures>>q.hash&1)?NSL_OK:NSL_OFF;
    const bool told=q.kind==NSL_TOLD;
    if(!(told?pictures:on))return NSL_OFF;
    if(!told && (q.kind<NSL_MISS || q.kind>NSL_TEXTURE))return NSL_ARGUMENT;
    if(!told)__atomic_fetch_add(&l->hits,q.hits,__ATOMIC_RELAXED);
    if(q.kind==NSL_HITS)return NSL_OK;
    const bool refused=q.kind!=NSL_MISS;
    if(refused && !told)__atomic_fetch_add(&l->refused,1u,__ATOMIC_RELAXED);
    else if(!told) {
        __atomic_fetch_add(&l->misses,1u,__ATOMIC_RELAXED);
        __atomic_fetch_add(&l->us,q.us,__ATOMIC_RELAXED);
    }
    NativeAdrenoShaderRow r={};
    for(unsigned i=0;name && i<sizeof r.name-1 && name[i];++i)r.name[i]=name[i];
    r.hash=q.hash;r.us=q.us;r.bytes=q.bytes;r.status=told?NSL_PICTURE|(q.status&0xffffffu):refused?NSL_REFUSED|q.kind:q.status&~NSL_REFUSED;
    uint64_t word[4];
    memcpy(word,&r,sizeof word);
    const uint64_t n=__atomic_fetch_add(&l->head,1u,__ATOMIC_RELAXED),busy=2*n+1;
    auto &at=l->row[n%NSL_ROWS];
    uint64_t was=__atomic_load_n(&at.stamp,__ATOMIC_RELAXED);
    if((was&1) || was>busy || !__atomic_compare_exchange_n(&at.stamp,&was,busy,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return NSL_OK;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for(unsigned i=0;i<4;++i)__atomic_store_n(&at.word[i],word[i],__ATOMIC_RELAXED);
    __atomic_store_n(&at.stamp,busy+1,__ATOMIC_RELEASE);
    return NSL_OK;
}
/* Once a second, one thread: up to `most` rows, oldest first; returns how many. */
static inline unsigned nsl_read(NativeAdrenoShaderLog *l,NativeAdrenoShaderRow *out,unsigned most,NativeAdrenoShaderTotals *t)
{
    const uint64_t head=__atomic_load_n(&l->head,__ATOMIC_ACQUIRE),limit=l->ready;
    unsigned n=0;
    l->ready=head;
    if(head-l->next>NSL_ROWS) {l->lost+=head-NSL_ROWS-l->next;l->next=head-NSL_ROWS;}
    for(;l->next<limit && n<most;++l->next) {
        auto &at=l->row[l->next%NSL_ROWS];
        const uint64_t want=2*l->next+2;
        uint64_t word[4];
        const uint64_t before=__atomic_load_n(&at.stamp,__ATOMIC_ACQUIRE);
        for(unsigned i=0;i<4;++i)word[i]=__atomic_load_n(&at.word[i],__ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if(before!=want || __atomic_load_n(&at.stamp,__ATOMIC_RELAXED)!=want) {++l->lost;continue;}
        memcpy(&out[n++],word,sizeof word);
    }
    t->misses=__atomic_load_n(&l->misses,__ATOMIC_RELAXED);t->us=__atomic_load_n(&l->us,__ATOMIC_RELAXED);
    t->hits=__atomic_load_n(&l->hits,__ATOMIC_RELAXED);t->lost=l->lost;t->refused=__atomic_load_n(&l->refused,__ATOMIC_RELAXED);
    return n;
}
#endif
