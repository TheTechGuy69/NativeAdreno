/* The CPU view of a BO, mapped inside the driver (call 0x4d41, NativeMetal's BO_CPU_MAP_HERE): for a process whose sandbox refuses the
 * IOConnectMapMemory64 message. {token, 0} in, {address, bytes} out. One view per BO and connection: every further lease gets the same address.
 * There is no unmap of its own; the last BoCpuUnmap (or the close) takes the view down, before the BO's pages can be freed.
 *
 * The view is made without the driver's lock (a mapping may sleep), so the call holds a lease of its own meanwhile: BoFree refuses a leased BO, and
 * the pages cannot go away under a mapping that is being made. If every other lease went meanwhile, the call takes the view down itself. */
#ifndef NATIVE_ADRENO_MAP_HERE_H
#define NATIVE_ADRENO_MAP_HERE_H
#include <stdint.h>
struct NativeAdrenoAbiMapHere {uint32_t token,reserved;};
struct NativeAdrenoAbiMapHereReply {uint64_t address,bytes;};
static_assert(sizeof(NativeAdrenoAbiMapHere)==8 && sizeof(NativeAdrenoAbiMapHereReply)==16,"NativeMetal ABI, call 0x4d41");
enum {NativeAdrenoMethodBoCpuMapHere=0x4d41};
enum NativeAdrenoMapHere : uint32_t {NAMH_OK=0,NAMH_ARGUMENT,NAMH_NO_LEASE,NAMH_NO_VIEW,NAMH_GONE};
/* Host: lock(), unlock(), hold(token) (one more lease; false when nobody holds one), let(token) (gives it back, returns the leases left),
 * Map **slot(token) (the connection's place for this view, null when there is none), Map *make(token), address(Map *), bytes(Map *),
 * drop(Map *) (gives a reference back), dropViews(token) (takes the lock itself). */
template<class Map,class Host>
uint32_t nativeAdrenoMapHere(Host &h,const NativeAdrenoAbiMapHere &q,NativeAdrenoAbiMapHereReply &r)
{
    r={};
    if(!q.token || q.reserved)return NAMH_ARGUMENT;
    h.lock();
    if(!h.hold(q.token)) {h.unlock();return NAMH_NO_LEASE;}
    Map **at=h.slot(q.token);
    const bool have=at && *at;
    if(have)r={h.address(*at),h.bytes(*at)};
    h.unlock();
    Map *made=have?nullptr:h.make(q.token),*spare=nullptr;
    uint32_t out=NAMH_OK;
    h.lock();
    if(!have) {
        at=h.slot(q.token);   /* the table may have grown (moved) meanwhile */
        if(!made || !at || !h.address(made))out=NAMH_NO_VIEW;
        else if(*at)spare=made;   /* another thread was first: one view per BO */
        else {*at=made;made=nullptr;}
        if(out)spare=made;
        else r={h.address(*at),h.bytes(*at)};
    }
    const bool last=!h.let(q.token);
    h.unlock();
    if(spare)h.drop(spare);
    if(last) {h.dropViews(q.token);out=NAMH_GONE;}
    if(out)r={};
    return out;
}
#endif
