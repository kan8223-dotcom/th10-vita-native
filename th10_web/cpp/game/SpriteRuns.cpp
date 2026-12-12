#include <map>
#include <cstdio>
#include <cstdlib>
#include "SpriteRuns.hpp"
#include <cstring>
#if defined(TH10_SPRITE_RUNS) && TH10_SPRITE_RUNS && defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
extern "C" { unsigned long long touhou_vita_time_us(void);void touhou_vita_log(const char*,...);unsigned th10_current_tick(void); }
#define RUN_T(n) const unsigned long long n=touhou_vita_time_us()
#else
#define RUN_T(n)
#endif
namespace th10 {
void lane_work_run(void(*fn)(void*,unsigned),void* context);   // BulletFrame.cpp
extern "C" { unsigned th10_fill_budget=0,th10_fill_stride=4; }
namespace {
constexpr u32 capacity=4096;
// What a lane writes for a sprite besides its six vertices, 16 bytes together: single bytes side by side
// (a kind array) made the lanes' cores take the same cache line from each other at every sprite.
struct alignas(16) RunInfo {void* texture;u32 flags;u8 kind,big;};   // big: an additive quad's area in 256-pixel units (0: not additive; 255 and more: 255)
alignas(64) AnmVertex run_six[capacity*6];alignas(64) RunInfo run_info[capacity];
struct Job {AnmVm** list;u32 count;const QuadInputs* inputs;AnmVertex scratch[4];u32 next;void(*before)(void*,u32);void* context;AnmVertex* six;};
inline void six_of(const AnmVertex* q,AnmVertex* six){six[0]=q[0];six[1]=q[1];six[2]=q[2];six[3]=q[1];six[4]=q[2];six[5]=q[3];}
void lane(void* context,unsigned lane_index){
    auto& job=*static_cast<Job*>(context);
    for(;;){
        const u32 begin=__atomic_fetch_add(&job.next,8u,__ATOMIC_SEQ_CST);if(begin>=job.count)return;
        const u32 end=begin+8u<job.count?begin+8u:job.count;
        for(u32 j=begin;j<end;++j){
            // The sprites are over a kilobyte each and not in memory order: ask for the next ones' parts the geometry reads.
            if(j+2<job.count){const auto& ahead=*job.list[j+2];__builtin_prefetch(&ahead.flags);__builtin_prefetch(&ahead.position);__builtin_prefetch(&ahead.script_position);__builtin_prefetch(&ahead.scale);
                __builtin_prefetch(&ahead.sprite_size);__builtin_prefetch(&ahead.color);__builtin_prefetch(&ahead.uv_offset);__builtin_prefetch(ahead.sprite);}
            if(job.before)job.before(job.context,j);
            auto& vm=*job.list[j];AnmVertex q[4];std::memcpy(q,job.scratch,sizeof q);
            const u32 kind=AnmRenderer::prepare(*job.inputs,vm,q,lane_index);run_info[j].kind=static_cast<u8>(kind);
            auto* six=job.six+j*6;
            run_info[j].big=0;
            if(kind==1){six_of(q,six);run_info[j].texture=vm.sprite->texture;run_info[j].flags=vm.flags;
                if(th10_fill_budget&&((vm.flags>>4)&3)==1){
                    const float ax=q[1].position.x-q[0].position.x,ay=q[1].position.y-q[0].position.y,bx=q[2].position.x-q[0].position.x,by=q[2].position.y-q[0].position.y;
                    float area=ax*by-ay*bx;if(area<0)area=-area;const u32 units=area<65280.f?static_cast<u32>(area)>>8:255u;run_info[j].big=static_cast<u8>(units?units:1u);}}
            else{   // not drawn here: six vertices at one point inside the viewport (no area), so a run goes on over it
                AnmVertex point{};const auto& v=job.inputs->viewport;point.position={static_cast<float>(v.x)+static_cast<float>(v.width)*.5f,static_cast<float>(v.y)+static_cast<float>(v.height)*.5f,0.f};point.reciprocal_w=1.f;
                for(u32 n=0;n<6;++n)six[n]=point;}
        }
    }
}
}
bool sprite_runs_draw(AnmVm** list,u32 count,SpriteRunSink& sink,void(*before)(void*,u32),void* context){
    if(count<48||count>capacity)return false;
#if !defined(__vita__)&&!defined(__PSP__)
    {static const bool read=[]{if(const char* text=std::getenv("TH10_FILL_BUDGET"))std::sscanf(text,"%u,%u",&th10_fill_budget,&th10_fill_stride);return true;}();(void)read;}
    {static const bool big=std::getenv("TH10_RUN_BIG")!=nullptr;static unsigned printed=0;
        if(big&&count>=590&&count<=616&&printed<4000){++printed;unsigned additive=0;std::map<unsigned,unsigned> by;
            for(u32 j=0;j<count;++j){auto& vm=*list[j];if(((vm.flags>>4)&3)==1)++additive;++by[(unsigned(vm.file_index)<<16)|(unsigned(vm.script_index)&0xffffu)];}
            std::fprintf(stderr,"bigrun count=%u additive=%u:",count,additive);for(auto& e:by)if(e.second>=20)std::fprintf(stderr," file%u/script%u x%u (sprite %gx%g)",e.first>>16,e.first&0xffffu,e.second,0.0,0.0);std::fprintf(stderr,"\n");}}
#endif
    // The six-vertex quads go straight into the renderer's frame memory when it has room (no copy at the draws).
    AnmVertex* const staged=sink.run_stage(count);AnmVertex* const sixes=staged?staged:run_six;
    Job job{list,count,nullptr,{},0,before,context,sixes};QuadInputs inputs;AnmVertex* scratch=sink.run_begin(inputs);if(!scratch)return false;
    job.inputs=&inputs;std::memcpy(job.scratch,scratch,sizeof job.scratch);
    RUN_T(r0);
    lane_work_run(lane,&job);
    RUN_T(r1);
    // Fill budget (2026-12-12; picture only): the Vita's GPU misses its vblank when a list blends millions of
    // additive pixels (stage 2 boss: 608 sprites of one effect, 4.1 million pixels a frame). Past
    // th10_fill_budget pixels of additive sprites in a list, one in th10_fill_stride of them is drawn; the
    // others keep their place in the run with no area.
    if(th10_fill_budget){u32 sum=0,past=0;const u32 stride=th10_fill_stride?th10_fill_stride:1u;
        for(u32 j=0;j<count;++j){const u32 units=run_info[j].big;if(!units)continue;
            sum+=units<<8;if(sum<=th10_fill_budget)continue;
            if(past++%stride){auto* six=sixes+j*6;for(u32 n=1;n<6;++n)six[n].position=six[0].position;}}}
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
    unsigned n_runs=0,n_single=0,n_drawn=0;
#endif
    // The scratch quad is left as the serial draws leave it: the last quad written (a quad outside
    // the viewport keeps the colour before it); a mode-2 draw writes the scratch itself.
    const auto quad_at=[&](u32 j,AnmVertex* q){
        if(run_info[j].kind==1){const auto* six=sixes+j*6;q[0]=six[0];q[1]=six[1];q[2]=six[2];q[3]=six[5];return;}
        std::memcpy(q,job.scratch,4*sizeof(AnmVertex));AnmRenderer::prepare(inputs,*list[j],q,0);
    };
    const auto same_state=[](u32 a,u32 b){return run_info[a].texture==run_info[b].texture&&((run_info[a].flags^run_info[b].flags)&0x80000030u)==0;};
    i32 last=-1,colour=-1;u32 run=0,run_end=0;bool running=false;
    const auto flush_run=[&]{if(running){sink.run_draw(run_info[run].texture,run_info[run].flags,sixes+run*6,run_end-run);running=false;
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
        ++n_runs;
#endif
    }};
    for(u32 j=0;j<count;++j){const u32 kind=run_info[j].kind;if(!kind)continue;
        if(kind==2){
            flush_run();
            if(last>=0){AnmVertex q[4];quad_at(static_cast<u32>(last),q);std::memcpy(scratch,q,sizeof q);if(run_info[last].kind==3&&colour>=0)for(u32 v=0;v<4;++v)scratch[v].color=sixes[colour*6].color;last=-1;}
            sink.run_single(*list[j]);colour=-1;
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
            ++n_single;
#endif
            continue;}
        if(kind==1){
            if(running&&!same_state(run,j))flush_run();
            if(!running){running=true;run=j;}
            run_end=j+1;colour=static_cast<i32>(j);}
        last=static_cast<i32>(j);}
    flush_run();
    if(last>=0){const u32 saved=scratch[0].color;AnmVertex q[4];quad_at(static_cast<u32>(last),q);std::memcpy(scratch,q,sizeof q);
        if(run_info[last].kind==3)for(u32 v=0;v<4;++v)scratch[v].color=colour>=0?sixes[colour*6].color:saved;}
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
    {const unsigned long long r2=touhou_vita_time_us();static unsigned logged=0;for(u32 j=0;j<count;++j)n_drawn+=run_info[j].kind==1;
        if(r2-r0>2500&&logged<300){++logged;touhou_vita_log("TH10 sprite runs tick=%u sprites=%u drawn=%u runs=%u singles=%u quads_ms=%.2f emit_ms=%.2f\n",th10_current_tick(),count,n_drawn,n_runs,n_single,(r1-r0)/1000.,(r2-r1)/1000.);}}
#endif
    return true;
}
}
#else
namespace th10 { bool sprite_runs_draw(AnmVm**,u32,SpriteRunSink&,void(*)(void*,u32),void*){return false;} }
#endif
