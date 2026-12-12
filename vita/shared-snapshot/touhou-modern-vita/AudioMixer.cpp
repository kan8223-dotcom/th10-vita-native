// Native ARM PCM mixer. Retail little-endian PCM feeds a native Vita BGM port.
//
// 2026-10-13: the background music is no longer read from thbgm.dat inside the
// mixer's lock (fseek + 1 KiB fread every 5.8 ms while the game thread waited on
// the same lock for every sound effect and volume change, and a slow memory-card
// read became an audio gap). A reader thread follows the track (intro / loop
// points) into a 512 KiB ring (about 3 s) with its own file handle, outside any
// lock the mixer holds; the mixer only copies from the ring. Same bytes in the
// same order as before.
#include "AudioMixer.hpp"
#include "AudioOutput.hpp"
#include "Platform.hpp"
#include "CoreRuntime.hpp"
#include <psp2/kernel/threadmgr.h>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
#include <cstring>
namespace touhou { namespace vitaaudio { namespace {
constexpr unsigned block=256;
struct Voice {std::vector<short> samples;unsigned align=4,source_rate=44100;uint64_t cursor=0,step=65536;bool active=false,loop=false;int db=0,balance=0,left=32768,right=32768;};
Voice voices[256];
Voice bgm;
// Track parameters (under `mutex`, the mixer lock): what the game asked for.
bool music_open=false;unsigned music_id=1000,music_start=0,music_intro=0,music_total=0,music_position=0;
SceUID mutex=-1,thread=-1;bool ready=false;int running=0,suspended=0;
struct Lock {Lock(){if(ready)sceKernelLockMutex(mutex,1,nullptr);}~Lock(){if(ready)sceKernelUnlockMutex(mutex,1);}};
// The ring the reader fills (under `stream`; never held while reading the file).
namespace stream {
constexpr unsigned ringBytes=512u*1024u,piece=32u*1024u;
unsigned char ring[ringBytes];
SceUID lock=-1,reader=-1;int readerRunning=0;
unsigned generation=0,head=0,filled=0;    // filled bytes start at ring[head]
std::string path;unsigned start=0,intro=0,total=0;bool loop=false,open=false;
unsigned readAt=0;bool readEnd=false;      // next track offset to read; the track has no more bytes (no loop)
unsigned underruns=0,maxReadUs=0,reads=0;
struct Guard {Guard(){sceKernelLockMutex(lock,1,nullptr);}~Guard(){sceKernelUnlockMutex(lock,1);}};
int run(SceSize,void*){
    touhou::vitacore::bind("bgm-reader",2);
    FILE* file=nullptr;std::string filePath;unsigned char buffer[piece];
    while(__atomic_load_n(&readerRunning,__ATOMIC_ACQUIRE)){
        unsigned gen,at,n=0,fileOffset=0;std::string want;bool active,opened;
        {Guard g;gen=generation;opened=open;active=opened&&!readEnd&&filled+piece<=ringBytes;want=path;at=readAt;
         if(active){n=std::min(piece,total-at);fileOffset=start+at;}}
        if(!active||!n){if(file&&!opened){std::fclose(file);file=nullptr;filePath.clear();}sceKernelDelayThread(2000);continue;}
        if(!file||filePath!=want){if(file)std::fclose(file);file=std::fopen(want.c_str(),"rb");filePath=file?want:std::string();if(!file){sceKernelDelayThread(10000);continue;}}
        const unsigned long long t0=touhou_vita_time_us();
        size_t got=0;
        if(std::fseek(file,long(fileOffset),SEEK_SET)==0)got=std::fread(buffer,1,n,file);
        const unsigned us=unsigned(touhou_vita_time_us()-t0);
        Guard g;
        if(gen!=generation)continue;   // the game changed track or position meanwhile: drop it
        if(!got){readEnd=true;continue;}
        ++reads;if(us>maxReadUs)maxReadUs=us;
        for(size_t i=0;i<got;){const unsigned tail=(head+filled)%ringBytes;const size_t chunk=std::min<size_t>(got-i,ringBytes-tail);std::memcpy(ring+tail,buffer+i,chunk);filled+=unsigned(chunk);i+=chunk;}
        readAt+=unsigned(got);
        if(readAt>=total){if(loop)readAt=intro;else readEnd=true;}
    }
    if(file)std::fclose(file);
    return 0;
}
// Called with the mixer lock held: restart the reader at `position` of the current track.
void restart(unsigned position){Guard g;++generation;head=0;filled=0;readAt=position;readEnd=false;}
}
short sample16(const unsigned char* p){const unsigned n=unsigned(p[0])|(unsigned(p[1])<<8);return short(n>=32768?int(n)-65536:int(n));}
Voice* voice(unsigned id){return id==music_id?&bgm:id<256?&voices[id]:nullptr;}
int gain(int db){return db<=-10000?0:db>=0?32768:int(std::pow(10.0,double(db)/2000.0)*32768.0);}
void gains(Voice& v){v.left=int(int64_t(gain(v.db))*gain(v.balance>0?-v.balance:0)/32768);v.right=int(int64_t(gain(v.db))*gain(v.balance<0?v.balance:0)/32768);}
void close_music(){music_open=false;bgm.active=false;music_start=music_intro=music_total=music_position=0;{stream::Guard g;++stream::generation;stream::open=false;stream::head=stream::filled=0;}}
void mix(short* out){
    int values[block*2]={};Lock lock;
    if(music_open&&bgm.active){
        unsigned char bytes[block*4];unsigned got=0;bool ended=false;
        {stream::Guard g;
         got=std::min(stream::filled,block*4u);
         for(unsigned i=0;i<got;){const unsigned chunk=std::min(got-i,stream::ringBytes-stream::head);std::memcpy(bytes+i,stream::ring+stream::head,chunk);stream::head=(stream::head+chunk)%stream::ringBytes;stream::filled-=chunk;i+=chunk;}
         ended=got<block*4u&&stream::readEnd&&!stream::filled;
         if(got<block*4u&&!ended)++stream::underruns;}
        const unsigned frames=got/4;
        for(unsigned i=0;i<frames;++i){values[i*2]=int(sample16(bytes+i*4))*bgm.left/32768;values[i*2+1]=int(sample16(bytes+i*4+2))*bgm.right/32768;}
        // The playback cursor follows the same loop points as the reader.
        music_position+=frames*4;if(music_position>=music_total){if(bgm.loop)music_position=music_intro+(music_position-music_total);else{music_position=music_total;bgm.active=false;}}
        if(ended)bgm.active=false;
    }
    for(auto& v:voices){if(!v.active||v.samples.empty())continue;const unsigned length=v.samples.size()/2;
        for(unsigned i=0;i<block;++i){unsigned at=v.cursor>>16;if(at>=length){if(!v.loop){v.active=false;break;}v.cursor%=uint64_t(length)<<16;at=v.cursor>>16;}
            const unsigned next=at+1<length?at+1:v.loop?0:at;const unsigned frac=unsigned(v.cursor)&65535;
            for(unsigned c=0;c<2;++c){const int a=v.samples[at*2+c],b=v.samples[next*2+c];const int value=a+int(int64_t(b-a)*frac/65536);values[i*2+c]+=value*(c?v.right:v.left)/32768;}
            v.cursor+=v.step;
        }
    }
    for(unsigned i=0;i<block*2;++i)out[i]=short(std::max(-32768,std::min(32767,values[i])));
}
int run(SceSize,void*){touhou::vitacore::bind("audio-mixer",2);short output[block*2];while(__atomic_load_n(&running,__ATOMIC_ACQUIRE)){
    if(__atomic_load_n(&suspended,__ATOMIC_ACQUIRE))std::memset(output,0,sizeof(output));else mix(output);
    if(!output_write(output)){__atomic_store_n(&running,0,__ATOMIC_RELEASE);return -1;}
}return 0;}
}
bool initialize(){if(ready)return true;mutex=sceKernelCreateMutex("touhou_audio",0,0,nullptr);
    if(mutex<0)return false;
    stream::lock=sceKernelCreateMutex("touhou_bgm_ring",0,0,nullptr);if(stream::lock<0){sceKernelDeleteMutex(mutex);mutex=-1;return false;}
    if(!output_initialize()){sceKernelDeleteMutex(stream::lock);stream::lock=-1;sceKernelDeleteMutex(mutex);mutex=-1;return false;}
    __atomic_store_n(&stream::readerRunning,1,__ATOMIC_RELEASE);
    stream::reader=sceKernelCreateThread("touhou_bgm_read",stream::run,0x10000100,0x10000,0,SCE_KERNEL_CPU_MASK_USER_2,nullptr);
    if(stream::reader<0||sceKernelStartThread(stream::reader,0,nullptr)<0){__atomic_store_n(&stream::readerRunning,0,__ATOMIC_RELEASE);if(stream::reader>=0)sceKernelDeleteThread(stream::reader);stream::reader=-1;output_shutdown();sceKernelDeleteMutex(stream::lock);stream::lock=-1;sceKernelDeleteMutex(mutex);mutex=-1;return false;}
    ready=true;__atomic_store_n(&running,1,__ATOMIC_RELEASE);
    thread=sceKernelCreateThread("touhou_audio",run,0x10000100,65536,0,SCE_KERNEL_CPU_MASK_USER_2,nullptr);
    if(thread<0||sceKernelStartThread(thread,0,nullptr)<0){__atomic_store_n(&running,0,__ATOMIC_RELEASE);if(thread>=0)sceKernelDeleteThread(thread);
        __atomic_store_n(&stream::readerRunning,0,__ATOMIC_RELEASE);sceKernelWaitThreadEnd(stream::reader,nullptr,nullptr);sceKernelDeleteThread(stream::reader);stream::reader=-1;
        output_shutdown();sceKernelDeleteMutex(stream::lock);stream::lock=-1;sceKernelDeleteMutex(mutex);ready=false;return false;}return true;}
int pcm(unsigned id,unsigned channels,unsigned bits,unsigned rate,const unsigned char* bytes,unsigned size){
    if(id>=256||!bytes||!rate||(channels!=1&&channels!=2)||(bits!=8&&bits!=16)||!initialize())return -1;
    const unsigned align=channels*(bits/8);if(size%align)return -1;std::vector<short> samples(size/align*2);
    for(unsigned i=0;i<size/align;++i)for(unsigned c=0;c<2;++c){const auto* p=bytes+i*align+(channels==1?0:c*(bits/8));samples[i*2+c]=bits==16?sample16(p):short((int(*p)-128)*256);}
    Lock lock;auto& v=voices[id];v.active=false;v.samples.swap(samples);v.align=align;v.source_rate=rate;v.cursor=0;v.step=(uint64_t(rate)<<16)/44100;return 0;
}
int music(unsigned id,const char* path,unsigned start,unsigned intro,unsigned total,bool loop){if(!path||!total||intro>=total||((intro|total)&3)||!initialize())return -1;
    {Lock lock;if(music_open&&id==music_id&&start==music_start&&intro==music_intro&&total==music_total){bgm.loop=loop;stream::Guard g;stream::loop=loop;return 0;}}
    // Validate the file without holding the mixer lock (the old code opened it under the lock).
    FILE* probe=std::fopen(path,"rb");if(!probe){Lock lock;close_music();return -1;}
    std::fseek(probe,0,SEEK_END);const long length=std::ftell(probe);std::fclose(probe);
    Lock lock;
    if(length<0||uint64_t(start)+total>uint64_t(length)){close_music();return -1;}
    bgm.active=false;music_open=true;music_id=id;music_start=start;music_intro=intro;music_total=total;music_position=0;bgm.loop=loop;
    {stream::Guard g;++stream::generation;stream::path=path;stream::start=start;stream::intro=intro;stream::total=total;stream::loop=loop;stream::open=true;
     stream::head=stream::filled=0;stream::readAt=0;stream::readEnd=false;}
    return 0;
}
int position(unsigned id,unsigned bytes){Lock lock;auto* v=voice(id);if(!v)return -1;if(v==&bgm){music_position=bytes<music_total?bytes&~3u:0;if(music_open)stream::restart(music_position);}else v->cursor=uint64_t(bytes/v->align)<<16;return 0;}
int pan(unsigned id,int db){Lock lock;auto* v=voice(id);if(!v)return -1;v->balance=std::max(-10000,std::min(10000,db));gains(*v);return 0;}
int volume(unsigned id,int db){Lock lock;auto* v=voice(id);if(!v)return -1;v->db=std::max(-10000,std::min(0,db));gains(*v);return 0;}
int play(unsigned id,bool loop){Lock lock;auto* v=voice(id);if(!v)return -1;v->active=true;if(v!=&bgm)v->loop=loop;return 0;}
int stop(unsigned id){Lock lock;if(auto* v=voice(id))v->active=false;return 0;}
bool playing(unsigned id){Lock lock;const auto* v=voice(id);return v&&v->active;}
unsigned cursor(unsigned id){Lock lock;const auto* v=voice(id);return !v?0:v==&bgm?music_position:unsigned(v->cursor>>16)*v->align;}
void release(unsigned id){Lock lock;if(id==music_id)close_music();else if(id<256)voices[id]=Voice{};}
void pump(){} // Dedicated threads mix and read ahead continuously, including stage loading.
void pause(bool paused){__atomic_store_n(&suspended,paused?1:0,__ATOMIC_RELEASE);}
void logStats(){
    if(!ready)return;
    unsigned reads,maxReadUs,underruns,filled,generation;bool open;
    {stream::Guard g;reads=stream::reads;maxReadUs=stream::maxReadUs;underruns=stream::underruns;
        filled=stream::filled;generation=stream::generation;open=stream::open;}
    touhou_vita_log("[Vita audio live] bgm_reads=%u max_read_us=%u underruns=%u buffered_bytes=%u generation=%u open=%d\n",
        reads,maxReadUs,underruns,filled,generation,int(open));
}
void shutdown(){if(!ready)return;__atomic_store_n(&running,0,__ATOMIC_RELEASE);sceKernelWaitThreadEnd(thread,nullptr,nullptr);sceKernelDeleteThread(thread);
    __atomic_store_n(&stream::readerRunning,0,__ATOMIC_RELEASE);sceKernelWaitThreadEnd(stream::reader,nullptr,nullptr);sceKernelDeleteThread(stream::reader);stream::reader=-1;
    touhou_vita_log("[Vita audio] bgm reads=%u max_read_us=%u underruns=%u\n",stream::reads,stream::maxReadUs,stream::underruns);
    close_music();for(auto& v:voices)v=Voice{};output_shutdown();sceKernelDeleteMutex(stream::lock);stream::lock=-1;sceKernelDeleteMutex(mutex);ready=false;thread=mutex=-1;}
}}
