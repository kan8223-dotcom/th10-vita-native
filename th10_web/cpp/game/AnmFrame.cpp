#include <cstdio>
#include <cstdlib>
#include "AnmFrame.hpp"
#include "SpriteRuns.hpp"
#include <cstring>
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
namespace th10 { void lane_work_run(void(*fn)(void*,unsigned),void* context); }   // BulletFrame.cpp
#endif
namespace th10 {
// 0x448860. World instances are grouped into 19 stable draw lists after their
// callbacks and scripts run. Retain the registry successor before callbacks.
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
// Vita lanes (2026-12). A pool VM whose update this tick is only animate() (AnmVm::
// update_is_animate_only_world: nothing to interpret, no rate override, no camera delta, no
// interrupt, no callback) touches nothing but itself, so those run first on every lane; the loop
// below then walks the list as before and skips the update of the ones marked done. The mark is
// cleared when a pool slot is handed out again, so a VM created during the walk is never skipped.
namespace {
struct WorldJob {AnmManager* manager;AnmEnvironment* animations;AnmVm** list;u32 count;u32 next;bool camera_fixed;};
unsigned world_by_lane[3],world_stream;
AnmVm* world_list[TH10_ANM_POOL_CAP];
void world_lane(void* context,unsigned lane_index){
    auto& job=*static_cast<WorldJob*>(context);
    for(;;){
        const u32 begin=__atomic_fetch_add(&job.next,16u,__ATOMIC_SEQ_CST);if(begin>=job.count)return;
        __atomic_fetch_add(&world_by_lane[lane_index<3?lane_index:0],1u,__ATOMIC_SEQ_CST);
        const u32 end=begin+16u<job.count?begin+16u:job.count;
        for(u32 i=begin;i<end;++i){auto& vm=*job.list[i];
            // A VM is over 900 bytes and the list is not in memory order. Three ahead: the parts every update
            // reads (flags, instruction and the idle mark beside it, script timer, interrupt). One ahead, when
            // its mark says it is not idle: the velocities and the interpolations animate() will read.
            if(i+3<job.count){const auto& far=*job.list[i+3];__builtin_prefetch(&far.flags);__builtin_prefetch(&far.instruction);__builtin_prefetch(&far.script_timer);__builtin_prefetch(&far.pending_interrupt);}
            if(i+1<job.count){const auto& ahead=*job.list[i+1];
                if(ahead.reserved_388!=AnmVm::idle_mark){__builtin_prefetch(&ahead.angular_velocity);
                    __builtin_prefetch(&ahead.scale_velocity);__builtin_prefetch(&ahead.uv_velocity);__builtin_prefetch(&ahead.position_interpolation.duration);__builtin_prefetch(&ahead.color_interpolation.duration);
                    __builtin_prefetch(&ahead.alpha_interpolation.duration);__builtin_prefetch(&ahead.scale_interpolation.duration);__builtin_prefetch(&ahead.rotation_interpolation.duration);
                    __builtin_prefetch(&ahead.color2_interpolation.duration);__builtin_prefetch(&ahead.alpha2_interpolation.duration);}}
            if((vm.flags&0x04000000)||vm.update_callback)continue;
            const u32 kind=vm.world_lane_kind(job.camera_fixed);
            if(kind==1){vm.update_animate_only_world(*job.animations);anm_lane_done[&vm-job.manager->pool]=1;}
            else if(kind==2)anm_lane_done[&vm-job.manager->pool]=vm.update(*job.animations)?2:1;   // 2: the update asks for the VM's removal
        }
    }
}
}
#endif
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
extern "C" { unsigned long long touhou_vita_time_us(void);void touhou_vita_log(const char*,...);unsigned th10_current_tick(void); }
#define WORLD_T(n) const unsigned long long n=touhou_vita_time_us()
#else
#define WORLD_T(n)
#endif
extern "C" void th10_cancel_tick();   // AnmManager.cpp
extern "C" { extern unsigned th10_tick_counts[4]; }   // Item.cpp
i32 AnmManager::update_world(AnmFrameEnvironment& env){
    th10_cancel_tick();
#if !defined(__vita__)&&!defined(__PSP__)
    {static const char* why=std::getenv("TH10_TICK_WHY");static const unsigned at=why?unsigned(std::strtoul(why,nullptr,0)):0;static unsigned tick=0;++tick;
        if(why&&(th10_tick_counts[0]>=200||th10_tick_counts[1]>=200))std::fprintf(stderr,"tickwhy world_tick=%u items=%u vms=%u cancel=%u\n",tick,th10_tick_counts[0],th10_tick_counts[1],th10_tick_counts[2]);(void)at;
        th10_tick_counts[0]=th10_tick_counts[1]=th10_tick_counts[2]=0;}
#endif
    WORLD_T(w0);
    AnmVm* tails[19];for(u32 index=0;index<19;++index){tails[index]=&draw_layers[index];tails[index]->draw_next=nullptr;}
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
    bool lanes=false;
    if(auto* animations=env.lane_environment()){
        u32 rate_bits;std::memcpy(&rate_bits,animations->rate,4);u32 count=0;
        // The camera delta is the stage's; here only an update callback could move it while the lanes run.
        bool callbacks=false;
        // Any rate: see ItemFrame.cpp (nothing changes it while the lanes run).
        (void)rate_bits;for(auto* n=registry.world_head;n;n=n->next){if(n->value->update_callback)callbacks=true;if(is_pooled(n->value)&&count<TH10_ANM_POOL_CAP)world_list[count++]=n->value;}
        if(count>=128){WorldJob job{this,animations,world_list,count,0,!callbacks};lane_work_run(world_lane,&job);lanes=true;}
    }
#endif
    WORLD_T(w1);
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
    unsigned n_all=0,n_lane=0,n_removed=0,n_serial=0;unsigned long long serial_max=0;
#endif
#if !defined(__vita__)&&!defined(__PSP__)
    {static const bool why=std::getenv("TH10_WORLD_WHY")!=nullptr;
        if(why){unsigned n=0,removed=0,callback=0,unpooled=0,noinstr=0,flag2000=0,flag20000=0,flag20000000=0,interrupt=0,due=0,ok=0;static unsigned ops[128];unsigned dueops=0;
            for(auto* q=registry.world_head;q;q=q->next){auto& vm=*q->value;++n;
                if(vm.flags&0x04000000)++removed;else if(vm.update_callback)++callback;else if(!is_pooled(&vm))++unpooled;else if(!vm.instruction)++noinstr;
                else if(vm.flags&0x2000u)++flag2000;else if(vm.flags&0x20000u)++flag20000;else if(vm.flags&0x20000000u)++flag20000000;else if(vm.pending_interrupt)++interrupt;
                else if(vm.instruction->time<=vm.script_timer.current&&vm.instruction->opcode!=63){++due;++ops[static_cast<unsigned>(vm.instruction->opcode)&127u];++dueops;}else ++ok;}
            {unsigned rings=0,segments=0,interp=0,rot=0;for(auto* q=registry.world_head;q;q=q->next){auto& vm=*q->value;
                if((vm.flags&0x3c00000)==0x2400000){++rings;segments+=static_cast<unsigned>(vm.integer_variables[0]);}
                interp+=!!vm.position_interpolation.duration+!!vm.color_interpolation.duration+!!vm.alpha_interpolation.duration+!!vm.scale_interpolation.duration+!!vm.rotation_interpolation.duration+!!vm.color2_interpolation.duration+!!vm.alpha2_interpolation.duration;
                rot+=(vm.angular_velocity.x!=0)+(vm.angular_velocity.y!=0)+(vm.angular_velocity.z!=0);}
                if(n>=2000){static unsigned shown=0;if(shown<6){++shown;unsigned vis=0,hidden=0,alpha0=0,stop=0,waiting=0;static unsigned layers[32];for(auto& l:layers)l=0;unsigned scripts[8]{};int ids[8];unsigned kinds=0;
                    for(auto* q=registry.world_head;q;q=q->next){auto& vm=*q->value;if(vm.flags&1)++vis;else ++hidden;if(!(vm.color>>24))++alpha0;if(vm.instruction&&vm.instruction->opcode==63)++stop;else if(vm.instruction)++waiting;++layers[vm.owner_tag&31];
                        const int id=vm.script_index;unsigned k=0;for(;k<kinds;++k)if(ids[k]==id){++scripts[k];break;}if(k==kinds&&kinds<8){ids[kinds]=id;scripts[kinds++]=1;}}
                    std::fprintf(stderr,"worldburst n=%u visible=%u hidden=%u alpha0=%u at_stop=%u waiting=%u layers:",n,vis,hidden,alpha0,stop,waiting);for(unsigned l=0;l<32;++l)if(layers[l])std::fprintf(stderr," L%u=%u",l,layers[l]);
                    std::fprintf(stderr," scripts:");for(unsigned k=0;k<kinds;++k)std::fprintf(stderr," #%d=%u",ids[k],scripts[k]);std::fprintf(stderr,"\n");}}
                if(n>=250)std::fprintf(stderr,"worldkind n=%u rings=%u segments=%u interpolations=%u rotations=%u\n",n,rings,segments,interp,rot);}
            if(n>=250){std::fprintf(stderr,"worldwhy n=%u lane_ok=%u removed=%u callback=%u unpooled=%u noinstr=%u cam2000=%u f20000=%u rate1=%u interrupt=%u due=%u first_ops:",n,ok,removed,callback,unpooled,noinstr,flag2000,flag20000,flag20000000,interrupt,due);
                for(unsigned k=0;k<128;++k)if(ops[k]*10>dueops&&ops[k])std::fprintf(stderr," op%u=%u",k,ops[k]);std::fprintf(stderr,"\n");}
            for(auto& o:ops)o=0;}}
#endif
    auto* node=registry.world_head;while(node){auto& vm=*node->value;node=node->next;
        // The next VM's parts this walk reads and writes, and the node after it (the list is not in memory order).
        if(node){__builtin_prefetch(node->next);const auto* ahead=node->value;__builtin_prefetch(&ahead->flags);__builtin_prefetch(&ahead->owner_tag);__builtin_prefetch(&ahead->draw_next,1);__builtin_prefetch(&ahead->update_callback);
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
            if(is_pooled(ahead))__builtin_prefetch(&anm_lane_done[ahead-pool]);
#endif
        }
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
        ++n_all;if(vm.flags&0x04000000)++n_removed;else if(lanes&&is_pooled(&vm)&&anm_lane_done[&vm-pool])++n_lane;else ++n_serial;
#endif
        if(vm.flags&0x04000000)remove(vm,*env.allocation);
#if defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
        else if(lanes&&is_pooled(&vm)&&anm_lane_done[&vm-pool]==2){anm_lane_done[&vm-pool]=0;remove(vm,*env.allocation);}   // its update ran above and returned 1
        else if(lanes&&is_pooled(&vm)&&anm_lane_done[&vm-pool]){   // its update ran above and returned 0
            anm_lane_done[&vm-pool]=0;
            const auto layer=vm.owner_tag;if(layer>=19)__builtin_trap();tails[layer]->draw_next=&vm;tails[layer]=&vm;vm.draw_next=nullptr;
        }
#endif
        else{if(vm.update_callback)env.callback(vm.update_callback,vm);if(env.update(vm))remove(vm,*env.allocation);else{
            const auto layer=vm.owner_tag;if(layer>=19)__builtin_trap();tails[layer]->draw_next=&vm;tails[layer]=&vm;vm.draw_next=nullptr;
        }}++processed_count;
    }
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
    {const unsigned long long w2=touhou_vita_time_us();static unsigned logged=0;(void)serial_max;
        if(n_all>=1500&&logged<600){++logged;touhou_vita_log("TH10 world tick=%u vms=%u lane=%u serial=%u removed=%u lanes_ms=%.2f list_ms=%.2f chunks main=%u lane1=%u lane2=%u\n",th10_current_tick(),n_all,n_lane,n_serial,n_removed,(w1-w0)/1000.,(w2-w1)/1000.,world_by_lane[0],world_by_lane[1],world_by_lane[2]);}
        world_by_lane[0]=world_by_lane[1]=world_by_lane[2]=0;}
#endif
    return 1;
}
// 0x448900. UI update resets the shared count; world update adds to it.
i32 AnmManager::update_ui(AnmFrameEnvironment& env){
    auto* tail=&draw_layers[19];tail->draw_next=nullptr;processed_count=0;auto* node=registry.ui_head;
    while(node){auto& vm=*node->value;node=node->next;
        if(vm.flags&0x04000000)remove(vm,*env.allocation);
        else{if(vm.update_callback)env.callback(vm.update_callback,vm);if(env.update(vm))remove(vm,*env.allocation);else{tail->draw_next=&vm;tail=&vm;vm.draw_next=nullptr;}}
        ++processed_count;
    }return 1;
}
// 0x448980. Read the successor after drawing, since a custom draw callback can
// change that link. A callback's deletion marker takes effect next traversal.
i32 AnmManager::draw_layer(u32 layer,AnmFrameEnvironment& env){
    if(layer>=20)__builtin_trap();auto* vm=draw_layers[layer].draw_next;
#if defined(TH10_SPRITE_RUNS) && TH10_SPRITE_RUNS
    // A layer without draw callbacks (they may change the links) goes out through the lanes.
    if(auto* sink=env.sprite_runs()){
        static AnmVm* list[TH10_ANM_POOL_CAP];u32 count=0;bool plain=true;
        // A sprite prepare() would not draw (hidden, or alpha 0: its first test, nothing else is touched) stays
        // out of the list: a burst leaves a thousand hidden parents on a layer, and each cost a lane a quad
        // of six equal vertices that the renderer then converted.
        for(auto* v=vm;v&&plain;v=v->draw_next){if(v->flags&0x04000000)continue;if(v->draw_callback||count>=TH10_ANM_POOL_CAP)plain=false;else if((v->flags&3)==3&&(v->color>>24))list[count++]=v;}
        if(plain&&sprite_runs_draw(list,count,*sink))return 1;
    }
#endif
    while(vm){if(!(vm->flags&0x04000000)){if(vm->draw_callback)env.callback(vm->draw_callback,*vm);env.draw(*vm);}vm=vm->draw_next;}return 1;
}
}
