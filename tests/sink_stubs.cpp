/* host stand-ins for the kernel-only helpers the sink test links (test only) */
#include "NativeAdrenoMemory.h"
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t,size_t,NativeAdrenoCacheOperation){return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t,bool){return kIOReturnSuccess;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *reset){if(reset)*reset=0;return kIOReturnSuccess;}
bool NativeAdrenoPagesUncached(const NativeAdrenoPhysicalSpan *,size_t){return true;}
void NativeAdrenoNotePhase(unsigned,size_t){}
extern "C" unsigned int native_pmap_user_mappings(unsigned,void **,uint64_t *,char *){return 0;}
extern "C" int proc_selfpid(void){return 1;}
extern "C" void proc_selfname(char *b,int n){if(n>0)b[0]=0;}
