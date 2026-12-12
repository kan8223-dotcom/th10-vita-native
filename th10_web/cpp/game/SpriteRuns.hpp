#pragma once
// Vita lanes (2026-12): a list of sprite VMs drawn in order, with the quads prepared on the lanes
// (AnmRenderer::prepare) and handed to the renderer as runs of one texture and state.
#include "AnmRenderer.hpp"
namespace th10 {
struct SpriteRunSink {
    // The renderer's scratch quad and what submit() would read now; null when unavailable.
    virtual AnmVertex* run_begin(QuadInputs& inputs)=0;
    virtual void run_draw(void* texture,u32 vm_flags,const AnmVertex* vertices,u32 quads)=0;
    virtual void run_single(AnmVm& vm)=0;
    // Memory for quads*6 vertices that run_draw can take without copying (the renderer's own frame memory); null: none.
    virtual AnmVertex* run_stage(u32 quads){(void)quads;return nullptr;}   // the serial draw of one VM (modes the lanes do not prepare)
};
// Draws list[0..count) as run_single would one after another (same pixels, same scratch quad
// afterwards; the batches differ). False: nothing was done, the caller draws serially.
// before(context,j), when given, runs on the lane just before sprite j is prepared (work that touches
// that sprite's owner only, such as an item's pose); it has not run for any sprite when false is returned.
bool sprite_runs_draw(AnmVm** list,u32 count,SpriteRunSink& sink,void(*before)(void* context,u32 j)=nullptr,void* context=nullptr);
}
