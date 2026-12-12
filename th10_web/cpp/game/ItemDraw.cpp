#include "SpriteRuns.hpp"
#include "Item.hpp"
#include <cstdlib>
extern "C" { unsigned th10_item_thin=0; }
namespace th10 {
// 0x41b8e0. This includes the original upper-edge indicator alpha and the
// sprite comparison/binding index difference; neither is normalized here.
void Item::draw(ItemDrawEnvironment& env){if(pose(env))env.draw_animation(animation);}
bool Item::pose(ItemDrawEnvironment& env){
    if(!state)return false;
    auto& vm=animation;vm.script_position.x=Scalar::add(position.x,224.0f);
    vm.script_position.y=Scalar::add(position.y,16.0f);vm.script_position.z=position.z;
#if defined(TH10_FAST_ITEM) && TH10_FAST_ITEM
    // th10_port: number(y)<number(8) is the float comparison for a representable y (tagged operands).
    const u32 y_bits=arithmetic::bits_of(vm.script_position.y);
    if(arithmetic::representable(y_bits)?vm.script_position.y<8.0f:number(vm.script_position.y)<number(8.0f)){
#else
    if(number(vm.script_position.y)<number(8.0f)){
#endif
        const auto delta=number(vm.script_position.y)-number(8.0f);vm.script_position.y=24.0f;
        const u8 alpha=number(32.0f)<delta||number(32.0f)==delta?255:static_cast<u8>((delta*number(.03125f)*number(255.0f)).truncate_int());
        vm.color=(vm.color&0x00ffffff)|(static_cast<u32>(alpha)<<24);
        if(vm.sprite_index!=wrapping_add(sprite_kind,0x161))env.bind_item_sprite(vm,wrapping_add(sprite_kind,0x160));
    }else if(vm.sprite_index!=wrapping_add(sprite_kind,0x158)){
        env.bind_item_sprite(vm,wrapping_add(sprite_kind,0x157));vm.color|=0xff000000;
    }
    return true;
}
// th10_port: empty items draw nothing; visit the live_* marks in pool order.
i32 ItemManager::draw(ItemDrawEnvironment& env){
#if defined(TH10_SPRITE_RUNS) && TH10_SPRITE_RUNS
    // The live items' sprites through the lanes; each item's pose (it touches that item only) runs on the
    // lane just before its quad. Without the lanes: pose and draw one after another, as before.
    if(auto* sink=env.sprite_runs()){
        static AnmVm* list[150+2048];static Item* items[150+2048];u32 count=0;
        auto collect=[&](Item* pool,const u32* live,u32 words){
            for(u32 word=0;word<words;++word)for(u32 bits=live[word];bits;bits&=bits-1u){auto& item=pool[word*32+static_cast<u32>(__builtin_ctz(bits))];if(item.state){items[count]=&item;list[count++]=&item.animation;}}
        };
        collect(regular,live_regular,5);
        // Thinning of the small faith items (2026-12-13; picture only: the items themselves are all there
        // and are collected as before). With th10_item_thin and more than that many alive, every second
        // one is drawn (by pool slot, so the same ones stay visible), and every third past 2.5 times it:
        // 1,300 of them after a mass cancellation cost 4.5 ms of a tick to pose and draw.
        {u32 stride=1;
#if !defined(__vita__)&&!defined(__PSP__)
            {static const bool read=[]{if(const char* text=std::getenv("TH10_ITEM_THIN"))th10_item_thin=static_cast<unsigned>(std::strtoul(text,nullptr,0));return true;}();(void)read;}
#endif
            if(th10_item_thin){u32 alive=0;for(u32 word=0;word<64;++word)alive+=static_cast<u32>(__builtin_popcount(live_faith[word]));
                stride=alive>th10_item_thin*5u/2u?3u:alive>th10_item_thin?2u:1u;}
            if(stride==1)collect(faith,live_faith,64);
            else for(u32 word=0;word<64;++word)for(u32 bits=live_faith[word];bits;bits&=bits-1u){const u32 slot=word*32+static_cast<u32>(__builtin_ctz(bits));if(slot%stride)continue;auto& item=faith[slot];if(item.state){items[count]=&item;list[count++]=&item.animation;}}}
        struct Pose {Item** items;ItemDrawEnvironment* env;} pose{items,&env};
        if(!sprite_runs_draw(list,count,*sink,+[](void* context,u32 j){auto& p=*static_cast<Pose*>(context);p.items[j]->pose(*p.env);},&pose))
            for(u32 i=0;i<count;++i)if(items[i]->pose(env))env.draw_animation(*list[i]);
        return 1;
    }
#endif
    auto visit=[&](Item* pool,const u32* live,u32 words){
        for(u32 word=0;word<words;++word)for(u32 bits=live[word];bits;bits&=bits-1u)pool[word*32+static_cast<u32>(__builtin_ctz(bits))].draw(env);
    };
    visit(regular,live_regular,5);visit(faith,live_faith,64);return 1;
}
}
