#pragma once
#include "Textures.hpp"
namespace th10::browser {
struct TextureResample {
    static i32 point(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source) noexcept;
    static i32 triangle(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source,bool wrap_x=true,bool wrap_y=true,bool dither=false) noexcept;
#if TH10_FAST_TEXT
    // th10_port (TH10_FAST_TEXT): triangle() with the defaults (wrap, no
    // dither) for an input whose pixels outside `content` are all zero.
    static i32 triangle_content(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source,const TextureRect& content) noexcept;
    // The same result in two steps (2026-12): begin copies the input and starts the bands on the helper
    // threads when they are free (nullptr: not taken, call triangle_content); the output pixels are
    // complete when finish returns. The output memory must stay until then.
    struct ContentTask;
    // The edge fill (rows, box as RasterImage::fill_transparent_edges_box) on a copy of the input and then
    // triangle_content, queued for the helper threads. false: not taken (queue full, small content, helper
    // threads in other use, wrong formats): the caller does both itself. The output memory must stay until
    // content_queue_finish() has returned; nothing of a queued upload is in the output before that.
    static bool content_queue_add(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source,const TextureRect& content,u32 rows,const TextureRect& box) noexcept;
    static void content_queue_finish() noexcept;
    // Builds the coefficient tables of the dialogue text's sizes now (about 5 ms each on the Vita, otherwise at the first line of that size).
    static void prewarm_text_filters() noexcept;
#endif
};
#if TH10_TEXT_AUDIT
extern u64 text_audit_counts[8]; // unpacked, nonzero, multiply-adds, packed nonzero, packed zero
#endif
}
