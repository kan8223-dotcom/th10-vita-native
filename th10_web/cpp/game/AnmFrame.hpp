#pragma once
#include "AnmManager.hpp"
namespace th10 {
struct AnmFrameEnvironment {
    AnmAllocationEnvironment* allocation;
    virtual void callback(u32 token,AnmVm& vm)=0;
    virtual i32 update(AnmVm& vm)=0;
    virtual void draw(AnmVm& vm)=0;
    // Vita lanes: the environment update() hands to AnmVm::update, when update() does nothing else (null: no lanes).
    virtual AnmEnvironment* lane_environment(){return nullptr;}
    virtual struct SpriteRunSink* sprite_runs(){return nullptr;}   // SpriteRuns.hpp; null: layers draw one VM at a time
};
}
