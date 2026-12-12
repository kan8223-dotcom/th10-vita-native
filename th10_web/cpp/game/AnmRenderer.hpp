#pragma once
#include "../../../portable/sdl/RenderCommands.hpp"
#include "AnmManager.hpp"
namespace th10 {
using namespace touhou::graphics;
using touhou::graphics::DepthFunc;
using touhou::graphics::ColorOp;
using touhou::graphics::TextureArg;
using touhou::graphics::BlendMode;
struct RenderViewport {u32 x,y,width,height;};
// What submit()'s arithmetic reads besides the sprite VM (Vita lane: finish_quad / prepare).
struct AnmManager;struct AnmRenderEnvironment;
// Model batch (TH10_MODEL_BATCH; picture only): inside StageRenderer::draw_objects the model quads of the 3D
// background (one draw each, 200 a frame in stage 6) are put into world space here and drawn as one
// list per texture and blend. Every other draw path flushes them first (AnmRenderer::flush, append).
extern "C" { extern unsigned th10_model_batch_quads,th10_model_batch_active,th10_model_batch; }
void model_batch_flush(AnmManager& manager,AnmRenderEnvironment& environment) noexcept;
void model_batch_add(AnmManager& manager,AnmRenderEnvironment& environment,void* texture,u32 blend,u32 filter,u32 color,const Matrix4& world,const Matrix4& uv) noexcept;
struct QuadInputs {Vec2 draw_offset;u32 tint_enabled,tint;RenderViewport viewport;};
struct AnmRenderEnvironment
#ifdef TH_NATIVE_PLATFORM
 : StateCommands
#endif
{
    AnmVertex* quad;
    const RenderViewport* viewport;
    AnmManager* global_manager=nullptr;
#ifndef TH_NATIVE_PLATFORM
    virtual void texture_stage(u32 stage,u32 state,u32 value)=0;
    void stage_state(u32 state,u32 value){texture_stage(0,state,value);}
    virtual void sampler_state(u32 stage,u32 state,u32 value)=0;
    virtual void render_state(u32 state,u32 value)=0;
#endif
    void texture_filter(bool point){
#ifdef TH_NATIVE_PLATFORM
        set_texture_filter(point?Filter::Nearest:Filter::Linear,point?Filter::Nearest:Filter::Linear);
#else
        sampler_state(0,5,point?1:2);sampler_state(0,6,point?1:2);
#endif
    }
    virtual void set_texture(void* texture)=0;
    virtual void vertex_format(LayoutParameter format)=0;
    virtual void draw_triangles(TopologyParameter primitive,u32 count,const void* vertices,u32 stride)=0;
    virtual void set_transform(MatrixParameter kind,const Matrix4& matrix)=0;
    virtual void stream_source(void* buffer,u32 stride)=0;
    virtual void draw_buffer(TopologyParameter primitive,u32 first,u32 count)=0;
    virtual i32 special_draw(AnmManager& manager,AnmVm& vm,u32 mode)=0;
};
struct AnmRenderer {
    AnmManager& manager;AnmRenderEnvironment& environment;
    static u32 axis_geometry(const AnmVm& vm,AnmVertex* quad,bool pixel_aligned) noexcept;
    static u32 rotated_geometry(const AnmVm& vm,AnmVertex* quad,u32 lane=0) noexcept;   // lane: sincos_float's table
    static void flipped_geometry(const AnmVm& vm,AnmVertex* quad) noexcept;
    static u32 modulate_channel(u32 color,u32 tint) noexcept;
    void flush();
    void apply_state(const AnmVm& vm);
    void apply_material(const AnmVm& vm);
    i32 append(const AnmVertex* quad) noexcept;
    void begin_frame() noexcept;
    i32 submit(const AnmVm& vm,u32 flags,bool flip_u=false);
    // submit() in two halves (Vita lane, TH10_DRAW_PAIR): finish_quad is the arithmetic on the quad
    // (offset, pixel alignment, UVs, bounds, colour; false = outside the viewport) and reads only
    // values that stay fixed while a list draws; emit is the texture/state batching and the append,
    // which must run in list order. prepare is draw() up to finish_quad: 0 = not drawn (quad
    // untouched), 1 = quad ready for emit, 2 = a mode that takes the whole draw(), 3 = outside the
    // viewport (quad written, nothing to emit).
    static QuadInputs quad_inputs(const AnmManager& manager,const RenderViewport& viewport) noexcept;
    static bool finish_quad(const QuadInputs& inputs,const AnmVm& vm,AnmVertex* quad,u32 flags,bool flip_u) noexcept;
    i32 emit(const AnmVm& vm,const AnmVertex* quad);
    // emit() from the two things it reads of the VM: the sprite's texture and the flags (blend, filter).
    i32 emit_keyed(void* texture,u32 vm_flags,const AnmVertex* quad);
    // A run of quads already laid out as triangle-list vertices (six a quad), drawn from where they are:
    // the pending batch goes first, the state is set as emit_keyed sets it, and nothing is copied into the batch buffer.
    void draw_run(void* texture,u32 vm_flags,const AnmVertex* vertices,u32 quads);
    static u32 prepare(const QuadInputs& inputs,const AnmVm& vm,AnmVertex* quad,u32 lane) noexcept;
    i32 draw_flipped(const AnmVm& vm);
    i32 submit_prebuilt(const AnmVm& vm,const AnmVertex* quad);
    i32 draw_color_mesh(const AnmVm& vm,const void* vertices,u32 count,bool fan);
    i32 draw_textured_fan(const AnmVm& vm,const void* vertices,u32 count);
    static i32 strip_uv(const AnmVm& vm,AnmVertex* vertices,i32 count,bool vertical) noexcept;
    i32 draw(AnmVm& vm);
#if defined(TH10_RENDER_FAST_BULLETS) && TH10_RENDER_FAST_BULLETS
    // th10_port: draw(vm) for the enemy bullet lists; mode 0 (axis, pixel
    // aligned) takes submit_pixel, every other mode the generic draw().
    i32 draw_fast(AnmVm& vm);
    i32 submit_pixel(const AnmVm& vm,u32 flags);
#endif
};
}
