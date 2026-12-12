// Aggregate the existing display-ladder wrapper boundaries, without per-call
// logging. Callback VBlank time overlaps rendering: it must not be added to GPU
// fence wait or labeled GPU execution time.
#include "DisplayTiming.hpp"
#include "CoreRuntime.hpp"
#include "FrameBreakdown.hpp"
#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/kernel/processmgr.h>
namespace {
uint32_t vblankCalls=0,vblankUs=0,queueCalls=0,queueUs=0,sceneCalls=0,sceneUs=0;
uint32_t callbackSeen=0;
uint64_t now(){return sceKernelGetProcessTimeWide();}
void count(uint32_t& calls,uint32_t& micros,uint64_t start){__atomic_fetch_add(&calls,1u,__ATOMIC_RELAXED);__atomic_fetch_add(&micros,uint32_t(now()-start),__ATOMIC_RELAXED);}
#if defined(TH08_FRAME_BREAKDOWN) && TH08_FRAME_BREAKDOWN
SceGxmDisplayQueueCallback* originalDisplayCallback=nullptr;
unsigned queueFrames[64]{};unsigned queued=0,callbacks=0;
void measuredDisplayCallback(const void* data){
    const unsigned ticket=callbacks++;
    const unsigned frame=__atomic_load_n(&queueFrames[ticket%64],__ATOMIC_ACQUIRE);
    touhou::breakdown::lane(touhou::breakdown::Display);
    originalDisplayCallback(data);
    touhou::breakdown::boundary(touhou::breakdown::Display,frame);
}
#endif
}
#if defined(TH08_FRAME_BREAKDOWN) && TH08_FRAME_BREAKDOWN
extern "C" decltype(sceGxmInitialize) __real_sceGxmInitialize;
extern "C" int __wrap_sceGxmInitialize(const SceGxmInitializeParams* params){
    if(!params||!params->displayQueueCallback)return __real_sceGxmInitialize(params);
    auto copy=*params;originalDisplayCallback=params->displayQueueCallback;copy.displayQueueCallback=measuredDisplayCallback;
    return __real_sceGxmInitialize(&copy);
}
#endif
extern "C" decltype(sceDisplayWaitVblankStart) __real_sceDisplayWaitVblankStart;
extern "C" int __wrap_sceDisplayWaitVblankStart(){
    touhou::breakdown::Scope scope(touhou::breakdown::Vblank);
    if(!__atomic_exchange_n(&callbackSeen,1u,__ATOMIC_RELAXED))touhou::vitacore::observe("display-vblank-callback");
    const auto start=now();const int rc=__real_sceDisplayWaitVblankStart();count(vblankCalls,vblankUs,start);return rc;
}
extern "C" decltype(sceGxmDisplayQueueAddEntry) __real_sceGxmDisplayQueueAddEntry;
extern "C" int __wrap_sceGxmDisplayQueueAddEntry(SceGxmSyncObject* oldSync,SceGxmSyncObject* newSync,const void* data){
#if defined(TH08_FRAME_BREAKDOWN) && TH08_FRAME_BREAKDOWN
    __atomic_store_n(&queueFrames[queued++%64],touhou::breakdown::frameNumber()+1,__ATOMIC_RELEASE);
#endif
    touhou::breakdown::Scope scope(touhou::breakdown::DisplayQueue);
    const auto start=now();const int rc=__real_sceGxmDisplayQueueAddEntry(oldSync,newSync,data);count(queueCalls,queueUs,start);return rc;
}
extern "C" decltype(sceGxmBeginScene) __real_sceGxmBeginScene;
extern "C" int __wrap_sceGxmBeginScene(SceGxmContext* ctx,unsigned flags,const SceGxmRenderTarget* target,const SceGxmValidRegion* region,SceGxmSyncObject* vertex,SceGxmSyncObject* fragment,const SceGxmColorSurface* color,const SceGxmDepthStencilSurface* depth){
    touhou::breakdown::Scope scope(touhou::breakdown::SceneBegin);
    const auto start=now();const int rc=__real_sceGxmBeginScene(ctx,flags,target,region,vertex,fragment,color,depth);count(sceneCalls,sceneUs,start);return rc;
}
namespace touhou::vitacore {
DisplayTiming displayTiming(){return {
    __atomic_load_n(&vblankCalls,__ATOMIC_RELAXED),__atomic_load_n(&vblankUs,__ATOMIC_RELAXED),
    __atomic_load_n(&queueCalls,__ATOMIC_RELAXED),__atomic_load_n(&queueUs,__ATOMIC_RELAXED),
    __atomic_load_n(&sceneCalls,__ATOMIC_RELAXED),__atomic_load_n(&sceneUs,__ATOMIC_RELAXED)};}
}
