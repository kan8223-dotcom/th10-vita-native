#include "AudioOutput.hpp"
#include "CoreRuntime.hpp"
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#include <cstdio>
#include <cstring>
#include <algorithm>
namespace touhou::vitaaudio {
namespace { int port = -1; }
bool output_initialize() {
    if (port >= 0) return true;
    port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, 256, 44100, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) { std::fprintf(stderr,"[Vita audio] open failed: %08x\n",unsigned(port)); return false; }
    sceAudioOutSetAlcMode(SCE_AUDIO_ALC_OFF);
    int volumes[2]={SCE_AUDIO_VOLUME_0DB,SCE_AUDIO_VOLUME_0DB};
    sceAudioOutSetVolume(port,SceAudioOutChannelFlag(SCE_AUDIO_VOLUME_FLAG_L_CH|SCE_AUDIO_VOLUME_FLAG_R_CH),volumes);
    return true;
}
bool output_write(const std::int16_t* samples) {
    const int result=port<0?-1:sceAudioOutOutput(port,samples);
    if(result<0)std::fprintf(stderr,"[Vita audio] output failed: %08x\n",unsigned(result));
    return result>=0;
}
void output_shutdown() { if(port>=0){sceAudioOutOutput(port,nullptr);sceAudioOutReleasePort(port);port=-1;} }
namespace {
constexpr unsigned capacity=4096,block=256;
std::int16_t ring[capacity*2];unsigned begin=0,filled=0;
SceUID queueMutex=-1,queueThread=-1;int queueRunning=0,queueSuspended=0;
// Opt-in cushion (queue_preroll): output starts once `preroll` frames are queued and, after
// running dry, waits for that level again instead of clicking on every short block.
unsigned preroll=0,underruns=0;bool primed=false;
int queue_run(SceSize,void*){
    touhou::vitacore::bind("pcm-output",2);
    std::int16_t output[block*2];
    while(__atomic_load_n(&queueRunning,__ATOMIC_ACQUIRE)){
        std::memset(output,0,sizeof(output));
        sceKernelLockMutex(queueMutex,1,nullptr);
        if(!queueSuspended){
            if(preroll&&!primed&&filled>=preroll)primed=true;
            const unsigned count=(preroll&&!primed)?0:std::min(filled,block);for(unsigned i=0;i<count;++i){output[i*2]=ring[((begin+i)%capacity)*2];output[i*2+1]=ring[((begin+i)%capacity)*2+1];}begin=(begin+count)%capacity;filled-=count;
            if(count<block&&(!preroll||primed)){++underruns;primed=false;}   // a short or empty block went out
        }
        sceKernelUnlockMutex(queueMutex,1);
        if(!output_write(output)){__atomic_store_n(&queueRunning,0,__ATOMIC_RELEASE);return -1;}
    }return 0;
}
}
bool queue_initialize(){
    if(queueThread>=0)return __atomic_load_n(&queueRunning,__ATOMIC_ACQUIRE)!=0;
    if(!output_initialize())return false;
    queueMutex=sceKernelCreateMutex("touhou_pcm_queue",0,0,nullptr);if(queueMutex<0){output_shutdown();return false;}
    queueThread=sceKernelCreateThread("touhou_pcm_output",queue_run,0x10000100,16384,0,SCE_KERNEL_CPU_MASK_USER_2,nullptr);
    __atomic_store_n(&queueRunning,1,__ATOMIC_RELEASE);
    if(queueThread<0||sceKernelStartThread(queueThread,0,nullptr)<0){__atomic_store_n(&queueRunning,0,__ATOMIC_RELEASE);if(queueThread>=0)sceKernelDeleteThread(queueThread);sceKernelDeleteMutex(queueMutex);queueThread=queueMutex=-1;output_shutdown();return false;}
    return true;
}
bool queue_write(const std::int16_t* samples,unsigned frames){
    if(!samples||!queue_initialize())return false;
    while(frames){if(!__atomic_load_n(&queueRunning,__ATOMIC_ACQUIRE))return false;
        sceKernelLockMutex(queueMutex,1,nullptr);const unsigned count=std::min(frames,capacity-filled);
        for(unsigned i=0;i<count;++i){ring[((begin+filled+i)%capacity)*2]=samples[i*2];ring[((begin+filled+i)%capacity)*2+1]=samples[i*2+1];}filled+=count;sceKernelUnlockMutex(queueMutex,1);
        samples+=count*2;frames-=count;if(!count)sceKernelDelayThread(1000);
    }return true;
}
void queue_preroll(unsigned frames){preroll=std::min(frames,capacity-block);}
void queue_stats(unsigned* level,unsigned* dry){if(queueMutex<0){*level=0;*dry=0;return;}sceKernelLockMutex(queueMutex,1,nullptr);*level=filled;*dry=underruns;sceKernelUnlockMutex(queueMutex,1);}
void queue_pause(bool value){if(queueMutex<0)return;sceKernelLockMutex(queueMutex,1,nullptr);queueSuspended=value;sceKernelUnlockMutex(queueMutex,1);}
void queue_shutdown(){if(queueThread<0)return;__atomic_store_n(&queueRunning,0,__ATOMIC_RELEASE);sceKernelWaitThreadEnd(queueThread,nullptr,nullptr);sceKernelDeleteThread(queueThread);sceKernelDeleteMutex(queueMutex);queueThread=queueMutex=-1;filled=begin=0;queueSuspended=0;primed=false;output_shutdown();}
}
