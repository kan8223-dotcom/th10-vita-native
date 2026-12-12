#include "Startup.hpp"
#include "../th10_web/cpp/platform/Application.hpp"
#include "../native/RawStateTrace.hpp"
#include "Platform.hpp"
#include "Renderer.hpp"
#include "AudioOutput.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cmath>
#include <algorithm>
using namespace th10;using namespace th10::browser;
static bool raw_trace_enabled=false;
static double trace_elapsed=0;
static unsigned tick_now;
extern "C" {
FileSystem* files_create();void files_destroy(FileSystem*);u32 files_attach(FileSystem*,const char*);
Input* input_create();void input_destroy(Input*);GameState* game_state_create(Input*,u32);void game_state_destroy(GameState*);
GraphicsDevice* graphics_create(const GraphicsPresentation*,u32);void graphics_destroy(GraphicsDevice*);
AnimationEngine* animation_engine_create(FileSystem*,GraphicsDevice*,Rng*,Rng*,float*);void animation_engine_destroy(AnimationEngine*);
Fonts* fonts_create(GraphicsDevice*,Rng*,u32);void fonts_destroy(Fonts*);Audio* audio_create(FileSystem*);void audio_destroy(Audio*);
ScreenEffects* effects_create(AnimationEngine*,const u32*,const u32*);void effects_destroy(ScreenEffects*);
Application* application_create(FileSystem*,Input*,GameState*,AnimationEngine*,Fonts*,Audio*,ScreenEffects*);void application_destroy(Application*);
void sdl_files_root(u32);void sdl_audio_pump();void sdl_audio_shutdown();void sdl_fonts_shutdown();
unsigned long long touhou_vita_producer_wait_us();unsigned touhou_vita_render_draw_us();
unsigned th10_vita_audio_slice();void th10_vita_audio_clock(unsigned long long*,unsigned*,unsigned*);void th10_vita_audio_counters(unsigned*,unsigned*,unsigned*);
double monotonic(){return raw_trace_enabled?trace_elapsed:double(touhou_vita_time_us())*1e-6;}
i32 current_timestamp(){return raw_trace_enabled?1190000000:i32(std::time(nullptr));}
void local_date(i32 stamp,void* out){const std::time_t value=stamp;std::tm t{};gmtime_r(&value,&t);const i32 fields[9]{t.tm_sec,t.tm_min,t.tm_hour,t.tm_mday,t.tm_mon,t.tm_year,t.tm_wday,t.tm_yday,0};std::memcpy(out,fields,sizeof(fields));}
void th10_note_file(const char* name,u32 bytes){touhou_vita_log("TH10 load %s %u at_ms=%u\n",name,bytes,unsigned(touhou_vita_time_us()/1000));}
void th10_note_alloc(u32 bytes,const void* p){if(!p)touhou_vita_log("TH10 allocation FAILED %u\n",bytes);}
}
extern "C" unsigned th10_current_tick(){return tick_now;}
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
// Two-lane work for the game core (BulletFrame.cpp): lane 0 on the game thread, lane 1 on a thread
// kept on core 2 (audio's core, mostly idle), with the game thread's floating-point controls.
#include "CoreRuntime.hpp"
#include <psp2/kernel/threadmgr.h>
#include <thread>
namespace {unsigned pair_controls=0;bool pair_one=false;}
extern "C" { extern unsigned th10_lane2_quota; }
namespace {SceUID pair_go[2]={-1,-1},pair_done=-1;void(*pair_fn)(void*,unsigned)=nullptr;void* pair_context=nullptr;bool pair_ok=false;unsigned pair_runs=0,pair_running=0;unsigned long long pair_lane1_us=0,pair_lane2_us=0;
// Lane 1 lives on core 2 (audio's core, mostly idle). Lane 2 is on core 1, the renderer's: it is
// only used for the bullet stream, sleeps when it has nothing to take, and runs just above the
// renderer so its short burst comes before the bullets draw.
int pair_worker(SceSize,void* argument){
    const unsigned lane=*static_cast<unsigned*>(argument);
    touhou::vitacore::bind(lane==1?"th10-pair-lane":"th10-pair-lane2",lane==1?2:1);touhou::vitacore::inheritMathControls(pair_controls);
    for(;;){sceKernelWaitSema(pair_go[lane-1],1,nullptr);const unsigned long long a=touhou_vita_time_us();pair_fn(pair_context,lane);(lane==1?pair_lane1_us:pair_lane2_us)+=touhou_vita_time_us()-a;sceKernelSignalSema(pair_done,1);}
    return 0;
}}
extern "C" { extern unsigned th10_merge_blend; }   // BulletFrame.cpp
extern "C" { extern unsigned th10_cancel_keep,th10_cancel_stride,th10_cancel_cap; }   // AnmManager.cpp
extern "C" { extern unsigned th10_fill_budget,th10_fill_stride; }   // SpriteRuns.cpp
extern "C" { extern unsigned th10_skip_stage_objects; }   // StageRenderer.cpp
extern "C" { extern unsigned th10_item_thin; }   // ItemDraw.cpp
extern "C" { extern unsigned th10_model_batch; }   // AnmRenderer.cpp
static bool pair_ready(){
    if(pair_done<0){pair_go[0]=sceKernelCreateSema("th10_pair_go1",0,0,1,nullptr);pair_go[1]=sceKernelCreateSema("th10_pair_go2",0,0,1,nullptr);pair_done=sceKernelCreateSema("th10_pair_done",0,0,2,nullptr);
        pair_ok=pair_go[0]>=0&&pair_go[1]>=0&&pair_done>=0;pair_controls=touhou::vitacore::mathControls();
        static unsigned lanes[2]={1,2};
        for(unsigned i=0;pair_ok&&i<2;++i){const SceUID id=sceKernelCreateThread(i?"th10_pair_lane2":"th10_pair_lane1",pair_worker,i?0x100000f0:0x10000100,0x10000,0,i?SCE_KERNEL_CPU_MASK_USER_1:SCE_KERNEL_CPU_MASK_USER_2,nullptr);
            pair_ok=id>=0&&sceKernelStartThread(id,sizeof(unsigned),&lanes[i])>=0;}
        if(FILE* f=std::fopen("vita-one-helper.txt","rb")){std::fclose(f);pair_one=true;}
        // On the Vita a mass cancellation shows the first 32 effects of a tick and then one in 8 (AnmManager.cpp);
        // vita-cancel-thin.txt holding "0 0" shows them all, as the original does.
        th10_cancel_keep=32;th10_cancel_stride=8;
        if(FILE* f=std::fopen("vita-cancel-thin.txt","rb")){unsigned keep=0,stride=0;unsigned cap=160;const int got=std::fscanf(f,"%u %u %u",&keep,&stride,&cap);if(got>=2){th10_cancel_keep=keep;th10_cancel_stride=stride;if(got==3)th10_cancel_cap=cap;}std::fclose(f);}
        touhou_vita_log("TH10 cancellation effects keep=%u stride=%u (stride 0: all)\n",th10_cancel_keep,th10_cancel_stride);
        // On the Vita a list of additive sprites past 700,000 pixels draws one in 4 of the rest (SpriteRuns.cpp);
        // vita-fill-budget.txt holding "0 1" draws them all, as the original does.
        th10_fill_budget=700000;th10_fill_stride=4;
        if(FILE* f=std::fopen("vita-fill-budget.txt","rb")){unsigned budget=0,stride=0;if(std::fscanf(f,"%u %u",&budget,&stride)==2){th10_fill_budget=budget;th10_fill_stride=stride;}std::fclose(f);}
        touhou_vita_log("TH10 additive fill budget=%u stride=%u (0: none)\n",th10_fill_budget,th10_fill_stride);
        // Past 400 small faith items alive every second one is drawn, past 1,000 every third (ItemDraw.cpp); vita-item-thin.txt holding 0 draws them all.
        th10_item_thin=400;if(FILE* f=std::fopen("vita-item-thin.txt","rb")){unsigned n=0;if(std::fscanf(f,"%u",&n)==1)th10_item_thin=n;std::fclose(f);}
        touhou_vita_log("TH10 item thin=%u\n",th10_item_thin);
        ::th10_model_batch=1;if(FILE* f=std::fopen("vita-no-model-batch.txt","rb")){std::fclose(f);::th10_model_batch=0;}
        touhou_vita_log("TH10 model batch=%u\n",::th10_model_batch);
        if(FILE* f=std::fopen("vita-skip-stage-objects.txt","rb")){std::fclose(f);th10_skip_stage_objects=1;touhou_vita_log("TH10 DIAGNOSTIC stage objects not drawn (picture is wrong)\n");}
        if(FILE* f=std::fopen("vita-merge-blend.txt","rb")){std::fclose(f);th10_merge_blend=1;touhou_vita_log("TH10 DIAGNOSTIC bullet runs ignore the blend mode (picture is wrong)\n");}
        if(FILE* f=std::fopen("vita-lane2-quota.txt","rb")){unsigned n=0;if(std::fscanf(f,"%u",&n)==1&&n<=2000)th10_lane2_quota=n;std::fclose(f);}
        touhou_vita_log("TH10 pair lanes ready=%d lane2_quota=%u\n",int(pair_ok),th10_lane2_quota);}
    return pair_ok;
}
extern "C" { int th10_draw_hint=1; }
extern "C" { extern unsigned th10_text_pending;void th10_text_flush(); }   // Fonts.cpp: a text resample the helper threads are still on
extern "C" void th10_pair_start_n(void(*fn)(void*,unsigned),void* context,unsigned helpers){
    if(th10_text_pending)th10_text_flush();
    if(!pair_ready()){pair_running=0;return;}   // without the threads the caller's own lane does all the work
    pair_fn=fn;pair_context=context;++pair_runs;pair_running=helpers>2?2:helpers;if(pair_one&&pair_running>1)pair_running=1;for(unsigned i=0;i<pair_running;++i)sceKernelSignalSema(pair_go[i],1);
}
extern "C" void th10_pair_start(void(*fn)(void*,unsigned),void* context){th10_pair_start_n(fn,context,1);}
extern "C" void th10_pair_wait(){for(;pair_running;--pair_running)sceKernelWaitSema(pair_done,1,nullptr);}
// A helper with nothing to take sleeps: lane 1 now stays with the bullet stream until the draw, on the audio threads' core.
extern "C" void th10_pair_idle(unsigned lane){sceKernelDelayThread(lane==2?150:60);}
extern "C" void th10_pair_run(void(*fn)(void*,unsigned),void* context){
    if(!pair_ready()){fn(context,0);fn(context,1);return;}
    th10_pair_start(fn,context);fn(context,0);th10_pair_wait();
}
#endif
#ifdef TH10_CHAIN_TIMING
// Diagnostic build only: CPU time per update/draw callback of the game's chain, per log window.
#include "../native/CallbackNames.inc"
namespace {unsigned chain_us[2][128],tick_chain_us[2][128],slow_ticks_logged=0;}
static void chain_tick(unsigned tick,unsigned own_us){   // one line for a tick whose game side took over 16 ms
    if(own_us>16000&&slow_ticks_logged<4000){++slow_ticks_logged;char line[256];int at=0;unsigned inside=0;for(int d=0;d<2;d++)for(int t=0;t<128;t++)inside+=tick_chain_us[d][t];
        for(int k=0;k<5;k++){unsigned best=0;int bd=0,bt=0;for(int d=0;d<2;d++)for(int t=0;t<128;t++)if(tick_chain_us[d][t]>best){best=tick_chain_us[d][t];bd=d;bt=t;}
            if(!best)break;at+=std::snprintf(line+at,sizeof(line)-at," %s%s=%.2f",bd?"draw:":"",bt<int(sizeof(callback_names)/sizeof(*callback_names))?callback_names[bt]:"?",best/1000.0);tick_chain_us[bd][bt]=0;}
        touhou_vita_log("TH10 slow tick=%u game_ms=%.2f outside_chain_ms=%.2f:%s\n",tick,own_us/1000.0,own_us>inside?(own_us-inside)/1000.0:0.0,line);}
    std::memset(tick_chain_us,0,sizeof(tick_chain_us));
}
// Draw calls of each draw callback, logged for ticks with many (which part of a frame issues them).
namespace {unsigned draws_at_begin=0,tick_draws[128];}
extern "C" th10::u32 th10_chain_begin(bool drawing,th10::u32){if(drawing)if(auto* r=touhou::sdl::current())draws_at_begin=r->frame_draws;return th10::u32(touhou_vita_time_us());}
extern "C" void th10_chain_end(bool drawing,th10::u32 token,th10::u32 started){if(token<128){const th10::u32 us=th10::u32(touhou_vita_time_us())-started;chain_us[drawing?1:0][token]+=us;tick_chain_us[drawing?1:0][token]+=us;
    if(drawing)if(auto* r=touhou::sdl::current())tick_draws[token]+=r->frame_draws-draws_at_begin;}}
static void draws_tick(unsigned tick){
    unsigned total=0;for(unsigned v:tick_draws)total+=v;static unsigned logged=0;
    if(total>=130&&(tick>=34900||logged<20)&&logged<400){++logged;char line[400];int at=0;
        for(unsigned t=0;t<128&&at<360;++t)if(tick_draws[t]*12>total)at+=std::snprintf(line+at,sizeof(line)-at," %s=%u",t<sizeof(callback_names)/sizeof(*callback_names)?callback_names[t]:"?",tick_draws[t]);
        touhou_vita_log("TH10 draws tick=%u total=%u:%s\n",tick,total,line);}
    std::memset(tick_draws,0,sizeof(tick_draws));}
namespace {unsigned range_chain_us[2][128],range_ticks=0,range_over=0,range_max=0;unsigned long long range_game_us=0;}
namespace {unsigned heavy_chain_us[2][128],heavy_ticks=0;unsigned long long heavy_game_us=0;}
extern "C" { unsigned th10_draw_ceiling=0,th10_touch_test=0; }
extern "C" { extern unsigned th10_draw_phase[4]; unsigned long long th10_chain_clock(){return touhou_vita_time_us();} }
extern "C" { extern unsigned th10_update_phase[4]; }
namespace {unsigned long long heavy_lane1_us=0,lane1_before=0,heavy_lane2_us=0,lane2_before=0;}
namespace {unsigned long long heavy_phase[8];unsigned worst_us=0,worst_phase[8],worst_tick=0,worst_chain[2][128];}   // ticks over 16 ms inside the range: every callback
extern "C" { extern unsigned th10_pair_stats[4],th10_frame_stats[4]; }
#ifdef TH10_PHASE_PROBE
extern "C" { extern unsigned long long th10_phase_us[8]; unsigned long long th10_probe_clock(){return touhou_vita_time_us();} }
#endif
// Per stage: every callback over the ticks whose game side took over 16 ms, printed when the stage changes.
static void chain_stage_print(int stage){
    if(range_ticks){
        touhou_vita_log("TH10 stage %d: ticks=%u game_avg_ms=%.2f game_max_ms=%.2f over16=%u\n",stage,range_ticks,range_game_us/1000.0/range_ticks,range_max/1000.0,range_over);
        if(heavy_ticks){unsigned long long inside=0,part[2]={0,0};for(int d=0;d<2;d++)for(int t=0;t<128;t++){inside+=heavy_chain_us[d][t];part[d]+=heavy_chain_us[d][t];}
            touhou_vita_log("TH10 heavy stage=%d ticks=%u game_avg_ms=%.2f update_ms=%.2f draw_ms=%.2f outside_chain_ms=%.2f\n",stage,heavy_ticks,heavy_game_us/1000.0/heavy_ticks,part[0]/1000.0/heavy_ticks,part[1]/1000.0/heavy_ticks,(heavy_game_us-inside)/1000.0/heavy_ticks);
            touhou_vita_log("TH10 heavy bullet draw: finish_ms=%.2f emit_ms=%.2f bullets=%.0f runs=%.1f per tick\n",heavy_phase[0]/1000.0/heavy_ticks,heavy_phase[1]/1000.0/heavy_ticks,double(heavy_phase[3])/heavy_ticks,double(heavy_phase[2])/heavy_ticks);
            touhou_vita_log("TH10 heavy second thread busy_ms=%.2f third_ms=%.2f per tick\n",heavy_lane1_us/1000.0/heavy_ticks,heavy_lane2_us/1000.0/heavy_ticks);
            touhou_vita_log("TH10 heavy bullet update: lanes_ms=%.2f deferred=%.0f per tick\n",heavy_phase[4]/1000.0/heavy_ticks,double(heavy_phase[5])/heavy_ticks);
            for(int k=0;k<16;k++){unsigned best=0;int bd=0,bt=0;for(int d=0;d<2;d++)for(int t=0;t<128;t++)if(heavy_chain_us[d][t]>best){best=heavy_chain_us[d][t];bd=d;bt=t;}
                if(best<heavy_ticks*20u)break;touhou_vita_log("TH10 heavy item %s%s=%.2f\n",bd?"draw:":"",bt<int(sizeof(callback_names)/sizeof(*callback_names))?callback_names[bt]:"?",best/1000.0/heavy_ticks);heavy_chain_us[bd][bt]=0;}}
    }
    std::memset(heavy_chain_us,0,sizeof(heavy_chain_us));std::memset(heavy_phase,0,sizeof(heavy_phase));heavy_ticks=0;heavy_game_us=0;heavy_lane1_us=heavy_lane2_us=0;
    range_ticks=range_over=range_max=0;range_game_us=0;
}
static void chain_range(unsigned tick_number,unsigned own_us,int stage,bool last){
    static int current=-1;
    if(stage!=current||last){chain_stage_print(current);current=stage;}
    if(own_us<200000){   // loads are not ticks
        ++range_ticks;range_game_us+=own_us;if(own_us>range_max)range_max=own_us;
        if(own_us>18000&&stage>=5){static unsigned logged=0;if(logged<1500){++logged;   // one line a heavy tick: what the bullet lanes did
            touhou_vita_log("TH10 heavy tick=%u stage=%d game_ms=%.1f bullet draw finish_ms=%.2f emit_ms=%.2f runs=%u bullets=%u | update lanes_ms=%.2f deferred=%u | lane1_ms=%.2f lane2_ms=%.2f quota=%u\n",tick_number,stage,own_us/1000.0,
                th10_draw_phase[0]/1000.0,th10_draw_phase[1]/1000.0,th10_draw_phase[2],th10_draw_phase[3],th10_update_phase[0]/1000.0,th10_update_phase[1],(pair_lane1_us-lane1_before)/1000.0,(pair_lane2_us-lane2_before)/1000.0,th10_lane2_quota);}}
        if(own_us>16000){++range_over;++heavy_ticks;heavy_game_us+=own_us;for(int d=0;d<2;d++)for(int t=0;t<128;t++)heavy_chain_us[d][t]+=tick_chain_us[d][t];
            for(int k=0;k<4;k++){heavy_phase[k]+=th10_draw_phase[k];heavy_phase[4+k]+=th10_update_phase[k];}
            heavy_lane1_us+=pair_lane1_us-lane1_before;heavy_lane2_us+=pair_lane2_us-lane2_before;}
    }
    lane1_before=pair_lane1_us;lane2_before=pair_lane2_us;
    std::memset(th10_draw_phase,0,sizeof(th10_draw_phase));std::memset(th10_update_phase,0,sizeof(th10_update_phase));
}
static void chain_report(unsigned frames){
    char line[512];int at=0;
    for(int k=0;k<10;k++){unsigned best=0;int bd=0,bt=0;for(int d=0;d<2;d++)for(int t=0;t<128;t++)if(chain_us[d][t]>best){best=chain_us[d][t];bd=d;bt=t;}
        if(!best||!frames)break;at+=std::snprintf(line+at,sizeof(line)-at," %s%s=%.2f",bd?"draw:":"",bt<int(sizeof(callback_names)/sizeof(*callback_names))?callback_names[bt]:"?",best/1000.0/frames);chain_us[bd][bt]=0;}
    std::memset(chain_us,0,sizeof(chain_us));if(at)touhou_vita_log("TH10 chain ms/tick:%s\n",line);
}
#endif
// Replay verification aids (2026-10-13). All inert unless noted.
namespace replay_aids {
// The game thread runs with the IEEE default FPSCR (round to nearest, no
// flush-to-zero, no default NaN), the semantics of the PC (x86 SSE) build the
// replays are checked with and of the original's x87. The start value is logged.
void fpu_ieee(){
    unsigned before=0,after=0;
#if defined(__arm__)
    asm volatile("vmrs %0, fpscr":"=r"(before));
    const unsigned want=before&~((3u<<22)|(1u<<24)|(1u<<25));
    if(want!=before)asm volatile("vmsr fpscr, %0"::"r"(want):"memory");
    asm volatile("vmrs %0, fpscr":"=r"(after));
#endif
    touhou_vita_log("TH10 FPSCR start=0x%08x now=0x%08x\n",before,after);
}
// Optional replay-input.txt next to the data: the PC harness key script
// (native/main.cpp --input): "<tick> <KeyboardMap code> <ticks>", e.g.
// "700 KeyZ 4". The pad still applies on top of it.
struct Key {const char* code;const char* sdl;u32 scan,vk;bool hosted=false;};
#include "../portable/input/KeyboardMap.inc"
struct Press {u32 begin,end,scan,vk;};
std::vector<Press> load(){
    std::vector<Press> out;FILE* f=std::fopen("replay-input.txt","r");if(!f)return out;char line[256];
    while(std::fgets(line,sizeof(line),f)){if(line[0]=='#'||line[0]=='\n'||line[0]=='\r')continue;unsigned tick=0,len=1;char name[64]{};
        if(std::sscanf(line,"%u %63s %u",&tick,name,&len)<2)continue;const Key* k=nullptr;for(const auto& e:keyboard_map)if(!std::strcmp(e.code,name))k=&e;
        if(!k){touhou_vita_log("TH10 replay-input: unknown key %s\n",name);continue;}out.push_back({tick,tick+len,k->scan,k->vk});}
    std::fclose(f);touhou_vita_log("TH10 replay-input.txt: %u presses\n",unsigned(out.size()));return out;
}
void apply(const std::vector<Press>& presses,InputSnapshot& s,u32 tick){
    for(const auto& p:presses)if(tick>=p.begin&&tick<p.end){s.scan_keys[p.scan]=128;s.virtual_keys[p.vk]=128;if(p.vk>=160&&p.vk<=165)s.virtual_keys[16+(p.vk-160)/2]=128;}
}
// Replay check: a stage start (replay or not) resets the RNG call counter; in a
// replay it then restores the stage's recorded seed/score/power/lives. The live
// values on the tick before must already equal them when playback is in sync.
struct Check {int screen=-1,stage=-1,score=0,power=0,lives=0;unsigned seed=0,calls=0;bool started=false;};
void check(Check& prev,int screen,const GameState& state,const Rng& random,unsigned tick){
    const auto& g=state.game;Check now{screen,g.stage,g.score,int(g.power),g.lives,random.seed,random.calls,prev.started&&screen==7};
    if(prev.screen==7&&now.screen==7&&now.calls<prev.calls){
        if(!prev.started)touhou_vita_log("TH10 replay-check first-stage tick=%u stage=%d seed=%u score=%d power=%d lives=%d\n",tick,now.stage,now.seed,now.score,now.power,now.lives);
        else touhou_vita_log("TH10 replay-check restore tick=%u stage=%d live seed=%u score=%d power=%d lives=%d | start seed=%u score=%d power=%d lives=%d%s\n",
            tick,now.stage,prev.seed,prev.score,prev.power,prev.lives,now.seed,now.score,now.power,now.lives,
            prev.seed==now.seed&&prev.score==now.score&&prev.power==now.power&&prev.lives==now.lives?"":" MISMATCH");
        now.started=true;
    }
    if(prev.screen==7&&now.screen!=7)
        touhou_vita_log("TH10 replay-check end tick=%u stage=%d score=%d power=%d lives=%d seed=%u\n",tick-1,prev.stage,prev.score,prev.power,prev.lives,prev.seed);
    prev=now;
}
}
static void trace_input(const char* when,unsigned frame,unsigned buttons,const Application& app,const Input& input,const GameState& state){
    const auto* title=app.title;const auto* menu=title?title->value:nullptr;const auto& keys=input.player_profiles[0].input;
    touhou_vita_log("TH10 input %s frame=%u pad=0x%03x raw=0x%04x pressed=0x%04x repeat=0x%04x app=%d loading=%d menu=%d phase=%d elapsed=%d selected=%d count=%d windowed=%d\n",when,frame,buttons,keys.raw,keys.raw_pressed,keys.raw_repeat,app.value.screen,title?int(title->loading):-1,menu?menu->screen:-1,menu?menu->phase:-1,menu?menu->elapsed.current:-1,menu?menu->menu.selected:-1,menu?menu->menu.item_count:-1,int(state.configuration.options[3]));
}
extern "C" const char* headless_font_source(u32*);   // HeadlessFonts.cpp: the text table in use
int main(int argc,char** argv){
    touhou_vita_init(argc,argv,"TH10V0000");
    replay_aids::fpu_ieee();
    unsigned trace_ticks=0;
    if(FILE* marker=std::fopen("raw-trace.txt","rb")){std::fscanf(marker,"%u",&trace_ticks);std::fclose(marker);raw_trace_enabled=true;if(!trace_ticks)trace_ticks=8400;}
    diagnostic::RawTrace raw_trace(raw_trace_enabled?"state-trace.jsonl":nullptr);
    th10_vita_startup();   // data check, optional icon and MS Gothic table (Startup.cpp)
    setenv("TH10_GAME_DIR",touhou_vita_base(),1);setenv("TH10_FONT_FALLBACK","app0:/th10_font32_noto.bin",1);const std::string save=std::string(touhou_vita_base())+(raw_trace_enabled?"/trace-save-01":"/save");setenv("TH10_SAVE_DIR",save.c_str(),1);sdl_files_root(0);
    Rng random{},visual{};float rate=1;u32 quitting=0;random.seed=visual.seed=1;
    auto* files=files_create();if(!files||!files_attach(files,"th10.dat")){touhou_vita_log("TH10 cannot open th10.dat\n");return 2;}
    const u32 parameters[]{640,480,22,1,0,0,1,0,1,1,80,0,0,0};
    auto* input=input_create();auto* state=game_state_create(input,0);auto* device=graphics_create(reinterpret_cast<const GraphicsPresentation*>(parameters),0x40);
    if(!device){touhou_vita_log("TH10 graphics failed\n");return 3;}
    auto* animation=animation_engine_create(files,device,&random,&visual,&rate);auto* fonts=fonts_create(device,&random,0);auto* audio=audio_create(files);auto* effects=effects_create(animation,&quitting,nullptr);
    {u32 count=0;const char* source=headless_font_source(&count);touhou_vita_log("FONT table %s glyphs=%u\n",*source?source:"(none)",count);}
    auto* app=application_create(files,input,state,animation,fonts,audio,effects);if(!app){touhou_vita_log("TH10 app failed\n");return 4;}
    touhou_vita_log("TH10 initialized\n");
    FILE* input_marker=std::fopen("vita-input.txt","rb");const bool input_trace=input_marker!=nullptr;if(input_marker)std::fclose(input_marker);
    u64 deadline=touhou_vita_time_us(),measured=deadline;unsigned frames=0,previous_buttons=~0u;int oldscreen=-1,previous_menu=-1,previous_phase=-1,previous_selected=-1;
    double trace_audio_remainder=0;int rc=0;
    bool draw_skip_allowed=true,skipped_last=false;unsigned draws_skipped=0,skip_before=0;if(FILE* f=std::fopen("vita-noskip.txt","rb")){std::fclose(f);draw_skip_allowed=false;}
    // Audio clock: real time (as the PSP build, native/main.cpp), so a slow tick does not starve the
    // output; a stall over 100 ms pauses the music instead of skipping. vita-audio-tick.txt selects
    // the former 1/60 s per tick for comparison.
    bool audio_realtime=true;if(FILE* f=std::fopen("vita-audio-tick.txt","rb")){std::fclose(f);audio_realtime=false;}
    if(audio_realtime)touhou::vitaaudio::queue_preroll(1536);
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
    pair_ready();   // threads and marker files now, not on the first tick with many bullets
    {const unsigned long long t0=touhou_vita_time_us();unsigned long long x=0;for(int i=0;i<20000;++i)x+=touhou_vita_time_us();const unsigned long long t1=touhou_vita_time_us();
        touhou_vita_log("TH10 clock call cost: %.3f us each (%u)\n",(t1-t0)/20000.0,unsigned(x&1));}
#endif
#ifdef TH10_CHAIN_TIMING
    if(FILE* f=std::fopen("vita-touch-test.txt","rb")){int n=0;if(std::fscanf(f,"%d",&n)==1&&n>0&&n<=12)th10_touch_test=unsigned(n);std::fclose(f);touhou_vita_log("TH10 touch test lines=%u\n",th10_touch_test);}
    if(FILE* f=std::fopen("vita-draw-ceiling.txt","rb")){std::fclose(f);th10_draw_ceiling=1;touhou_vita_log("TH10 draw ceiling measurement: bullet corners not computed (picture is wrong)\n");}
#endif
    touhou_vita_log("TH10 audio clock=%s preroll=%u\n",audio_realtime?"realtime":"tick",audio_realtime?1536u:0u);
    u64 step_sum=0;unsigned step_max=0,step_over=0,dry_before=0,trim_before=0,keep_before=0,game_max=0,game_over=0;u64 game_sum=0;
    const auto replay_input=replay_aids::load();replay_aids::Check replay_check;
    while(touhou_vita_running()){
        if(raw_trace_enabled)trace_elapsed+=1.0/60.0;
        auto& snapshot=input->snapshot;std::memset(&snapshot,0,sizeof(snapshot));snapshot.focused=1;
        const unsigned buttons=raw_trace_enabled?0:touhou_vita_buttons();constexpr unsigned vk[]{90,88,16,27,38,40,37,39,17};constexpr unsigned scan[]{44,45,42,1,200,208,203,205,29};
        for(unsigned i=0;i<9;++i)if(buttons&(1u<<i)){snapshot.virtual_keys[vk[i]]=128;snapshot.scan_keys[scan[i]]=128;}
        replay_aids::apply(replay_input,snapshot,tick_now);
        if(raw_trace_enabled){trace_audio_remainder+=1000.0/60.0;const u32 ms=u32(std::floor(trace_audio_remainder));trace_audio_remainder-=ms;audio->advance(ms);}
        else if(audio_realtime)audio->advance(th10_vita_audio_slice());
        else audio->advance((tick_now+1)*1000/60-tick_now*1000/60);
        touhou_vita_set_windowed(state->configuration.options[3]);
        // Every tick is drawn. Safety net: a tick that starts more than half a frame behind its
        // deadline skips its draw (the game's own frame-skip path, as the PSP build draws), never two
        // in a row, so dense patterns cost displayed frames for a moment instead of game speed.
        // vita-noskip.txt turns it off.
        {const u64 t=touhou_vita_time_us();const bool late=draw_skip_allowed&&!raw_trace_enabled&&t>deadline+8333&&!skipped_last;
            state->configuration.options[4]=late?1:0;skipped_last=late;if(late)++draws_skipped;
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
            th10_draw_hint=late?0:1;
#endif
        }
        const bool input_changed=buttons!=previous_buttons;
        if(input_trace&&input_changed)trace_input("before",tick_now+1,buttons,*app,*input,*state);
        // Renderer shots by stage frame (vita-shots.txt "S:F"): the counters before this tick.
        touhou_vita_frame_info(app->value.screen==7?int(state->game.stage):-1,state->game.stage_frames);
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
        // Lane 2 runs on the renderer's core, above it. Its share of the bullets follows the room
        // that core had last frame: the renderer's own time is its wall time less what lane 2 took
        // from it; from 5 ms of that the share shrinks, and at 10 ms lane 2 stays out.
        {static unsigned long long lane2_before=0;static unsigned quota_base=0;if(!quota_base)quota_base=th10_lane2_quota?th10_lane2_quota:1;
            const unsigned lane2=unsigned(pair_lane2_us-lane2_before);lane2_before=pair_lane2_us;
            const unsigned wall=touhou_vita_render_draw_us(),own_render=wall>lane2?wall-lane2:0;
            th10_lane2_quota=own_render<=5000?quota_base:own_render>=10000?0:quota_base*(10000-own_render)/5000;}
#endif
        const u64 step_begin=touhou_vita_time_us(),wait_begin=touhou_vita_producer_wait_us();
        const int result=app->step(true);
        {const unsigned us=unsigned(touhou_vita_time_us()-step_begin);step_sum+=us;if(us>step_max)step_max=us;if(us>16667)++step_over;
            const unsigned waited=unsigned(touhou_vita_producer_wait_us()-wait_begin),own=us>waited?us-waited:0;game_sum+=own;if(own>game_max)game_max=own;if(own>12000)++game_over;
#ifdef TH10_CHAIN_TIMING
            chain_range(tick_now,own,app->value.screen==7?int(state->game.stage):-1,false);chain_tick(tick_now,own);draws_tick(tick_now);
#endif
        }
        if(th10_text_pending)th10_text_flush();   // nothing of the text stays pending over a tick
        sdl_audio_pump();++tick_now;++frames;
        raw_trace.tick(tick_now,*app,random,visual);
        replay_aids::check(replay_check,app->value.screen,*state,random,tick_now-1);
        if(input_trace){const auto* menu=app->title?app->title->value:nullptr;const int screen=menu?menu->screen:-1,phase=menu?menu->phase:-1,selected=menu?menu->menu.selected:-1;
            if(input_changed||screen!=previous_menu||phase!=previous_phase||selected!=previous_selected)trace_input("after",tick_now,buttons,*app,*input,*state);
            previous_menu=screen;previous_phase=phase;previous_selected=selected;previous_buttons=buttons;
        }
        const u64 now=touhou_vita_time_us();if(app->value.screen!=oldscreen||now-measured>=5000000){unsigned level=0,dry=0,trimmed=0,keep=0,catchups=0;touhou::vitaaudio::queue_stats(&level,&dry);th10_vita_audio_counters(&trimmed,&keep,&catchups);
            static unsigned long long clock_before=0;unsigned long long clock_now=0;unsigned mix_skipped=0,resyncs=0;th10_vita_audio_clock(&clock_now,&mix_skipped,&resyncs);const unsigned audio_ms=unsigned(clock_now-clock_before),real_ms=unsigned((now-measured)/1000);clock_before=clock_now;
            touhou_vita_log("TH10 tick=%u screen=%d stage=%d fps=%.2f error=%d step_avg_ms=%.2f step_max_ms=%.2f step_over=%u/%u game_avg_ms=%.2f game_max_ms=%.2f game_over12=%u audio_level=%u audio_dry=%u audio_trim_ms=%u keepalive_ms=%u catchups=%u draws_skipped=%u audio_ms=%u real_ms=%u mix_skipped=%u resyncs=%u\n",tick_now,app->value.screen,state->game.stage,double(frames)*1000000/double(now-measured?now-measured:1),app->error,
                frames?double(step_sum)/frames/1000.0:0.0,step_max/1000.0,step_over,frames,frames?double(game_sum)/frames/1000.0:0.0,game_max/1000.0,game_over,level,dry-dry_before,trimmed-trim_before,keep-keep_before,catchups,draws_skipped-skip_before,audio_ms,real_ms,mix_skipped,resyncs);
#ifdef TH10_CHAIN_TIMING
            chain_report(frames);
#endif
            oldscreen=app->value.screen;measured=now;frames=0;step_sum=0;step_max=0;step_over=0;game_sum=0;game_max=0;game_over=0;dry_before=dry;trim_before=trimmed;keep_before=keep;skip_before=draws_skipped;}
        if(result<0||app->stopped){touhou_vita_log("TH10 stop result=%d error=%d\n",result,app->error);rc=result<0?1:0;break;}
        if(raw_trace_enabled&&tick_now>=trace_ticks)break;
#ifdef TH10_CHAIN_TIMING
        if(!touhou_vita_smoke_tick(tick_now)){chain_range(tick_now,0,-2,true);break;}
#else
        if(!touhou_vita_smoke_tick(tick_now))break;
#endif
        // The display runs at 59.94 Hz and the presents keep the loop on it, so a 60.00 Hz deadline
        // falls behind by about 16 us per tick with nothing slow. That much is forgiven each tick
        // (24 us); only work that really overran builds up to the draw skip above.
        // A stall of more than two frames (a load, a burst of new effects) is not caught up: the game
        // slips by it, as the original does, instead of running fast with every other draw skipped.
        deadline+=16667;if(deadline>now)touhou_vita_sleep_us(deadline-now);else if(now-deadline>33333)deadline=now;else deadline+=now-deadline<24?now-deadline:24;
    }
    if(!touhou_vita_running())rc=1;
    touhou_vita_log("TH10 exit ticks=%u result=%d\n",tick_now,rc);
    application_destroy(app);effects_destroy(effects);audio_destroy(audio);fonts_destroy(fonts);animation_engine_destroy(animation);graphics_destroy(device);game_state_destroy(state);input_destroy(input);files_destroy(files);sdl_audio_shutdown();sdl_fonts_shutdown();return rc;
}
