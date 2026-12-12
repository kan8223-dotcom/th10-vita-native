#include "Platform.hpp"
#include "CoreRuntime.hpp"
#include "ForegroundAwake.hpp"
#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/io/fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <cstdarg>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <atomic>
#if defined(TH08_LOG_BATCH) && TH08_LOG_BATCH
#include "LogBatchBytes.hpp"
#include <chrono>
#endif
// Titles may provide a measured override. Modern engines stream the archive
// and fonts, but their simulation/texture working set exceeds newlib defaults.
// Leave room for SDL/pthread, GXM buffers and modules before newlib starts.
// A 256 MiB request prevented its per-thread reentrancy storage from initializing
// on the device; TH08/TH11 then crashed in their first malloc, before main.
extern "C" { __attribute__((weak)) unsigned int _newlib_heap_size_user=192u*1024u*1024u; }
extern "C" __attribute__((weak)) int touhou_vita_graphics_ok(){return 1;}
namespace {
char base[512]="ux0:data/touhou";
std::atomic<bool> fit{false};
unsigned smokeLimit=0;
bool smokeFinished=false;
unsigned long long sleptUs=0;
std::mutex sleptMutex;
std::string path(const char* value){if(!value||!*value)return base;return std::strchr(value,':')?value:std::string(base)+"/"+value;}
// runtime.log: each line used to be fopen/append/fflush/fclose on the game thread,
// 20-60 ms on ux0 (TH06 lesson). Lines are queued and a writer thread appends them;
// the file is still closed after every batch, so it can be read while the game runs.
std::mutex logMutex;
std::condition_variable logWake,logDrained;
std::deque<std::string> logQueue;
std::thread logWriter;
bool logStopping=false,logThreaded=false,logWriting=false;
#if defined(TH08_LOG_BATCH) && TH08_LOG_BATCH
unsigned logFlushWaiters=0;
#endif
void appendLog(const std::string* lines,size_t count){
    // TH08's retained CPU dump stopped in _lseek_r (__vita_fd_grab returned
    // NULL) from this writer's fopen/append/flush path. Use kernel file handles
    // here, not newlib's per-thread stdio/fd bookkeeping; keep asynchronous logging.
    char logPath[600];std::snprintf(logPath,sizeof(logPath),"%s/runtime.log",base);
    const SceUID fd=sceIoOpen(logPath,SCE_O_WRONLY|SCE_O_APPEND|SCE_O_CREAT,0666);
    if(fd>=0){
        bool ok=true;
        for(size_t i=0;i<count&&ok;++i){
            size_t first=0;
            while(first<lines[i].size()){
                const int n=sceIoWrite(fd,lines[i].data()+first,lines[i].size()-first);
                if(n<=0){ok=false;break;}first+=size_t(n);
            }
        }
        sceIoClose(fd);
    }
}
void logWriterLoop(){
    touhou::vitacore::bind("log-io",2);
    std::unique_lock<std::mutex> lock(logMutex);
#if defined(TH08_LOG_BATCH) && TH08_LOG_BATCH
    std::string bytes;
#endif
    for(;;){
        logWake.wait(lock,[]{return logStopping||!logQueue.empty();});
        if(logQueue.empty()&&logStopping)return;
#if defined(TH08_LOG_BATCH) && TH08_LOG_BATCH
        // Small normal latency only. Explicit flush/shutdown wakes immediately.
        if(!logStopping&&!logFlushWaiters)logWake.wait_for(lock,std::chrono::milliseconds(4),[]{return logStopping||logFlushWaiters;});
#endif
        std::deque<std::string> batch;batch.swap(logQueue);
        logWriting=true;
        lock.unlock();
#if defined(TH08_LOG_BATCH) && TH08_LOG_BATCH
        touhou::vitalog::join(batch,bytes);appendLog(&bytes,1);
#else
        std::vector<std::string> lines(batch.begin(),batch.end());appendLog(lines.data(),lines.size());
#endif
        lock.lock();
        logWriting=false;
        logDrained.notify_all();
    }
}
void stopLogWriter(){
    if(!logThreaded)return;
    {std::lock_guard<std::mutex> lock(logMutex);logStopping=true;}
    logWake.notify_one();
    if(logWriter.joinable())logWriter.join();
    logThreaded=false;
}
}
extern "C" void touhou_vita_log(const char* format,...){
    char message[4096];va_list args;va_start(args,format);
    const int count=std::vsnprintf(message,sizeof(message),format,args);va_end(args);
    if(count<=0)return;
    std::string line(message,std::min<size_t>(static_cast<size_t>(count),sizeof(message)-1));
    {
        std::lock_guard<std::mutex> lock(logMutex);
        if(logThreaded&&!logStopping){logQueue.push_back(std::move(line));logWake.notify_one();return;}
    }
    appendLog(&line,1);
}
// Waits until every queued line is in the file (errors: the process may stop next).
extern "C" void touhou_vita_log_flush(){
    std::unique_lock<std::mutex> lock(logMutex);
    if(!logThreaded)return;
#if defined(TH08_LOG_BATCH) && TH08_LOG_BATCH
    ++logFlushWaiters;
#endif
    logWake.notify_one();
    logDrained.wait(lock,[]{return logQueue.empty()&&!logWriting;});
#if defined(TH08_LOG_BATCH) && TH08_LOG_BATCH
    --logFlushWaiters;
#endif
}
extern "C" void touhou_vita_init(int,char**,const char* appid){
    mkdir("ux0:data",0777);mkdir("ux0:data/touhou",0777);
    std::snprintf(base,sizeof(base),"ux0:data/touhou/%s",appid?appid:"unknown");mkdir(base,0777);chdir(base);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    if(FILE* f=std::fopen(path("runtime.log").c_str(),"wb"))std::fclose(f);
    // Capture lower-level/library diagnostics as well. Main progress uses
    // touhou_vita_log above and does not depend on these streams being closed.
    if(std::freopen(path("runtime-stdout.log").c_str(),"wb",stdout))std::setbuf(stdout,nullptr);
    if(std::freopen(path("runtime-stderr.log").c_str(),"wb",stderr))std::setbuf(stderr,nullptr);
    smokeLimit=0;smokeFinished=false;
    if(FILE* f=std::fopen(path("vita-smoke.txt").c_str(),"rb")){std::fscanf(f,"%u",&smokeLimit);std::fclose(f);}
    touhou_vita_log("[Touhou Vita] native ARM / GXM, base=%s smoke_ticks=%u\n",base,smokeLimit);
    // Common distribution/measurement baseline explicitly selected by the user.
    // Older GPU111 measurements are retained separately, not replaced by this profile.
    int gpuMHz=222;
    if(FILE* f=std::fopen(path("vita-gpu-clock.txt").c_str(),"rb")){int requested=0;std::fscanf(f,"%d",&requested);std::fclose(f);
        if(requested==111){gpuMHz=111;touhou_vita_log("[Vita clock diagnostic] GPU111 comparison; default distribution baseline remains CPU333/GPU222\n");}}
    const int arm=scePowerSetArmClockFrequency(333),bus=scePowerSetBusClockFrequency(166),
              gpu=scePowerSetGpuClockFrequency(gpuMHz),xbar=scePowerSetGpuXbarClockFrequency(166);
    touhou_vita_log("[Touhou Vita] clocks rc arm=%d bus=%d gpu=%d xbar=%d now arm=%d bus=%d gpu=%d xbar=%d\n",arm,bus,gpu,xbar,
        scePowerGetArmClockFrequency(),scePowerGetBusClockFrequency(),scePowerGetGpuClockFrequency(),scePowerGetGpuXbarClockFrequency());
    touhou::vitacore::initialize(touhou_vita_log);
    touhou::vitacore::snapshot("before-affinity");
    touhou::vitacore::bind("game-simulation",0);
    touhou_vita_mkdir("replay");
    // From here on, lines are written by the log thread; whatever is queued at exit is written then.
    {std::lock_guard<std::mutex> lock(logMutex);logStopping=false;logThreaded=true;}
    logWriter=std::thread(logWriterLoop);
#if defined(TH08_LOG_BATCH) && TH08_LOG_BATCH
    touhou_vita_log("[Vita log] byte_preserving_batch=1 coalesce_ms=4 explicit_flush_bypasses_delay=1\n");
#endif
    std::atexit(stopLogWriter);
    touhou::foregroundawake::start();
}
extern "C" int touhou_vita_running(){
#if !defined(TH08_KEEP_AWAKE) || !TH08_KEEP_AWAKE
    sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
#endif
    return touhou_vita_graphics_ok();
}
extern "C" unsigned touhou_vita_buttons(){
    SceCtrlData data{};if(sceCtrlPeekBufferPositive(0,&data,1)<=0)return 0;
    const auto b=data.buttons;unsigned result=0;
    if(b&SCE_CTRL_CROSS)result|=1;if(b&SCE_CTRL_CIRCLE)result|=2;
    // PSP ports' layout: Cross shot/OK, Circle bomb, Square/L/R focus, Triangle skip, Start pause.
    if(b&(SCE_CTRL_SQUARE|SCE_CTRL_RTRIGGER|SCE_CTRL_LTRIGGER))result|=4;if(b&SCE_CTRL_START)result|=8;
    if((b&SCE_CTRL_UP)||data.ly<64)result|=16;if((b&SCE_CTRL_DOWN)||data.ly>192)result|=32;
    if((b&SCE_CTRL_LEFT)||data.lx<64)result|=64;if((b&SCE_CTRL_RIGHT)||data.lx>192)result|=128;
    if(b&SCE_CTRL_TRIANGLE)result|=256;return result;
}
extern "C" unsigned long long touhou_vita_time_us(){return sceKernelGetProcessTimeWide();}
extern "C" void touhou_vita_sleep_us(unsigned long long duration){{std::lock_guard<std::mutex> l(sleptMutex);sleptUs+=duration;}while(duration){const auto part=static_cast<unsigned>(std::min(duration,1000000ULL));sceKernelDelayThread(part);duration-=part;}}
// Total requested sleep (the renderer subtracts it from present-to-present time: the busy time).
extern "C" unsigned long long touhou_vita_slept_us(){std::lock_guard<std::mutex> l(sleptMutex);return sleptUs;}
extern "C" const char* touhou_vita_base(){return base;}
extern "C" void touhou_vita_set_windowed(int value){const bool next=value!=0;if(next!=fit)touhou_vita_log("[Vita display] %s\n",next?"4:3 fit":"full stretch");fit=next;}
extern "C" int touhou_vita_windowed(){return fit?1:0;}
extern "C" unsigned touhou_vita_smoke_limit(){return smokeLimit;}
extern "C" int touhou_vita_smoke_tick(unsigned tick){
    if(!smokeLimit||tick<smokeLimit)return 1;
    if(!smokeFinished){smokeFinished=true;touhou_vita_log("[Vita smoke] limit reached ticks=%u\n",tick);}
    return 0;
}
bool touhou_vita_mkdir(const char* value){const auto full=path(value);return mkdir(full.c_str(),0777)==0||errno==EEXIST;}
std::vector<std::string> touhou_vita_listdir(const char* value){std::vector<std::string> out;const auto full=path(value);if(auto* dir=opendir(full.c_str())){while(auto* entry=readdir(dir))if(std::strcmp(entry->d_name,".")&&std::strcmp(entry->d_name,".."))out.emplace_back(entry->d_name);closedir(dir);}return out;}
