#pragma once
// Native Vita implementation of the shared TH08/TH10/TH11 graphics contract.
// Put this directory before native/include and portable/sdl when building.
#include "GraphicsState.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <malloc.h>
#include <map>
#include <new>
#include <string>
#include <vector>

extern "C" void th10_note_alloc(uint32_t bytes, const void *result);
namespace touhou::sdl {
using u32 = uint32_t;
using i32 = int32_t;
using u8 = uint8_t;
using u16 = uint16_t;
using namespace touhou::graphics;
template<class T> struct SurfaceAllocator {
    using value_type = T;
    SurfaceAllocator() = default;
    template<class U> SurfaceAllocator(const SurfaceAllocator<U>&) {}
    T *allocate(size_t count) {
        void *p = memalign(64, count * sizeof(T));
        th10_note_alloc(u32(count * sizeof(T)), p);
        if (!p) { if (auto handler = std::get_new_handler()) handler(); std::abort(); }
        return static_cast<T *>(p);
    }
    void deallocate(T *p, size_t) { std::free(p); }
    template<class U> bool operator==(const SurfaceAllocator<U>&) const { return true; }
    template<class U> bool operator!=(const SurfaceAllocator<U>&) const { return false; }
};
#define TH10_SURFACE_ALLOCATOR touhou::sdl::SurfaceAllocator<touhou::sdl::u8>
struct Surface {
    u32 handle = 0, width = 0, height = 0;
    PixelFormat format = PixelFormat::Bgra8;
    u32 pitch = 0;
    u8 *data = nullptr;
    u32 size = 0, version = 0;
#if defined(TH10_TEXTURE_CLUT8) && TH10_TEXTURE_CLUT8
    u16 *palette = nullptr;
#endif
#if defined(TH10_TEXTURE_LAZY_EMPTY) && TH10_TEXTURE_LAZY_EMPTY
    bool uniform = false;
#endif
    bool render_target = false;
};
struct Viewport { u32 x = 0, y = 0, width = 640, height = 480; float min = 0, max = 1; };
struct Statistics {
    u32 calls = 0, batches = 0, uploadBytes = 0, readBytes = 0, frames = 0, presentations = 0,
        bufferReplacements = 0, bufferSubUpdates = 0, vertexUploadBytes = 0, directBytes = 0,
        copiedBytes = 0, layoutSetups = 0, textureBinds = 0, framebufferBinds = 0,
        programCompiles = 0, genericBatches = 0, resamples = 0;
};
struct State {
    PipelineState pipeline{};
    std::array<std::array<float, 16>, 4> matrix{};
    Viewport viewport{};
    u32 texture = 0, target = 0, depth = 0, stride = 0;
    VertexAttributes layout{};
    State();
};
struct GxmDevice;
struct RenderPipeline;
class Renderer : public StateCommands {
public:
    using Resolve = Surface(*)(void *, u32);
    Statistics stats{};
    State state{};
    bool defer = false;
    Renderer(int version, Resolve, void *);
    ~Renderer();
    bool initialize();
    void flush();
    void discard();
    bool commit();
    PipelineState &pipeline() override { return state.pipeline; }
    void transform(MatrixKind, const void *);
    void viewport(const Viewport &);
    void draw(Topology, u32 count, const void *, u32 stride, const void *indices = nullptr,
              IndexType = IndexType::UInt16);
    void draw_timed(Topology, u32 count, const void *, u32 stride, const void *, IndexType);
    void draw_batch(u32 count, const void *, u32 stride);
    void clear(u32 flags, u32 color, float depth, u32 stencil, const i32 *rects = nullptr, u32 count = 0);
    void copy(u32 source, const i32 *rect, u32 target, const i32 *point);
    bool resample(u32, const i32 *, u32, const i32 *, const float *, u32, u32);
    void read(u32);
    void release(u32);
    void present(u32);
    void prepare(u32);
    void preconvert(u32);
#if defined(TH10_FAST_TEXT_UPLOAD) && TH10_FAST_TEXT_UPLOAD
    bool write_rect(u32 id, const i32 *rectangle, const u8 *pixels, u32 pitch);
#if defined(TH10_STAGE_VERTICES) && TH10_STAGE_VERTICES
    // Room in the frame recorder's vertex memory for the caller to fill and then draw from without a copy; null: none.
    void *stage_vertices(u32 bytes);
#endif
#endif
    const char *error() const;
    int version;
    Resolve resolve;
    void *owner;
    uint64_t frame_hash = 0, presented_hash = 0;
    u32 frame_draws = 0, presented_draws = 0;
private:
    friend struct GxmDevice;
    friend struct RenderPipeline;
    GxmDevice *device = nullptr;
    RenderPipeline *async = nullptr;
    bool workerMode = false;
    u32 pending = 0;
    std::string failure;
};
Renderer *current();
void set_current(Renderer *);
}
extern "C" {
const touhou::sdl::Statistics *sdl_stats();
void sdl_defer(int);
int sdl_commit();
const char *sdl_error();
int sdl_version();
double sdl_ticks();
// windowed=0 -> full display stretch (default); windowed=1 -> 4:3 fit.
void touhou_vita_set_windowed(int windowed);
}
