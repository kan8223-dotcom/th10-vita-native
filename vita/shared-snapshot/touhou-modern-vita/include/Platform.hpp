#pragma once
#include <string>
#include <vector>
#if defined(__PSP__) || defined(__mips__) || defined(__powerpc__)
#error "This host requires the native Vita ARM platform, not PSP/Allegrex/PPU"
#endif
// Host contract implemented by the shared native ARM Vita platform.
extern "C" {
void touhou_vita_init(int argc,char** argv,const char* appid);
int touhou_vita_running();
unsigned touhou_vita_buttons();
unsigned long long touhou_vita_time_us();
void touhou_vita_sleep_us(unsigned long long);
const char* touhou_vita_base();
void touhou_vita_set_windowed(int windowed);
// Each record opens/appends/flushes/closes runtime.log, so emulator-host
// filesystem buffering cannot hide the progress of a still-running process.
void touhou_vita_log(const char* format,...) __attribute__((format(printf,1,2)));
// Lines are queued to a writer thread; flush waits until they are all in runtime.log.
void touhou_vita_log_flush();
// Optional vita-smoke.txt contains a positive simulation tick limit.
// Missing/zero leaves ordinary play unbounded; never changes simulation/input.
unsigned touhou_vita_smoke_limit();
int touhou_vita_smoke_tick(unsigned completedTicks);
// Sum of all touhou_vita_sleep_us requests (the renderer's busy-time measure).
unsigned long long touhou_vita_slept_us();
// Renderer hooks (ModernRenderer.cpp). frame_info: the stage and its frame number,
// reported every tick, for vita-shots.txt entries "S:F". stage_background_done:
// textured draws stop writing depth until the frame is presented (TH06 lesson).
void touhou_vita_frame_info(int stage,unsigned stageFrame);
void touhou_vita_stage_background_done();
}
bool touhou_vita_mkdir(const char*);
std::vector<std::string> touhou_vita_listdir(const char*);
