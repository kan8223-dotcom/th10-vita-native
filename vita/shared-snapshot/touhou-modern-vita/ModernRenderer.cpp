// Native ARM adapter for the original modern-engine graphics contract
// (TH08 / TH10 / TH11 on the Vita).
//
// 2026-10-13: every draw goes through only the three fragment programs a real
// Vita has run correctly (shaders/proven_*.gxp: uniform colour, interpolated
// diffuse, texel * tint), planned by VitaDrawPlan (fog, per-vertex colours and
// the alpha test as several passes with fixed-function blending). The combine
// program (draw_f.gxp, 849 instructions) is never requested: it drew noise and
// stopped the GPU. See VITA_LESSONS_FROM_TH06.md.
//
// Resource bytes keep their original little-endian encoding; only this boundary
// converts them into the GXM core's RGBA byte layout.
#include "Renderer.hpp"
#include "GxmRenderer.hpp"
#include "ModernGxmRenderer.hpp"
#include "Platform.hpp"
#include "PipelineBlend.hpp"
#include "PixelCodec.hpp"
#include "VitaDrawInput.hpp"
#include "VitaAlphaCoverage.hpp"
#include "CoreRuntime.hpp"
#include "FrameWorker.hpp"
#include "FrameBreakdown.hpp"
#include "DisplayTiming.hpp"
#include "StrictVecMath.hpp"
#include "ReferencedVertexRange.hpp"
#if defined(TH08_MASK_PREPARED_INTERVALS) && TH08_MASK_PREPARED_INTERVALS
#include "MaskPreparedIntervalSelftest.hpp"
#endif
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
#include "VertexPreparation.hpp"
#endif
#if defined(TH08_OUTSIDE_BATCH_BENCH) && TH08_OUTSIDE_BATCH_BENCH
#include "DepthOutsideBenchmark.hpp"
#endif
#if defined(TH08_AOS_BENCH) && TH08_AOS_BENCH
#include "AosBenchmark.hpp"
#endif
#if defined(TH08_COPY_BENCH) && TH08_COPY_BENCH
#include "CopyBenchmark.hpp"
#endif
#if defined(TH08_MLA_BENCH) && TH08_MLA_BENCH
#include "MlaBenchmark.hpp"
#endif
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
#include "MaskWorkerSelftest.hpp"
#endif
#if defined(TH08_INTEGER_INSIDE_TEST) && TH08_INTEGER_INSIDE_TEST
#include "DepthOutside.hpp"
#endif
#if defined(TH08_BARY_BENCH) && TH08_BARY_BENCH
#include "BaryBenchmark.hpp"
#endif
#include <psp2/kernel/processmgr.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <memory>
#include <atomic>
#include <string>
// Time the game thread spent waiting for the render slot (diagnostic; read by the title's tick log).
static unsigned long long producerWaitTotalUs=0;
extern "C" unsigned long long touhou_vita_producer_wait_us(){return producerWaitTotalUs;}
// The render worker's time inside its draws for the last finished frame (wall time on its core).
static unsigned lastFrameDrawUs=0;
extern "C" unsigned touhou_vita_render_draw_us(){return __atomic_load_n(&lastFrameDrawUs,__ATOMIC_RELAXED);}
extern "C" int touhou_vita_windowed();
extern "C" unsigned long long touhou_vita_slept_us();
extern "C" __attribute__((weak)) void th10_note_alloc(uint32_t,const void*) {}
namespace touhou::sdl {
namespace {
using touhou::vitaplan::Planner;
using touhou::vitaplan::Pass;
static_assert(sizeof(touhou::vitaplan::Vertex)==sizeof(touhou::vita::Vertex),"planner vertex layout");
static_assert(offsetof(touhou::vitaplan::Vertex,diffuse)==offsetof(touhou::vita::Vertex,diffuse)&&offsetof(touhou::vitaplan::Vertex,uv)==offsetof(touhou::vita::Vertex,uv)&&
              offsetof(touhou::vitaplan::Vertex,specular)==offsetof(touhou::vita::Vertex,specular)&&offsetof(touhou::vitaplan::Vertex,fog)==offsetof(touhou::vita::Vertex,fog),"planner vertex layout");
Renderer* active=nullptr;
constexpr std::array<float,16> identity{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
using namespace vita_pixel;
inline unsigned long long now(){return sceKernelGetProcessTimeWide();}
// The clock call costs about 0.75 us (measured on the device) and a draw took a dozen of them for the
// per-part timers: those read 0 unless the build asks for them (TOUHOU_DRAW_TIMERS); a draw's own
// start and end stay (the game's lane share follows the renderer's draw time).
#if defined(TOUHOU_DRAW_TIMERS) && TOUHOU_DRAW_TIMERS
inline unsigned long long tnow(){return sceKernelGetProcessTimeWide();}
#else
inline unsigned long long tnow(){return 0;}
#endif
void rgba(u32 c,float* v){v[0]=float((c>>16)&255)/255;v[1]=float((c>>8)&255)/255;v[2]=float(c&255)/255;v[3]=float(c>>24)/255;}
struct Image {vita2d_texture* texture=nullptr;u32 width=0,height=0,version=~0u;bool rendered=false,target=false,opaque=false,alphaOpaque=false;
    touhou::vitaplan::AlphaCoverage coverage;
    // Texels passing the alpha test (for depth through them only), per (compare, texel reference),
    // built from the texture memory on first need.
    std::shared_ptr<std::map<u32,touhou::vitaplan::AlphaMask>> masks;u32 maskVersion=~0u;
    std::vector<u8> alphaPlane;u32 alphaPlaneVersion=~0u;};
const touhou::vitaplan::AlphaMask* maskFor(void* user,std::uint8_t compare,std::uint32_t texelRef){
    Image& image=*static_cast<Image*>(user);
    if(!image.masks)image.masks=std::make_shared<std::map<u32,touhou::vitaplan::AlphaMask>>();
    if(image.maskVersion!=image.version){image.masks->clear();image.maskVersion=image.version;}
    auto& m=(*image.masks)[(u32(compare)<<16)|texelRef];
    if(!m.width){
        const unsigned long long start=now();
        // Read once from the texture memory (the CPU wrote it; the GPU only samples non-target textures).
        if(image.alphaPlaneVersion==image.version&&!image.alphaPlane.empty())
            m.build(image.alphaPlane.data(),image.width,image.width,image.height,compare,texelRef,1);
        else
            m.build(static_cast<const u8*>(vita2d_texture_get_datap(image.texture)),vita2d_texture_get_stride(image.texture),image.width,image.height,compare,texelRef);
        touhou_vita_log("[Vita renderer] alpha mask %ux%u compare=%u texel_ref=%u rects=%u ms=%.1f\n",image.width,image.height,unsigned(compare),unsigned(texelRef),unsigned(m.rects.size()),(now()-start)/1000.0);
    }
    return &m;
}
struct Depth {touhou::modernvita::DepthBuffer* buffer=nullptr;u32 width=0,height=0;bool sixteenBit=false;};
SceGxmBlendFactor gxmFactor(touhou::vitaplan::Factor f){
    static const SceGxmBlendFactor map[]={SCE_GXM_BLEND_FACTOR_ZERO,SCE_GXM_BLEND_FACTOR_ONE,SCE_GXM_BLEND_FACTOR_SRC_COLOR,SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        SCE_GXM_BLEND_FACTOR_SRC_ALPHA,SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,SCE_GXM_BLEND_FACTOR_DST_ALPHA,SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        SCE_GXM_BLEND_FACTOR_DST_COLOR,SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR,SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE};
    return map[u32(f)<11?u32(f):1];
}
SceGxmBlendFunc gxmEquation(touhou::vitaplan::Equation e){
    static const SceGxmBlendFunc map[]={SCE_GXM_BLEND_FUNC_ADD,SCE_GXM_BLEND_FUNC_SUBTRACT,SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT,SCE_GXM_BLEND_FUNC_MIN,SCE_GXM_BLEND_FUNC_MAX};
    return map[u32(e)<5?u32(e):0];
}
uint32_t gxmMask(u8 m){   // planner bits R=1 G=2 B=4 A=8 -> SDK bits (A=1 R=2 G=4 B=8, checked on a real Vita)
    return (m&1?SCE_GXM_COLOR_MASK_R:0)|(m&2?SCE_GXM_COLOR_MASK_G:0)|(m&4?SCE_GXM_COLOR_MASK_B:0)|(m&8?SCE_GXM_COLOR_MASK_A:0);
}
SceGxmPrimitiveType gxmPrimitive(touhou::vitaplan::Topology t){
    static const SceGxmPrimitiveType map[]={SCE_GXM_PRIMITIVE_POINTS,SCE_GXM_PRIMITIVE_LINES,SCE_GXM_PRIMITIVE_LINES,SCE_GXM_PRIMITIVE_TRIANGLES,SCE_GXM_PRIMITIVE_TRIANGLE_STRIP,SCE_GXM_PRIMITIVE_TRIANGLE_FAN};
    return map[u32(t)<6?u32(t):3];
}
// Whole-surface conversion to RGBA8. 16-bit formats go through a 64K-entry table per format.
struct Converter {
    std::unique_ptr<u32[]> tables[16];
    const u32* table(PixelFormat f){
        auto& t=tables[u32(f)&15];
        if(!t){t.reset(new u32[65536]);for(u32 n=0;n<65536;++n){const u8 bytes[2]={u8(n),u8(n>>8)};const u32 c=decode(bytes,f);t[n]=((c>>16)&255)|(c&0xff00u)|((c&255)<<16)|(c&0xff000000u);}}
        return t.get();
    }
    void convert(const u8* data,u32 pitch,u32 width,u32 height,PixelFormat format,u8* out){
        const u32 bytes=bpp(format);
        for(u32 y=0;y<height;++y){
            const u8* p=data+size_t(y)*pitch;u32* o=reinterpret_cast<u32*>(out+size_t(y)*width*4);
            if(format==PixelFormat::Bgra8){for(u32 x=0;x<width;++x,p+=4)o[x]=u32(p[2])|(u32(p[1])<<8)|(u32(p[0])<<16)|(u32(p[3])<<24);}
            else if(format==PixelFormat::Bgrx8){for(u32 x=0;x<width;++x,p+=4)o[x]=u32(p[2])|(u32(p[1])<<8)|(u32(p[0])<<16)|0xff000000u;}
            else if(bytes==2&&format!=PixelFormat::LuminanceAlpha8
#if defined(TH15_VITA)
                    &&format!=PixelFormat::Argb8332
#endif
            ){const u32* t=table(format);for(u32 x=0;x<width;++x,p+=2)o[x]=t[u32(p[0])|(u32(p[1])<<8)];}
            else for(u32 x=0;x<width;++x,p+=bytes){const u32 c=decode(p,format);o[x]=((c>>16)&255)|(c&0xff00u)|((c&255)<<16)|(c&0xff000000u);}
        }
    }
};
// Optional ux0:data/touhou/THxxV0000/vita-shots.txt: frames to write as raw RGBA8
// (the presented 640x480 game image, top row first) to shots/, before they are
// shown. Entries: "N" (presented frame number, counted from 1 like the PC
// reference) or "S:F" (stage S, stage frame F, from touhou_vita_frame_info).
struct ShotList {
    std::vector<unsigned> frames;std::vector<std::pair<int,unsigned>> stageFrames;
    void load(){
        FILE* f=std::fopen("vita-shots.txt","rb");if(!f)return;
        char word[64];
        while(std::fscanf(f,"%63s",word)==1){int st;unsigned fr;if(std::sscanf(word,"%d:%u",&st,&fr)==2)stageFrames.emplace_back(st,fr);else if(std::sscanf(word,"%u",&fr)==1)frames.push_back(fr);}
        std::fclose(f);
        if(!empty()){touhou_vita_mkdir("shots");touhou_vita_log("[Vita shots] requested frames=%u stage_frames=%u\n",unsigned(frames.size()),unsigned(stageFrames.size()));}
    }
    bool empty()const{return frames.empty()&&stageFrames.empty();}
};
thread_local int frameStage=-1;
thread_local unsigned frameStageFrame=0;
thread_local bool spritePhase=false;
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
thread_local const touhou::vitaplan::PreparedVertexDraw* preparedVertexDraw=nullptr;
#endif
}
struct GxmDevice {
    Renderer& renderer;touhou::modernvita::Device gpu;std::map<u32,Image> images;std::map<u32,Depth> depths;Image white;
    std::vector<u8> transfer;std::vector<touhou::vitaplan::Vertex> vertices;Planner planner;Converter converter;ShotList shots;
    touhou::vitaplan::VertexInputWorkspace inputWorkspace;
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
    touhou::vitacore::FrameWorker maskWorker;
#endif
    struct PendingDepth {
        std::vector<touhou::vitaplan::Vertex> vertices;
        touhou::vitaplan::Input input;
        State state;
        u32 texture, target;
    };
    std::vector<PendingDepth> pendingDepth;
    unsigned long long deferredDepth=0,flushedDepth=0,droppedDepth=0;
    bool insideDraw=false;
    std::map<std::pair<u32,u32>,vita2d_texture*> copyTargets;   // reused temporaries for a copy within one surface
    bool diagnostics=false,depthMasks=true;u32 copyCalls=0,readCalls=0;
    // Per-frame and per-window costs (logged on slow frames and every 600 frames).
    struct Window { unsigned long long drawUs=0,planUs=0,issueUs=0,maskStageUs=0,vertexConvertUs=0,helperVertexUs=0,helperVertexWaitUs=0,coverageUs=0,convertUs=0,uploadBytes=0,frameUs=0,busyUs=0,worstFrameUs=0,worstBusyUs=0,presentUs=0,presentFenceUs=0,primaryStageBytes=0,omittedStageBytes=0;u32 frames=0,gameDraws=0,passes=0,uploads=0,unstaged=0,preparedDraws=0; };
    Window frame,window;
    unsigned fragmentDraws=0,fragmentFogDraws=0,fragmentFallbacks=0;
#if defined(TOUHOU_STATE_CENSUS) && TOUHOU_STATE_CENSUS
    std::map<std::string,std::pair<unsigned,unsigned>> census;   // draw state -> draws, vertices (diagnostic)
#endif
    unsigned long long lastPresentUs=0,lastSlept=0;
    touhou::modernvita::Device::Statistics lastStats{},windowStats{};
    touhou::vitacore::DisplayTiming displayWindow{};
    explicit GxmDevice(Renderer& r):renderer(r){}
    ~GxmDevice(){
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
        maskWorker.stop();planner.setMaskWorker(nullptr);
#endif
        gpu.finish();for(auto& entry:images)gpu.destroyTexture(entry.second.texture);for(auto& entry:depths)gpu.destroyDepth(entry.second.buffer);for(auto& t:copyTargets)gpu.destroyTexture(t.second);gpu.destroyTexture(white.texture);}
    bool fail(const char* message){if(renderer.failure.empty()){renderer.failure=message&&*message?message:"native GXM operation failed";touhou_vita_log("[Vita renderer] error: %s frame=%u\n",renderer.failure.c_str(),renderer.stats.frames);touhou_vita_log_flush();}return false;}
    bool checked(bool result){return result||fail(gpu.error());}
    bool initialize(){
        touhou_vita_log("[Vita renderer] initializing GXM (proven programs only)\n");
        const bool mathOK=touhou::strictvec::selftest();
        touhou_vita_log("[Vita math] strict position SIMD/scalar selftest 20000 cases passed=%d\n",int(mathOK));
        if(!mathOK)return fail("strict SIMD/scalar math selftest mismatch; stop before rendering");
#if defined(TH08_COLOUR_WORD_COMPARE) && TH08_COLOUR_WORD_COMPARE
        const bool colourBitsOK=touhou::colourbits::selftest();
        touhou_vita_log("[Vita math] core=%d colour_word_selftest=20000 passed=%d raw_bits_exact=1\n",sceKernelGetCpuId(),int(colourBitsOK));
        if(!colourBitsOK)return fail("exact colour word comparison mismatch; stop before rendering");
#endif
#if defined(TH08_MASK_PREPARED_INTERVALS) && TH08_MASK_PREPARED_INTERVALS
        const bool intervalOK=touhou::maskchunk::preparedIntervalSelftest();
        touhou_vita_log("[Vita mask proof] core=%d prepared_intervals_selftest=20000 passed=%d old_float_classification_exact=1 output_positions_unchanged=1\n",sceKernelGetCpuId(),int(intervalOK));
        if(!intervalOK)return fail("prepared interval proof mismatch; stop before rendering");
#endif
#if defined(TH08_BACKEND_O3) && TH08_BACKEND_O3
        touhou_vita_log("[Vita render] private_graphics_O3=1 engine_audio_platform_O2=1 fast_math=0 fp_contract_off=1\n");
#endif
#if defined(TH08_MASK_ALPHA_ONLY) && TH08_MASK_ALPHA_ONLY
        const bool alphaOK=touhou::vitaplan::maskAlphaSelftest();
        touhou_vita_log("[Vita math] mask_alpha_only_selftest=100000 passed=%d colour_evaluation_unchanged=1\n",int(alphaOK));
        if(!alphaOK)return fail("mask alpha-only differs from generic multiplier; stop before rendering");
#endif
#if defined(TH08_BARY_AOS4) && TH08_BARY_AOS4
        touhou_vita_log("[Vita math] bary_aos4_mul3_add2=1 ieee_fallback_preserved=1 no_fma=1\n");
#endif
#if defined(TH08_MASK_DIRECT_INSIDE) && TH08_MASK_DIRECT_INSIDE
        touhou_vita_log("[Vita mask] certified_inside_direct_cpu_output=1 gpu_staging_unchanged=1\n");
#endif
#if defined(TH08_STAGE_REFERENCED_RANGES) && TH08_STAGE_REFERENCED_RANGES
        touhou_vita_log("[Vita staging] contiguous_referenced_enclosures=1 active_pass_bytes_order_unchanged=1\n");
#endif
#if defined(TH08_COVERAGE_BOUNDS) && TH08_COVERAGE_BOUNDS
        const bool coverageBoundsOK=touhou::vitaplan::alphaCoverageBoundsSelftest();
        touhou_vita_log("[Vita opacity] conversion_fused_bounds=1 vertex_bytes_unchanged=1 selftest=2000 passed=%d\n",int(coverageBoundsOK));
        if(!coverageBoundsOK)return fail("fused opacity bounds mismatch; stop before rendering");
#endif
#if defined(TH08_OUTSIDE_BATCH_BENCH) && TH08_OUTSIDE_BATCH_BENCH
        const bool batchOK=touhou::depthbatch::benchmark([]{return touhou_vita_time_us();},touhou_vita_log);
        touhou_vita_log("[Vita outside batch bench] experiment_passed=%d rendering_clip_unchanged=1\n",int(batchOK));
#endif
#if defined(TH08_AOS_BENCH) && TH08_AOS_BENCH
        const bool aosOK=touhou::strictvec::benchmarkAos4([]{return touhou_vita_time_us();},touhou_vita_log);
        touhou_vita_log("[Vita AoS4 bench] experiment_passed=%d rendering_bary_unchanged=1\n",int(aosOK));
#endif
#if defined(TH08_MATRIX_MLA) && TH08_MATRIX_MLA
        touhou_vita_log("[Vita math] matrix_batch_nonfused_mla=1 interleaved_points=4 ieee_fallback_preserved=1\n");
#endif
#if defined(TH08_COPY_BENCH) && TH08_COPY_BENCH
        const bool copyOK=touhou::exactcopy::benchmark([]{return touhou_vita_time_us();},touhou_vita_log);
        touhou_vita_log("[Vita copy bench] experiment_passed=%d rendering_copy_unchanged=1\n",int(copyOK));
#endif
#if defined(TH08_SLOW_LOG_INTEGER) && TH08_SLOW_LOG_INTEGER
        touhou_vita_log("[Vita log] slow_frame_time_units=integer_us thresholds_unchanged=1 all_slow_frames_retained=1\n");
#endif
#if defined(TH08_MLA_BENCH) && TH08_MLA_BENCH
        const bool mlaOK=touhou::strictvec::benchmarkMla([]{return touhou_vita_time_us();},touhou_vita_log);
        touhou_vita_log("[Vita MLA bench] experiment_passed=%d rendering_unchanged=1\n",int(mlaOK));
#endif
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
        const unsigned controls=touhou::vitacore::mathControls();
        if(!maskWorker.start([controls]{
            if(!touhou::vitacore::bind("mask-numeric-helper",2))return false;
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
            // Keep both helpers in the SDK's established low-priority band:
            // audio160 > current-frame mask190 > next-frame vertices191.
            if(sceKernelChangeThreadPriority(sceKernelGetThreadId(),190)<0)return false;
#endif
            // pthread's inherited priority 191 is lower than both existing
            // BGM reader/mixer priorities 160. Do not promote this helper.
            SceKernelThreadInfo info{};info.size=sizeof(info);
            if(sceKernelGetThreadInfo(sceKernelGetThreadId(),&info)<0||info.currentPriority<=160)return false;
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
            if(info.currentPriority!=190)return false;
#endif
            touhou::vitacore::inheritMathControls(controls);
            const bool ok=touhou::vitacore::mathControls()==controls&&touhou::strictvec::selftest();
            touhou_vita_log("[Vita mask worker] core=%d priority=%d audio_priority=160 controls=%08x strict_selftest=%d gxm_calls=0 rng_calls=0\n",
                sceKernelGetCpuId(),info.currentPriority,touhou::vitacore::mathControls(),int(ok));
#if defined(TH08_MASK_PREPARED_INTERVALS) && TH08_MASK_PREPARED_INTERVALS
            const bool intervalOK=touhou::maskchunk::preparedIntervalSelftest();
            touhou_vita_log("[Vita mask proof] core=%d prepared_intervals_selftest=20000 passed=%d old_float_classification_exact=1 output_positions_unchanged=1\n",sceKernelGetCpuId(),int(intervalOK));
            return ok&&intervalOK;
#else
            return ok;
#endif
        },[]{}))return fail("numeric mask helper affinity/priority/math selftest failed");
        const bool workerOK=touhou::vitaplan::maskWorkerSelftest(maskWorker,+[]()->std::uint64_t{return now();});
        touhou_vita_log("[Vita mask worker] serial_parallel_output_selftest=64 passed=%d\n",int(workerOK));
        if(!workerOK)return fail("numeric mask helper differs from serial output; stop before rendering");
#if (defined(TH08_MASK_BALANCE) && TH08_MASK_BALANCE) || (defined(TH08_MASK_PHASES) && TH08_MASK_PHASES)
        planner.setMaskWorker(&maskWorker,+[]()->std::uint64_t{return now();});
#else
        planner.setMaskWorker(&maskWorker);
#endif
#endif
#if defined(TH08_INTEGER_INSIDE_TEST) && TH08_INTEGER_INSIDE_TEST
        const bool outsideOK=touhou::depthoutside::selftest();
        touhou_vita_log("[Vita math] integer viewport comparison selftest 16000 cases passed=%d (rounding/FZ/DN and exception flags)\n",int(outsideOK));
        if(!outsideOK)return fail("integer viewport comparison mismatch; stop before rendering");
#endif
#if defined(TH08_BARY_BENCH) && TH08_BARY_BENCH
        touhou_vita_log("[Vita bary bench] executing_core=%d\n",sceKernelGetCpuId());
        if(!touhou::strictvec::benchmark([](){return touhou_vita_time_us();},touhou_vita_log))
            return fail("barycentric benchmark variants differ; stop before rendering");
#endif
        if(FILE* marker=std::fopen("vita-render-stats.txt","rb")){diagnostics=true;std::fclose(marker);}
        // A/B switch: vita-no-depth-mask.txt -> alpha-tested draws write depth over the whole quad again.
        if(FILE* marker=std::fopen("vita-no-depth-mask.txt","rb")){depthMasks=false;std::fclose(marker);touhou_vita_log("[Vita renderer] depth masks off (vita-no-depth-mask.txt)\n");}
        // Without the proven programs the core would fall back to the combine program: refuse instead.
        for(const char* name:{"app0:/shaders/proven_uniform_f.gxp","app0:/shaders/proven_diffuse_f.gxp","app0:/shaders/proven_tint_f.gxp"}){
            FILE* f=std::fopen(name,"rb");if(!f){touhou_vita_log("[Vita renderer] missing %s\n",name);return fail("proven fragment programs missing from the package");}std::fclose(f);
        }
        if(!checked(gpu.initialize()))return false;
#if defined(TH08_FRAGMENT_PIPELINE) && TH08_FRAGMENT_PIPELINE
        if(!checked(gpu.initializeFragments()))return false;
        touhou_vita_log("[Vita fragment] pipeline=1 alpha_test=fragment fog_clamp=fragment cpu_fog_split=0 cpu_alpha_mask=0 specialised_state_only=1\n");
#endif
#if defined(TH08_VITA) && defined(TH08_COARSE_GXM_TIMING) && TH08_COARSE_GXM_TIMING
        touhou_vita_log("GXM timing mode fine_draw_clocks=0 whole_draw_clocks=1 frame_clocks=1 gpu_fence_clocks=1\n");
#endif
        const unsigned pixelClip=gpu.probePixelClip();
        if(*gpu.error())return fail(gpu.error());
        touhou_vita_log("[Vita clip probe] measured support flags=%u colour_only_adopted=%u depth_cpu_only=1\n",pixelClip,pixelClip&1);
        gpu.enableColourClip(pixelClip&1);
        if(FILE* f=std::fopen("vita-no-vblank.txt","rb")){std::fclose(f);vita2d_set_vblank_wait(0);touhou_vita_log("[Vita display] diagnostic VBlank disabled; normal baseline remains VBlank enabled\n");}
        touhou_vita_log("[Vita display] fence wait is not a pure GPU execution timer; display-callback VBlank time overlaps renderer\n");
        white.texture=gpu.createTexture(1,1);white.width=white.height=1;
        const u8 bytes[]={255,255,255,255};const bool ok=white.texture&&checked(gpu.upload(white.texture,bytes,4));
        shots.load();
        touhou_vita_log("[Vita renderer] initialized=%d\n",int(ok));return ok;
    }
    Image* image(u32 id,bool target=false){
        if(!id)return &white;
        const auto surface=renderer.resolve(renderer.owner,id);
        if(!surface.width||!surface.height){fail("unresolved or empty surface");return nullptr;}
        auto& out=images[surface.handle];
        const bool renderTarget=target||surface.render_target;
        if(out.texture&&(out.version!=surface.version||out.width!=surface.width||out.height!=surface.height||(renderTarget&&!out.target)))
            for(const auto& pending:pendingDepth)if(pending.texture==surface.handle||pending.target==surface.handle){flushPendingDepth();break;}
        if(out.texture&&(out.width!=surface.width||out.height!=surface.height||(renderTarget&&!out.target))){gpu.destroyTexture(out.texture);out=Image{};}
        if(!out.texture){out.texture=gpu.createTexture(surface.width,surface.height,renderTarget);if(!out.texture){fail(gpu.error());return nullptr;}out.width=surface.width;out.height=surface.height;out.target=renderTarget;out.opaque=touhou::vitaplan::formatOpaque(surface.format);
            if(renderTarget&&out.opaque){   // X-format targets keep alpha 1 (a new texture reads as 0)
                const float black[]={0,0,0,1};if(!checked(gpu.target(out.texture))||!checked(gpu.clear(true,false,black,1)))return nullptr;
            }
        }
        out.opaque=touhou::vitaplan::formatOpaque(surface.format);
        if(out.version!=surface.version){
            // A GPU copy anticipates the owner version bump. A draw/clear does
            // not change the owner version, so stale CPU backing stays unused.
            if(surface.data){
                const unsigned long long start=now();
                transfer.resize(size_t(out.width)*out.height*4);
                converter.convert(surface.data,surface.pitch,out.width,out.height,surface.format,transfer.data());
                // RGBA atlases/JPEG backgrounds may have an alpha-capable format but
                // every actual texel has alpha 255. Recognize that exact property;
                // they need neither an alpha-test mask nor scratch alpha passes.
                if(!renderTarget&&!out.opaque)out.coverage.build(transfer.data(),out.width*4,out.width,out.height);
                out.alphaOpaque=!renderTarget&&(out.opaque||out.coverage.allOpaque());
                // Retain only alpha from the already-cached CPU conversion, not
                // another RGBA copy. Threshold changes must not repeatedly read
                // uncached GPU texture memory. Large images retain the old path.
                const size_t alphaPixels=size_t(out.width)*out.height;
                if(!renderTarget&&!out.alphaOpaque&&alphaPixels<=1024u*1024u){
                    out.alphaPlane.resize(alphaPixels);
                    for(size_t i=0;i<alphaPixels;++i)out.alphaPlane[i]=transfer[i*4+3];
                    out.alphaPlaneVersion=surface.version;
                }else{out.alphaPlane.clear();out.alphaPlaneVersion=~0u;}
                frame.convertUs+=now()-start;
                if(!checked(gpu.upload(out.texture,transfer.data(),out.width*4)))return nullptr;
                renderer.stats.uploadBytes+=out.width*out.height*4;++renderer.stats.bufferSubUpdates;
                frame.uploadBytes+=size_t(out.width)*out.height*4;++frame.uploads;
            }
            out.version=surface.version;out.rendered=false;
        }
        return &out;
    }
    // A rectangle of a CPU-owned texture changed (owner version old -> the resolved one): convert and upload
    // that rectangle only and keep what image() derives from the texels current. false: nothing was done,
    // and the next image() takes the whole surface as before.
    bool imageRect(u32 id,u32 oldVersion,const i32* r){
        const auto surface=renderer.resolve(renderer.owner,id);
        auto it=images.find(surface.handle);if(it==images.end())return false;auto& out=it->second;
        if(!out.texture||out.target||surface.render_target||out.rendered||out.version!=oldVersion||out.width!=surface.width||out.height!=surface.height||!surface.data)return false;
        if(out.opaque||out.alphaOpaque||out.alphaPlane.empty()||out.alphaPlaneVersion!=oldVersion)return false;
        const u32 x=u32(r[0]),y=u32(r[1]),w=u32(r[2]-r[0]),h=u32(r[3]-r[1]);
        for(const auto& pending:pendingDepth)if(pending.texture==surface.handle||pending.target==surface.handle){flushPendingDepth();break;}
        const unsigned long long start=now();
        transfer.resize(size_t(w)*h*4);
        converter.convert(surface.data+size_t(y)*surface.pitch+size_t(x)*bpp(surface.format),surface.pitch,w,h,surface.format,transfer.data());
        for(u32 row=0;row<h;++row){auto* alpha=out.alphaPlane.data()+size_t(y+row)*out.width+x;const u8* from=transfer.data()+size_t(row)*w*4;for(u32 i=0;i<w;++i)alpha[i]=from[i*4+3];}
        out.coverage.buildAlpha(out.alphaPlane.data(),out.width,out.width,out.height);
        out.alphaOpaque=out.coverage.allOpaque();
        frame.convertUs+=now()-start;
        if(!checked(gpu.upload(out.texture,transfer.data(),w*4,int(x),int(y),int(w),int(h))))return false;
        renderer.stats.uploadBytes+=w*h*4;++renderer.stats.bufferSubUpdates;frame.uploadBytes+=size_t(w)*h*4;++frame.uploads;
        out.version=surface.version;out.alphaPlaneVersion=surface.version;
        return true;
    }
    touhou::modernvita::DepthBuffer* depth(u32 id,u32 width,u32 height){
        if(!id)return nullptr;const auto surface=renderer.resolve(renderer.owner,id);
        if(surface.format!=PixelFormat::Depth16&&surface.format!=PixelFormat::Depth24&&surface.format!=PixelFormat::Depth24Stencil8){fail("invalid depth surface format");return nullptr;}
        auto& out=depths[surface.handle];const bool sixteen=surface.format==PixelFormat::Depth16;
        if(!out.buffer){
            // Color atlases may be 512 pixels tall even when the original
            // logical depth description says 480. Tile stores cover the target
            // extent, so reserve the same safe shared extent as the PS3 port.
            out.width=std::max({2048u,surface.width,width});out.height=std::max({2048u,surface.height,height});out.sixteenBit=sixteen;
            out.buffer=gpu.createDepth(out.width,out.height,sixteen);if(!out.buffer){fail(gpu.error());return nullptr;}
            if(diagnostics)touhou_vita_log("[Vita depth] handle=%u %ux%u bits=%u shared attachment\n",id,out.width,out.height,sixteen?16:24);
        }else if(out.width<width||out.height<height||out.sixteenBit!=sixteen){fail("depth resize would discard live shared depth");return nullptr;}
        return out.buffer;
    }
    Image* target(){auto* out=image(renderer.state.target,true);if(!out)return nullptr;auto* z=depth(renderer.state.depth,out->width,out->height);
        const unsigned long long t0=tnow();if((renderer.state.depth&&!z)||!checked(gpu.target(out->texture,z)))return nullptr;const unsigned long long t1=tnow();
        const auto& v=renderer.state.viewport;gpu.viewport(v.x,v.y,v.width,v.height,v.min,v.max);probeUs[3]+=tnow()-t1;probeTarget+=t1-t0;
        if(tnow()-t0>3000&&probeNotes<3){++probeNotes;touhou_vita_log("GXM long target frame=%u switch_ms=%.1f viewport_ms=%.1f target=%ux%u viewport=%u,%u %ux%u draws_so_far=%u\n",renderer.stats.frames,(t1-t0)/1000.0,(tnow()-t1)/1000.0,out->width,out->height,v.x,v.y,v.width,v.height,frame.gameDraws);}
        return out;}
    void draw(Topology topology,u32 primitives,const void* data,u32 stride,const void* indices,IndexType indexType){
        if(!renderer.failure.empty()||!data||!primitives)return;
        struct DrawScope {bool& flag;explicit DrawScope(bool& f):flag(f){flag=true;}~DrawScope(){flag=false;}} scope(insideDraw);
        const unsigned long long start=now();
        const auto& s=renderer.state;const auto& p=s.pipeline;
        // Resolve the source before changing targets; a source upgrade/upload
        // must not accidentally restart the destination tile scene.
        const unsigned long long resolveStart=tnow();
        auto* texture=image(s.texture);const unsigned long long resolveMid=tnow();auto* output=target();probeUs[0]+=resolveMid-resolveStart;probeUs[1]+=tnow()-resolveMid;if(!texture||!output)return;
        if(texture==output){fail("render target feedback is unsupported");return;}
        touhou::vitaplan::Topology vt;
        const bool textured=s.texture!=0;
#if defined(TH08_COVERAGE_BOUNDS) && TH08_COVERAGE_BOUNDS
        inputWorkspace.collectCoverage=textured&&!texture->opaque&&!texture->alphaOpaque&&!texture->target;
#endif
        const auto vertexStart=tnow();u32 convertedCount=0;
#if defined(TOUHOU_DIRECT_SCREEN_STAGE) && TOUHOU_DIRECT_SCREEN_STAGE && defined(TH08_FRAGMENT_PIPELINE) && TH08_FRAGMENT_PIPELINE
        // Sprites (screen-space triangle lists without indices and without specular) are converted
        // once, straight into the GPU's vertex staging as 40-byte records, four per quad; the draw
        // below uses them there. Anything else, a draw the planner has to clip, and fragment
        // programs that read fog take the usual arrays (converted again further down).
        touhou::vitaplan::SpriteVertex* direct=nullptr;touhou::vitaplan::SpriteFacts directFacts;bool directQuads=false,directRaw=false;u32 directCount=0;touhou::vitaplan::Vertex directAlpha{};
        {const auto& l=s.layout;const u32 n=primitives*3u;const auto absent=touhou::graphics::VertexAttributes::absent;
            if(l.screen&&!indices&&topology==Topology::Triangles&&n<=48000u&&stride>=16u&&!(stride&3)&&!(reinterpret_cast<std::uintptr_t>(data)&3)&&pendingDepth.empty()
               &&l.specular==absent&&(l.diffuse==absent||(!(l.diffuse&3)&&l.diffuse+4<=stride))&&(l.uv==absent||(!(l.uv&3)&&l.uv+8<=stride))){
                {   // DIAGNOSTIC (vita-skip-sprites.txt; wrong picture): sprites are not converted or drawn, to see what their cost buys.
                    static int skip=-1;if(skip<0){skip=0;if(FILE* f=std::fopen("vita-skip-sprites.txt","rb")){std::fclose(f);skip=1;touhou_vita_log("[Vita draws] DIAGNOSTIC sprites skipped\n");}}
                    if(skip){frame.drawUs+=now()-start;++frame.gameDraws;return;}}
#if defined(TH10_RAW_SPRITES) && TH10_RAW_SPRITES
                // The game's own 28-byte vertices (rhw 1 throughout) go to the GPU as they are, and
                // shaders/th10_sprite_v.gxp does the viewport arithmetic: the render thread only checks the
                // rhw words and copies. What the conversion would have learnt is assumed the costly way round
                // (texels not known opaque, some vertex outside the viewport), so this is only for a draw that
                // writes no depth under the hardware colour clip; describe() below still decides the program.
                {static int raw=-1;if(raw<0){raw=gpu.rawSpritesReady()?1:0;if(FILE* f=std::fopen("vita-no-raw-sprites.txt","rb")){std::fclose(f);raw=0;}touhou_vita_log("[Vita draws] raw sprite vertices=%d\n",raw);}
                    {static unsigned seen=0,layoutOk=0,clipOk=0,logged=0;++seen;if(stride==28u&&l.diffuse==16u&&l.uv==20u&&textured){++layoutOk;if(gpu.colourClipActive())++clipOk;}
                        if(seen>=20000&&logged<6){++logged;touhou_vita_log("[Vita draws] raw sprite census: sprite draws=%u layout=%u clip=%u taken=%u (stride %u diffuse %u uv %u)\n",seen,layoutOk,clipOk,rawTaken,unsigned(stride),unsigned(l.diffuse),unsigned(l.uv));seen=layoutOk=clipOk=0;rawTaken=0;}}
                    if(raw&&stride==28u&&l.diffuse==16u&&l.uv==20u&&textured&&n<=65535u&&!(n%3u)&&gpu.colourClipActive()){
                        touhou::vitaplan::Input probe;touhou::vitaplan::describeDraw(s,textured,false,s.depth!=0,output->opaque,probe);
                        const auto* words=static_cast<const u32*>(data);u32 different=0;
                        {   // DIAGNOSTIC (vita-area-census.txt): screen area of the sprite draws of a frame, by blend, and the frame's largest draw.
                            static int census=-1;if(census<0){census=0;if(FILE* f=std::fopen("vita-area-census.txt","rb")){std::fclose(f);census=1;}}
                            if(census){static u32 frameNo=0,logged=0;static double add=0,mix=0,top=0;static u32 topW=0,topH=0,topQuads=0,topAdd=0,draws=0;
                                if(frameNo!=renderer.stats.frames){
                                    if((add+mix)>900000.0&&logged<1500&&frameNo>7750&&(frameNo<8800||frameNo>9600)){++logged;touhou_vita_log("[area] frame=%u additive_px=%.0f blended_px=%.0f draws=%u top: %.0f px %ux%u texture quads=%u additive=%u\n",frameNo,add,mix,draws,top,topW,topH,topQuads,topAdd);}
                                    frameNo=renderer.stats.frames;add=mix=top=0;draws=0;}
                                double area=0;for(u32 q=0;q+6u<=n;q+=6u){float v[3][2];for(u32 k=0;k<3;++k)std::memcpy(v[k],words+(q+k)*7u,8);
                                    const float c=(v[1][0]-v[0][0])*(v[2][1]-v[0][1])-(v[1][1]-v[0][1])*(v[2][0]-v[0][0]);area+=c<0?-c:c;}
                                const bool additive=probe.blend.enable&&unsigned(probe.blend.dst)==1u;++draws;(additive?add:mix)+=area;
                                if(area>top){top=area;topW=texture->width;topH=texture->height;topQuads=n/6u;topAdd=additive;}}}
                        if(spritePhase||!probe.depthWrite){for(u32 i=0;i<n;++i)different|=words[i*7u+3u]^0x3f800000u;
                            if(!different)if(void* space=gpu.reserveBytes(n*28u)){
                                std::memcpy(space,data,size_t(n)*28u);
                                ++rawTaken;
                                direct=static_cast<touhou::vitaplan::SpriteVertex*>(space);directRaw=true;directQuads=false;directCount=n;vt=touhou::vitaplan::Topology::Triangles;
                                directFacts.coverage.reset(n);directFacts.coverage.valid=false;directFacts.outside=true;directFacts.alphaConstant=false;
                                float colour[4];touhou::vitaplan::unpackColor(words[4],colour);directFacts.firstAlpha=colour[3];
                                const float width=float(s.viewport.width?s.viewport.width:1u),height=float(s.viewport.height?s.viewport.height:1u);
                                stagedView[0]=2.f/width;stagedView[1]=-2.f/height;stagedView[2]=2.f*(.5f-float(s.viewport.x))/width-1.f;stagedView[3]=1.f-2.f*(.5f-float(s.viewport.y))/height;
                                directAlpha.diffuse[3]=directFacts.firstAlpha;directAlpha.position[3]=1;convertedCount=1;}}}}
                if(!directRaw){
#endif
                directQuads=touhou::vitaplan::spriteListIsQuads(data,stride,n);const u32 staged=directQuads?n/6u*4u:n;
                direct=static_cast<touhou::vitaplan::SpriteVertex*>(gpu.reserveBytes(staged*u32(sizeof(touhou::vitaplan::SpriteVertex))));
#if defined(TOUHOU_CONVERT_PROBE) && TOUHOU_CONVERT_PROBE
                {static int probe=-1,logged=0;if(probe<0){probe=0;if(FILE* f=std::fopen("vita-convert-probe.txt","rb")){std::fclose(f);probe=1;}}
                    if(probe==1&&direct&&n>=1200&&renderer.stats.frames>2900&&logged<12){++logged;
                        touhou::vitaplan::SpriteFacts f1,f2,f3;static std::vector<touhou::vitaplan::SpriteVertex> heap(48000);
                        const unsigned long long t0=tnow();touhou::vitaplan::convertSprites(s,data,stride,n,directQuads,direct,f1);
                        const unsigned long long t1=tnow();touhou::vitaplan::convertSprites(s,data,stride,n,directQuads,direct,f2);
                        const unsigned long long t2=tnow();touhou::vitaplan::convertSprites(s,data,stride,n,directQuads,heap.data(),f3);
                        unsigned fpscr=0;
#if defined(__arm__)
                        asm volatile("vmrs %0, fpscr":"=r"(fpscr));{const unsigned fast=fpscr|(3u<<24);asm volatile("vmsr fpscr, %0"::"r"(fast):"memory");}
#endif
                        const unsigned long long r0=tnow();touhou::vitaplan::convertSprites(s,data,stride,n,directQuads,heap.data(),f3);const unsigned long long r1=tnow();
#if defined(__arm__)
                        asm volatile("vmsr fpscr, %0"::"r"(fpscr):"memory");
#endif
                        touhou_vita_log("GXM convert probe fpscr=0x%08x runfast_us=%llu\n",fpscr,r1-r0);
                        const unsigned long long t3=tnow();const bool q=touhou::vitaplan::spriteListIsQuads(data,stride,n);const unsigned long long t4=tnow();
                        touhou_vita_log("GXM convert probe frame=%u vertices=%u quads=%d first_us=%llu again_us=%llu to_heap_us=%llu quad_check_us=%llu (%d)\n",renderer.stats.frames,n,int(directQuads),t1-t0,t2-t1,t3-t2,t4-t3,int(q));}}
#endif
                if(direct){directCount=touhou::vitaplan::convertSprites(s,data,stride,n,directQuads,direct,directFacts);vt=touhou::vitaplan::Topology::Triangles;
                    // fragment::describe reads the diffuse alphas: one stand-in vertex carries the first, the rest is patched after it.
                    directAlpha.diffuse[3]=directFacts.firstAlpha;directAlpha.position[3]=1;convertedCount=1;}
#if defined(TH10_RAW_SPRITES) && TH10_RAW_SPRITES
                }
#endif
            }
        }
        if(!direct)
#endif
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
        const auto* prepared=preparedVertexDraw;
        if(prepared){convertedCount=prepared->count;vt=prepared->topology;frame.helperVertexUs+=prepared->conversionUs;++frame.preparedDraws;}
        else
#endif
        if(!touhou::vitaplan::convertVertices(s,topology,primitives,data,stride,indices,indexType==IndexType::UInt16,this->vertices,vt,&convertedCount,&inputWorkspace)){fail("invalid native vertex layout");return;}
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
        touhou::vitaplan::VertexSpan vertices;
        if(prepared)vertices=prepared->vertices;
        else vertices.bind(this->vertices.data(),this->vertices.size());
        const auto& coverageBounds=prepared?prepared->coverage:inputWorkspace.coverage;
#else
        const auto& vertices=this->vertices;
        const auto& coverageBounds=inputWorkspace.coverage;
#endif
        frame.vertexConvertUs+=tnow()-vertexStart;
#if defined(TOUHOU_DIRECT_SCREEN_STAGE) && TOUHOU_DIRECT_SCREEN_STAGE && defined(TH08_FRAGMENT_PIPELINE) && TH08_FRAGMENT_PIPELINE
        {const double us=double(tnow()-vertexStart);if(direct){spriteStats[0]+=us;spriteStats[1]+=primitives*3u;spriteStats[2]+=1;}else{spriteStats[5]+=us;spriteStats[6]+=convertedCount;spriteStats[7]+=1;}}
#endif
        touhou::vitaplan::Input in;in.vertices=vertices.data();in.count=convertedCount;in.topology=vt;
#if defined(TOUHOU_DIRECT_SCREEN_STAGE) && TOUHOU_DIRECT_SCREEN_STAGE && defined(TH08_FRAGMENT_PIPELINE) && TH08_FRAGMENT_PIPELINE
        if(direct)in.vertices=&directAlpha;
#endif
#if defined(TH08_VERTEX_FACTS) && TH08_VERTEX_FACTS
        if(prepared)in.geometryFacts=prepared->geometry;
#endif
        const auto coverageStart=tnow();
        bool coverageOpaque=false;
        if(textured&&!texture->opaque&&!texture->alphaOpaque&&!texture->target){
#if defined(TOUHOU_DIRECT_SCREEN_STAGE) && TOUHOU_DIRECT_SCREEN_STAGE && defined(TH08_FRAGMENT_PIPELINE) && TH08_FRAGMENT_PIPELINE
            if(direct)coverageOpaque=texture->coverage.opaque(directFacts.coverage,int(p.addressU),int(p.addressV));else
#endif
#if defined(TH08_COVERAGE_BOUNDS) && TH08_COVERAGE_BOUNDS
            coverageOpaque=texture->coverage.opaque(coverageBounds,int(p.addressU),int(p.addressV));
#else
            coverageOpaque=texture->coverage.opaque(vertices.data(),convertedCount,int(p.addressU),int(p.addressV));
#endif
        }
        const bool sourceOpaque=textured&&(texture->opaque||texture->alphaOpaque||coverageOpaque);
        frame.coverageUs+=tnow()-coverageStart;
        touhou::vitaplan::describeDraw(s,textured,sourceOpaque,s.depth!=0,output->opaque,in);
        in.hardwareColourClip=gpu.colourClipActive();
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
        in.gpuMaskTransform=true;
#endif
        // TH06 lesson: without an alpha test, transparent texels write depth. A title may
        // declare its stage background finished (touhou_vita_stage_background_done); after
        // that, textured draws keep the depth they find until the frame ends.
        if(spritePhase&&textured)in.depthWrite=false;
#if defined(TOUHOU_STATE_CENSUS) && TOUHOU_STATE_CENSUS
        {char key[160];bool flat=true;for(u32 i=1;i<in.count&&flat;++i)flat=!std::memcmp(in.vertices[0].diffuse,in.vertices[i].diffuse,16);
            std::snprintf(key,sizeof key,"tex=%d%d c=%u(%u%d%d,%u%d%d) a=%u(%u%d%d,%u%d%d) fog=%d at=%d/%u/%u bl=%d:%u,%u,%u,%u,%u,%u dz=%d%d/%u mask=%x flat=%d topo=%u",
                int(in.texture),int(in.textureOpaque),unsigned(in.color.op),unsigned(in.color.first.source),int(in.color.first.complement),int(in.color.first.alphaOnly),unsigned(in.color.second.source),int(in.color.second.complement),int(in.color.second.alphaOnly),
                unsigned(in.alpha.op),unsigned(in.alpha.first.source),int(in.alpha.first.complement),int(in.alpha.first.alphaOnly),unsigned(in.alpha.second.source),int(in.alpha.second.complement),int(in.alpha.second.alphaOnly),
                int(in.fog),int(in.alphaTest),unsigned(in.alphaCompare),unsigned(in.alphaRef),int(in.blend.enable),unsigned(in.blend.src),unsigned(in.blend.dst),unsigned(in.blend.srcA),unsigned(in.blend.dstA),unsigned(in.blend.eq),unsigned(in.blend.eqA),
                int(in.depthTest),int(in.depthWrite),unsigned(in.depthCompare),unsigned(in.mask),int(flat),unsigned(in.topology));
            auto& row=census[key];++row.first;row.second+=in.count;}
#endif
#if defined(TH08_FRAGMENT_PIPELINE) && TH08_FRAGMENT_PIPELINE
        auto fragment=touhou::fragment::describe(in);
#if defined(TOUHOU_DIRECT_SCREEN_STAGE) && TOUHOU_DIRECT_SCREEN_STAGE
        if(direct){
            using touhou::fragment::Kind;
            if(fragment.kind==Kind::DiffuseA4)fragment.factor[1]=directFacts.alphaConstant?1.f:0.f;   // describe's loop over every vertex
            // The staged records are only for a direct draw by a program that reads position, colour and uv.
            if((fragment.kind!=Kind::DiffuseA4&&fragment.kind!=Kind::TextureDiffuseA4&&fragment.kind!=Kind::TextureDiffuseBlend&&fragment.kind!=Kind::DiffuseBlend)||(directFacts.outside&&(!in.hardwareColourClip||in.depthWrite))){
                if(!touhou::vitaplan::convertVertices(s,topology,primitives,data,stride,indices,indexType==IndexType::UInt16,this->vertices,vt,&convertedCount,&inputWorkspace)){fail("invalid native vertex layout");return;}
                in.vertices=this->vertices.data();in.count=convertedCount;in.topology=vt;direct=nullptr;directRaw=false;
                fragment=touhou::fragment::describe(in);spriteStats[3]+=1;spriteStats[4]+=convertedCount;
            }
        }
#endif
        {   // DIAGNOSTIC (vita-skip-draws.txt = bit mask; wrong picture): which class of draws loads the GPU.
            // 1 fog programs, 2 additive blend, 4 non-sprite (3D) draws, 8 depth-writing draws, 16 draws over 600 vertices, 32 blended draws without depth write
            static int mask=-1;if(mask<0){mask=0;if(FILE* f=std::fopen("vita-skip-draws.txt","rb")){if(std::fscanf(f,"%d",&mask)!=1)mask=0;std::fclose(f);touhou_vita_log("[Vita draws] DIAGNOSTIC skip mask=%d\n",mask);}}
            if(mask){using touhou::fragment::Kind;
                const bool fog=fragment.kind==Kind::TextureFactorFogA4||fragment.kind==Kind::TextureDiffuseFog;
                if(((mask&1)&&fog)||((mask&2)&&in.blend.enable&&unsigned(in.blend.dst)==1u)||((mask&4)&&!s.layout.screen)||((mask&8)&&in.depthWrite)||((mask&16)&&primitives*3u>600u)||((mask&32)&&in.blend.enable&&!in.depthWrite)){frame.drawUs+=now()-start;return;}}
        }
        if(fragment.kind!=touhou::fragment::Kind::Unsupported){
            if(!pendingDepth.empty()){flushPendingDepth();output=target();if(!output)return;}
#if defined(TOUHOU_DIRECT_SCREEN_STAGE) && TOUHOU_DIRECT_SCREEN_STAGE
            stagedVertices=direct;stagedCount=direct?directCount:0;stagedQuads=directQuads;stagedRaw=direct&&directRaw;
#endif
            drawFragment(in,texture,output,p,fragment);
            frame.drawUs+=now()-start;++frame.gameDraws;return;
        }
        ++fragmentFallbacks;
#if defined(TOUHOU_DIRECT_SCREEN_STAGE) && TOUHOU_DIRECT_SCREEN_STAGE
#endif
#endif
        // Without an alpha test, transparent texels of a depth-writing draw would hide what is drawn
        // behind them later (TH08 stage 1 trees): depth goes only over the texels the test lets through.
        if(depthMasks&&textured&&!texture->target&&!sourceOpaque&&in.depthWrite&&p.alphaTest&&p.alphaCompare!=Compare::Always){
            in.depthMask=maskFor;in.depthMaskUser=texture;
            in.deferDepthMask=in.depthCompare==7;
            // Correct in the 160-case depth test, but real TH08 saved almost
            // no work: subsequent reads flush nearly every retained group.
            // Leave this experiment disabled instead of paying its copying.
            in.deferLastDepthGroup=false;
        }
        // Keep ALWAYS-tested alpha depth lazy, exactly as the PC reference does.
        // Submit it before a later read/write, or discard it only under a covering depth clear.
        if(!pendingDepth.empty()&&((in.depthTest&&in.depthCompare!=7)||(in.depthWrite&&!in.deferDepthMask)||pendingDepth.size()>=512)){
            flushPendingDepth();
            output=target();if(!output||!renderer.failure.empty())return;
        }
        const unsigned long long planStart=tnow();
        if(!planner.build(in)){frame.drawUs+=now()-start;return;}
        frame.planUs+=tnow()-planStart;
        if(planner.maskDeferred){
            PendingDepth pending{{},in,s,renderer.resolve(renderer.owner,s.texture).handle,renderer.resolve(renderer.owner,s.target).handle};
            if(planner.maskDeferredTriangles){
                const auto* first=planner.deferredMaskVertices();
                pending.vertices.assign(first,first+size_t(planner.maskDeferredTriangles)*3);
                pending.input.count=u32(pending.vertices.size());pending.input.topology=touhou::vitaplan::Topology::Triangles;
            }else pending.vertices.assign(vertices.begin(),vertices.begin()+convertedCount);
            pending.input.vertices=nullptr;pending.input.depthMaskUser=nullptr;
            // Repeated identical ALWAYS writes supersede their earlier copy even
            // when other writes intervened: no depth test has read the queue yet.
            // This keeps a static title's depth bounded without periodic giant flushes.
            pendingDepth.erase(std::remove_if(pendingDepth.begin(),pendingDepth.end(),[&](const PendingDepth& old){
                const bool same=old.texture==pending.texture&&old.target==pending.target&&old.state.depth==pending.state.depth&&
                    old.state.pipeline.cull==pending.state.pipeline.cull&&
                    std::memcmp(&old.state.viewport,&pending.state.viewport,sizeof(Viewport))==0&&
                    std::memcmp(&old.input,&pending.input,sizeof(pending.input))==0&&old.vertices.size()==pending.vertices.size()&&
                    std::memcmp(old.vertices.data(),pending.vertices.data(),pending.vertices.size()*sizeof(vertices[0]))==0;
                if(same)++droppedDepth;return same;
            }),pendingDepth.end());
            pendingDepth.push_back(std::move(pending));++deferredDepth;
        }
        issuePlan(in,texture,output,p);
        frame.drawUs+=now()-start;++frame.gameDraws;
    }
    unsigned long long probeUs[4]{},probeTarget=0;unsigned probeNotes=0;   // this frame: image(), target(), fragment draw issue, viewport part of target()
    double spriteStats[8]{};   // window sums: sprite us, source vertices, draws; reconverted draws, vertices; other us, vertices, draws
    const void* stagedVertices=nullptr;u32 stagedCount=0;bool stagedQuads=false,stagedRaw=false;float stagedView[4]{};unsigned rawTaken=0;   // TOUHOU_DIRECT_SCREEN_STAGE: this draw's sprite records, already in GPU staging
    bool drawFragment(const touhou::vitaplan::Input& in,Image* texture,Image* output,const PipelineState& p,const touhou::fragment::State& fragment){
        const auto before=tnow();touhou::vitaplan::Topology topology;
        const auto* staged=stagedVertices;const u32 stagedTotal=stagedCount;const bool quads=stagedQuads,rawStaged=stagedRaw;stagedVertices=nullptr;stagedCount=0;stagedRaw=false;
        // Staged records come only when Planner::buildFragmentGeometry would draw the input as it is (draw() decided, from what the conversion saw).
        const bool stagedDirect=staged&&stagedTotal;
        if(stagedDirect)topology=touhou::vitaplan::Topology::Triangles;
        const bool visible=stagedDirect||planner.buildFragmentGeometry(in,topology);
        frame.planUs+=tnow()-before;
        if(!visible)return true;
        static const SceGxmDepthFunc compare[]={SCE_GXM_DEPTH_FUNC_NEVER,SCE_GXM_DEPTH_FUNC_LESS,SCE_GXM_DEPTH_FUNC_EQUAL,SCE_GXM_DEPTH_FUNC_LESS_EQUAL,SCE_GXM_DEPTH_FUNC_GREATER,SCE_GXM_DEPTH_FUNC_NOT_EQUAL,SCE_GXM_DEPTH_FUNC_GREATER_EQUAL,SCE_GXM_DEPTH_FUNC_ALWAYS};
        touhou::vita::DrawState state;
        state.depthFunc=in.depthTest?compare[in.depthCompare&7]:SCE_GXM_DEPTH_FUNC_ALWAYS;
        state.depthWrite=in.depthWrite;
        state.cull=p.cull==Cull::None?SCE_GXM_CULL_NONE:p.cull==Cull::Front?SCE_GXM_CULL_CW:SCE_GXM_CULL_CCW;
        state.blend=in.blend.enable;
        state.colorSrc=gxmFactor(in.blend.src);state.colorDst=gxmFactor(in.blend.dst);state.colorBlend=gxmEquation(in.blend.eq);
        state.alphaSrc=gxmFactor(in.blend.srcA);state.alphaDst=gxmFactor(in.blend.dstA);state.alphaBlend=gxmEquation(in.blend.eqA);
        state.colorMask=gxmMask(in.targetOpaque?u8(in.mask&touhou::vitaplan::MaskRGB):in.mask);
        state.primitive=gxmPrimitive(topology);
        state.linear=true;state.linearMin=p.minFilter==Filter::Linear;state.linearMag=p.magFilter==Filter::Linear;
        state.addressU=int(p.addressU);state.addressV=int(p.addressV);
        const auto issueStart=tnow();
        if(stagedDirect){
            {const unsigned long long t=tnow();const bool ok=checked(rawStaged?gpu.drawRawSprites(staged,stagedTotal,texture->texture,state,fragment,stagedView):gpu.drawFragmentSprites(staged,stagedTotal,quads,texture->texture,state,fragment));probeUs[2]+=tnow()-t;if(!ok)return false;}
            ++frame.passes;++fragmentDraws;
            frame.primaryStageBytes+=std::uint64_t(stagedTotal)*sizeof(touhou::vitaplan::SpriteVertex);
            frame.issueUs+=tnow()-issueStart;
            output->rendered=true;++renderer.stats.batches;renderer.stats.vertexUploadBytes+=stagedTotal*sizeof(touhou::vitaplan::SpriteVertex);
            return true;
        }
        const auto* vertices=reinterpret_cast<const touhou::vita::Vertex*>(planner.array(touhou::vitaplan::ArrayGeometry));
        const u32 total=planner.arrayVertices();
        if(topology!=touhou::vitaplan::Topology::Triangles&&total>65535)
            return fail("specialised non-list draw exceeds 16-bit vertex stream");
        for(u32 first=0;first<total;){
            const u32 count=topology==touhou::vitaplan::Topology::Triangles?std::min(48000u,total-first):total;
            if(!checked(gpu.drawFragment(vertices+first,count,texture->texture,state,fragment)))return false;
            ++frame.passes;++fragmentDraws;
            fragmentFogDraws+=fragment.kind==touhou::fragment::Kind::TextureFactorFogA4||fragment.kind==touhou::fragment::Kind::TextureFactorFogBlend;
            frame.primaryStageBytes+=std::uint64_t(count)*sizeof(*vertices);first+=count;
        }
        frame.issueUs+=tnow()-issueStart;
        output->rendered=true;++renderer.stats.batches;renderer.stats.vertexUploadBytes+=total*sizeof(*vertices);
        return true;
    }
    bool issuePlan(const touhou::vitaplan::Input& in,Image* texture,Image* output,const PipelineState& p){
        const unsigned long long issueStart=tnow();
        // Each vertex array once into this frame's GPU memory; the passes share it.
        const void* staged[touhou::vitaplan::ArrayCount]={};
        bool stagedAll=true;
        const u32 count=planner.arrayVertices();
        u32 referenced=0;
        u32 stagedFirst[touhou::vitaplan::ArrayCount]={};
#if defined(TH08_STAGE_REFERENCED_RANGES) && TH08_STAGE_REFERENCED_RANGES
        touhou::staging::ReferencedVertexRange ranges[touhou::vitaplan::ArrayCount];
        for(const auto& pass:planner.passes){
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
            if(pass.gpuMaskCommands){
                if(pass.first>planner.gpuMaskCommands.size()||pass.count>planner.gpuMaskCommands.size()-pass.first)
                    return fail("GPU mask command range exceeds owned storage");
                for(u32 k=pass.first;k<pass.first+pass.count;++k){const auto& command=planner.gpuMaskCommands[k];
                    if(command.weights){
                        if(command.first>command.weights->size()||command.count>command.weights->size()-command.first)
                            return fail("GPU mask coefficient range exceeds immutable owner");
                    }else{
                        if(!ranges[touhou::vitaplan::ArrayMask].add(command.first,command.count,planner.arrayVertices(touhou::vitaplan::ArrayMask)))
                            return fail("GPU mask fallback exceeds CPU positions");
                        referenced|=1u<<touhou::vitaplan::ArrayMask;
                    }
                }
                continue;
            }
#endif
            if(pass.array>=touhou::vitaplan::ArrayCount||
               !ranges[pass.array].add(pass.first,pass.count,planner.arrayVertices(pass.array)))
                return fail("pass exceeds vertex array; refuse referenced-range staging");
            referenced|=1u<<pass.array;
        }
#else
        for(const auto& pass:planner.passes){
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
            if(pass.gpuMaskCommands){if(planner.arrayVertices(touhou::vitaplan::ArrayMask))referenced|=1u<<touhou::vitaplan::ArrayMask;continue;}
#endif
            referenced|=1u<<pass.array;
        }
#endif
        using Layout=touhou::modernvita::Device::Layout;
        // Attribute packing failed to pay for itself in the real TH08 test.
        // Keep the verified full stream for colour; compact depth still wins.
        Layout layouts[touhou::vitaplan::ArrayCount]{};
        const touhou::modernvita::Position* stagedMask=nullptr;
        for(u8 a=0;a<touhou::vitaplan::ArrayCount;++a)if(referenced&(1u<<a)){
            const u32 fullCount=planner.arrayVertices(a);
            u32 n=fullCount;
#if defined(TH08_STAGE_REFERENCED_RANGES) && TH08_STAGE_REFERENCED_RANGES
            n=ranges[a].count();stagedFirst[a]=n?ranges[a].first:0;
#endif
            if(a==touhou::vitaplan::ArrayMask){
                frame.primaryStageBytes+=std::uint64_t(n)*16;frame.omittedStageBytes+=std::uint64_t(fullCount-n)*16;
                stagedMask=n&&n<=65535?gpu.stagePositions(planner.maskPositions()+stagedFirst[a],n):nullptr;
                if(n&&!stagedMask)stagedAll=false;
                continue;
            }
            if(const auto* colours=planner.colourArray(a)){
                layouts[a]=Layout::Colour;
                frame.primaryStageBytes+=std::uint64_t(n)*32;frame.omittedStageBytes+=std::uint64_t(fullCount-n)*32;
                staged[a]=n&&n<=65535?gpu.stageColours(colours+stagedFirst[a],n):nullptr;
                if(n&&!staged[a])stagedAll=false;
                continue;
            }
            frame.primaryStageBytes+=std::uint64_t(n)*gpu.stride(layouts[a]);
            frame.omittedStageBytes+=std::uint64_t(fullCount-n)*gpu.stride(layouts[a]);
            staged[a]=n&&n<=65535?gpu.stageCompact(reinterpret_cast<const touhou::vita::Vertex*>(planner.array(a))+stagedFirst[a],n,layouts[a]):nullptr;
            if(n&&!staged[a])stagedAll=false;
        }
        // Ring full (or > 65535 vertices): every pass copies its vertices again, and a full ring waits for the GPU.
        if(!stagedAll)++frame.unstaged;
        static const SceGxmDepthFunc compare[]={SCE_GXM_DEPTH_FUNC_NEVER,SCE_GXM_DEPTH_FUNC_LESS,SCE_GXM_DEPTH_FUNC_EQUAL,SCE_GXM_DEPTH_FUNC_LESS_EQUAL,SCE_GXM_DEPTH_FUNC_GREATER,SCE_GXM_DEPTH_FUNC_NOT_EQUAL,SCE_GXM_DEPTH_FUNC_GREATER_EQUAL,SCE_GXM_DEPTH_FUNC_ALWAYS};
        touhou::vita::DrawState base;
        base.depthFunc=in.depthTest?compare[u32(p.depthCompare)&7]:SCE_GXM_DEPTH_FUNC_ALWAYS;
        // The original D3D-facing contract declares clockwise front faces.
        base.cull=p.cull==Cull::None?SCE_GXM_CULL_NONE:p.cull==Cull::Front?SCE_GXM_CULL_CW:SCE_GXM_CULL_CCW;
        base.linear=true;base.linearMin=p.minFilter==Filter::Linear;base.linearMag=p.magFilter==Filter::Linear;base.addressU=int(p.addressU);base.addressV=int(p.addressV);
        bool ok=true;
        for(const Pass& pass:planner.passes){
            touhou::vita::DrawState st=base;
            st.program=pass.program==touhou::vitaplan::Program::Uniform?touhou::vita::DrawState::Program::Uniform:
                       pass.program==touhou::vitaplan::Program::Diffuse?touhou::vita::DrawState::Program::Diffuse:touhou::vita::DrawState::Program::TextureTint;
            std::copy(pass.tint,pass.tint+4,st.tint);
            st.primitive=gxmPrimitive(pass.topology);
            st.depthWrite=pass.depthWrite;
            st.blend=pass.blend.enable;
            st.colorSrc=gxmFactor(pass.blend.src);st.colorDst=gxmFactor(pass.blend.dst);st.colorBlend=gxmEquation(pass.blend.eq);
            st.alphaSrc=gxmFactor(pass.blend.srcA);st.alphaDst=gxmFactor(pass.blend.dstA);st.alphaBlend=gxmEquation(pass.blend.eqA);
            st.colorMask=gxmMask(pass.mask);
            vita2d_texture* bound=pass.texture?texture->texture:nullptr;
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
            if(pass.gpuMaskCommands){
                if(st.program!=touhou::vita::DrawState::Program::Uniform||st.colorMask||!st.depthWrite||st.blend||
                   pass.first>planner.gpuMaskCommands.size()||pass.count>planner.gpuMaskCommands.size()-pass.first)
                    return fail("invalid depth-only GPU mask command pass");
                for(u32 k=pass.first;k<pass.first+pass.count&&ok;++k){const auto& command=planner.gpuMaskCommands[k];
                    u32 at=command.first,left=command.count;
                    while(left&&ok){const u32 n=std::min(left,48000u);
                        if(command.weights){
                            frame.primaryStageBytes+=std::uint64_t(n)*sizeof(touhou::modernvita::BarycentricVertex);
                            ok=checked(gpu.drawBarycentricMask(command.weights->data()+at,n,command.matrix.data(),st,command.cpuDepth));
                        }else{
                            const auto* positions=stagedAll?stagedMask:planner.maskPositions();
                            ok=checked(stagedAll?gpu.drawPositionsStaged(positions+at-stagedFirst[touhou::vitaplan::ArrayMask],n,st):gpu.drawPositions(positions+at,n,st));
                        }
                        at+=n;left-=n;
                    }
                }
                if(!ok)break;
                ++frame.passes;continue;
            }
#endif
            // A 16-bit index stream draws at most 65535 vertices: split long triangle lists.
            u32 first=pass.first,left=pass.count;
            while(left&&ok){
                const u32 chunk=pass.topology==touhou::vitaplan::Topology::Triangles?std::min(left,48000u):left;
                const u32 stagedOffset=stagedAll?first-stagedFirst[pass.array]:first;
                if(pass.array==touhou::vitaplan::ArrayMask){
                    const auto* positions=stagedAll?stagedMask:planner.maskPositions();
                    ok=checked(stagedAll?gpu.drawPositionsStaged(positions+stagedOffset,chunk,st):gpu.drawPositions(positions+first,chunk,st));
                }else if(const auto* colours=planner.colourArray(pass.array)){
                    const auto* prepared=stagedAll?static_cast<const touhou::modernvita::Colour*>(staged[pass.array]):colours;
                    ok=checked(stagedAll?gpu.drawColoursStaged(prepared+stagedOffset,chunk,st):gpu.drawColours(prepared+first,chunk,st));
                }else if(stagedAll){
                    const auto* bytes=static_cast<const uint8_t*>(staged[pass.array]);
                    ok=checked(gpu.drawCompactStaged(bytes+size_t(stagedOffset)*gpu.stride(layouts[pass.array]),chunk,bound,st,layouts[pass.array]));
                }else ok=checked(gpu.drawCompact(reinterpret_cast<const touhou::vita::Vertex*>(planner.array(pass.array))+first,chunk,bound,st,layouts[pass.array]));
                first+=chunk;left-=chunk;
            }
            if(!ok)break;
            ++frame.passes;
        }
        if(ok){output->rendered=true;++renderer.stats.batches;renderer.stats.vertexUploadBytes+=count*sizeof(touhou::vita::Vertex);}
        const unsigned long long end=now();
        frame.issueUs+=end-issueStart;return ok;
    }
    void flushPendingDepth(){
        const unsigned long long start=now();
        for(auto& pending:pendingDepth){
            auto texture=images.find(pending.texture),output=images.find(pending.target);
            auto z=depths.find(pending.state.depth);
            if(texture==images.end()||output==images.end()||z==depths.end()){fail("deferred depth resource disappeared");break;}
            if(!checked(gpu.target(output->second.texture,z->second.buffer)))break;
            const auto& v=pending.state.viewport;gpu.viewport(v.x,v.y,v.width,v.height,v.min,v.max);
            auto in=pending.input;in.vertices=pending.vertices.data();in.count=u32(pending.vertices.size());
            in.depthMask=maskFor;in.depthMaskUser=&texture->second;
            const auto planStart=now();const bool built=planner.buildMask(in);frame.planUs+=now()-planStart;
            if(built&&!issuePlan(in,&texture->second,&output->second,pending.state.pipeline))break;
            ++flushedDepth;
        }
        pendingDepth.clear();
        if(!insideDraw)frame.drawUs+=now()-start;
    }
    void beforeDepthClear(u32 depthId,const i32* rects,u32 count){
        // Partial clears may leave live depth outside their rectangles: flush rather than lose it.
        for(const auto& pending:pendingDepth)if(pending.state.depth==depthId){
            const auto& v=pending.state.viewport;bool covered=false;
            for(u32 i=0;i<count;++i){const auto* r=rects+i*4;
                if(r[0]<=i32(v.x)&&r[1]<=i32(v.y)&&r[2]>=i32(v.x+v.width)&&r[3]>=i32(v.y+v.height)){covered=true;break;}}
            if(!covered){flushPendingDepth();return;}
        }
        const auto before=pendingDepth.size();
        pendingDepth.erase(std::remove_if(pendingDepth.begin(),pendingDepth.end(),[&](const PendingDepth& p){return p.state.depth==depthId;}),pendingDepth.end());
        droppedDepth+=before-pendingDepth.size();
    }
    // Texel * white, no blending: copies and the presentation.
    bool quad(Image& source,vita2d_texture* destination,float dx,float dy,float dw,float dh,float sx,float sy,float sw,float sh,bool linear,bool destinationOpaque){
        if(!checked(gpu.target(destination)))return false;const float width=gpu.targetWidth(),height=gpu.targetHeight();gpu.viewport(0,0,width,height);
        touhou::vita::Vertex v[4]{};const float x[]={dx,dx+dw,dx,dx+dw},y[]={dy,dy,dy+dh,dy+dh};const float u[]={sx,sx+sw,sx,sx+sw},t[]={sy,sy,sy+sh,sy+sh};
        for(unsigned i=0;i<4;++i){v[i].position[0]=2*x[i]/width-1;v[i].position[1]=1-2*y[i]/height;v[i].position[3]=1;rgba(0xffffffff,v[i].diffuse);v[i].fog[3]=1;v[i].uv[0]=u[i]/source.width;v[i].uv[1]=t[i]/source.height;}
        touhou::vita::DrawState state;state.primitive=SCE_GXM_PRIMITIVE_TRIANGLE_STRIP;state.blend=false;state.program=touhou::vita::DrawState::Program::TextureTint;
        state.linear=true;state.linearMin=state.linearMag=linear;state.addressU=state.addressV=2;
        if(destinationOpaque)state.colorMask=SCE_GXM_COLOR_MASK_R|SCE_GXM_COLOR_MASK_G|SCE_GXM_COLOR_MASK_B;   // its alpha stays 1
        return checked(gpu.draw(v,4,source.texture,state));
    }
    void copy(u32 source,const i32* rect,u32 destination,const i32* point){++copyCalls;
        {static int off=-1;if(off<0){off=0;if(FILE* f=std::fopen("vita-no-copy.txt","rb")){std::fclose(f);off=1;touhou_vita_log("[Vita copy] DIAGNOSTIC: surface copies skipped (wrong picture)\n");}}if(off)return;}if(diagnostics&&copyCalls<=32)touhou_vita_log("[Vita copy] frame=%u source=%u destination=%u\n",renderer.stats.frames,source,destination);auto* a=image(source);auto* b=image(destination,true);if(!a||!b)return;const i32 whole[]={0,0,i32(a->width),i32(a->height)};if(!rect)rect=whole;const i32 origin[]={rect[0],rect[1]};if(!point)point=origin;
        if(rect[2]<=rect[0]||rect[3]<=rect[1])return;
        if(a==b){
            // Through a temporary target kept per size (creating and freeing one per copy waited for the GPU).
            const u32 w=rect[2]-rect[0],h=rect[3]-rect[1];auto& tmp=copyTargets[{w,h}];
            if(!tmp){tmp=gpu.createTexture(w,h,true);if(!tmp){fail(gpu.error());return;}}
            Image temporary;temporary.texture=tmp;temporary.width=w;temporary.height=h;
            const bool copied=quad(*a,tmp,0,0,w,h,rect[0],rect[1],w,h,false,false)&&quad(temporary,b->texture,point[0],point[1],w,h,0,0,w,h,false,b->opaque);
            if(copied){b->rendered=true;b->version=renderer.resolve(renderer.owner,destination).version+1;renderer.stats.copiedBytes+=w*h*4;}return;
        }
        if(quad(*a,b->texture,point[0],point[1],rect[2]-rect[0],rect[3]-rect[1],rect[0],rect[1],rect[2]-rect[0],rect[3]-rect[1],false,b->opaque)){b->rendered=true;b->version=renderer.resolve(renderer.owner,destination).version+1;renderer.stats.copiedBytes+=(rect[2]-rect[0])*(rect[3]-rect[1])*4;}
    }
    // Nearest-neighbour resampling of a rectangle (the PC resample shader without
    // weights: source = from + at * size_from / size_to, integer). The engines'
    // weighted (triangle) resampling stays on their CPU path (returns false).
    bool resample(u32 source,const i32* from,u32 destination,const i32* to,const float* weights){
        if(weights||source==destination||!from||!to)return false;
        auto* a=image(source);auto* b=image(destination,true);if(!a||!b)return false;
        const float sw=float(from[2]-from[0]),sh=float(from[3]-from[1]),dw=float(to[2]-to[0]),dh=float(to[3]-to[1]);
        if(sw<=0||sh<=0||dw<=0||dh<=0)return false;
        // Pixel centre x+0.5 must sample texel from + floor(x*sw/dw): shift by half a destination pixel.
        const float hx=0.5f*sw/dw-1e-3f,hy=0.5f*sh/dh-1e-3f;
        if(!quad(*a,b->texture,float(to[0]),float(to[1]),dw,dh,float(from[0])-hx,float(from[1])-hy,sw,sh,false,b->opaque))return false;
        b->rendered=true;b->version=renderer.resolve(renderer.owner,destination).version+1;++renderer.stats.resamples;
        static bool noted=false;if(!noted){noted=true;touhou_vita_log("[Vita resample] GPU nearest %dx%d -> %dx%d (no destination bit-depth quantization)\n",int(sw),int(sh),int(dw),int(dh));}
        return true;
    }
    void read(u32 id){++readCalls;const auto surface=renderer.resolve(renderer.owner,id);auto it=images.find(surface.handle);if(it==images.end()||!it->second.rendered||!surface.data)return;if(diagnostics)touhou_vita_log("[Vita readback] frame=%u id=%u size=%ux%u\n",renderer.stats.frames,id,surface.width,surface.height);auto& image=it->second;transfer.resize(size_t(image.width)*image.height*4);if(!checked(gpu.read(image.texture,transfer.data(),image.width*4)))return;const u32 bytes=bpp(surface.format);
        for(u32 y=0;y<image.height;++y)for(u32 x=0;x<image.width;++x){const auto* p=transfer.data()+(size_t(y)*image.width+x)*4;encode(surface.data+y*surface.pitch+x*bytes,surface.format,(u32(p[3])<<24)|(u32(p[0])<<16)|(u32(p[1])<<8)|p[2]);}image.rendered=false;renderer.stats.readBytes+=surface.size;
    }
    void shot(Image& source){
        if(shots.empty())return;
        const unsigned number=renderer.stats.frames;
        char path[96]="";
        if(std::find(shots.frames.begin(),shots.frames.end(),number)!=shots.frames.end())std::snprintf(path,sizeof(path),"shots/frame-%06u.rgba",number);
        else if(frameStage>=0&&std::find(shots.stageFrames.begin(),shots.stageFrames.end(),std::make_pair(frameStage,frameStageFrame))!=shots.stageFrames.end()){
            std::snprintf(path,sizeof(path),"shots/st%d-sf%06u.rgba",frameStage,frameStageFrame);
            // Once per stage frame (a paused stage repeats its frame number).
            shots.stageFrames.erase(std::find(shots.stageFrames.begin(),shots.stageFrames.end(),std::make_pair(frameStage,frameStageFrame)));
        }
        if(!*path)return;
        transfer.resize(size_t(source.width)*source.height*4);
        const bool read=gpu.read(source.texture,transfer.data(),source.width*4);
        size_t written=0;
        if(read)if(FILE* out=std::fopen(path,"wb")){written=std::fwrite(transfer.data(),1,transfer.size(),out);std::fclose(out);}
        touhou_vita_log("[Vita shot] frame=%u stage=%d stage_frame=%u size=%ux%u read=%d wrote=%u %s\n",number,frameStage,frameStageFrame,source.width,source.height,int(read),unsigned(written),path);
    }
    bool present(u32 id){
        auto* source=image(id);if(!source)return false;
        shot(*source);
        if(!checked(gpu.target(nullptr)))return false;const float width=gpu.targetWidth(),height=gpu.targetHeight();const float black[]={0,0,0,1};if(!checked(gpu.clear(true,false,black,1)))return false;float w=width,h=height;if(touhou_vita_windowed()){const float scale=std::min(width/source->width,height/source->height);w=source->width*scale;h=source->height*scale;}
        const bool drawn=quad(*source,nullptr,(width-w)/2,(height-h)/2,w,h,0,0,source->width,source->height,true,false);
        const auto presentStart=now(),waitBefore=gpu.statistics().waitUs;
        const bool ok=drawn&&checked(gpu.present());
        frame.presentUs+=now()-presentStart;frame.presentFenceUs+=gpu.statistics().waitUs-waitBefore;
        spritePhase=false;
        account();
        return ok;
    }
    void account(){
        touhou::breakdown::boundary(touhou::breakdown::Render,renderer.stats.frames);
        const unsigned long long t=now(),slept=touhou_vita_slept_us();
        const auto st=gpu.statistics();
        if(lastPresentUs){
            const unsigned long long frameUs=t-lastPresentUs,sleptUs=slept-lastSlept,busyUs=frameUs>sleptUs?frameUs-sleptUs:0;
            const unsigned long long waitUs=st.waitUs-lastStats.waitUs;
            if(frameUs>20000||busyUs>16700||waitUs>8000){
#if defined(TH08_SLOW_LOG_INTEGER) && TH08_SLOW_LOG_INTEGER
                touhou_vita_log("GXM slow frame=%u frame_us=%llu busy_us=%llu draw_cpu_us=%llu plan_us=%llu issue_us=%llu convert_us=%llu wait_us=%llu waits=%llu game_draws=%u passes=%u gxm_draws=%llu uploads=%u upload_kb=%llu replaced=%llu unstaged=%u\n",
                    renderer.stats.frames,frameUs,busyUs,frame.drawUs,frame.planUs,frame.issueUs,frame.convertUs,waitUs,
                    static_cast<unsigned long long>(st.gpuWaits-lastStats.gpuWaits),frame.gameDraws,frame.passes,static_cast<unsigned long long>(st.draws-lastStats.draws),
                    frame.uploads,frame.uploadBytes/1024,static_cast<unsigned long long>(st.replacedUploads-lastStats.replacedUploads),frame.unstaged);
#else
                touhou_vita_log("GXM slow frame=%u ms=%.1f busy_ms=%.1f draw_cpu_ms=%.1f plan_ms=%.1f issue_ms=%.1f convert_ms=%.1f wait_ms=%.1f waits=%llu game_draws=%u passes=%u gxm_draws=%llu uploads=%u upload_kb=%llu replaced=%llu unstaged=%u\n",
                    renderer.stats.frames,frameUs/1000.0,busyUs/1000.0,frame.drawUs/1000.0,frame.planUs/1000.0,frame.issueUs/1000.0,frame.convertUs/1000.0,waitUs/1000.0,
                    static_cast<unsigned long long>(st.gpuWaits-lastStats.gpuWaits),frame.gameDraws,frame.passes,static_cast<unsigned long long>(st.draws-lastStats.draws),
                    frame.uploads,frame.uploadBytes/1024,static_cast<unsigned long long>(st.replacedUploads-lastStats.replacedUploads),frame.unstaged);
                touhou_vita_log("GXM slow parts frame=%u image_ms=%.1f target_ms=%.1f (switch %.1f viewport %.1f) sprite_issue_ms=%.1f convert_ms=%.1f scenes=%llu target_switches=%llu\n",renderer.stats.frames,probeUs[0]/1000.0,probeUs[1]/1000.0,probeTarget/1000.0,probeUs[3]/1000.0,probeUs[2]/1000.0,frame.vertexConvertUs/1000.0,
                    static_cast<unsigned long long>(st.scenes-lastStats.scenes),static_cast<unsigned long long>(st.targetSwitches-lastStats.targetSwitches));
#endif
            }
            window.frameUs+=frameUs;window.busyUs+=busyUs;window.worstFrameUs=std::max(window.worstFrameUs,frameUs);window.worstBusyUs=std::max(window.worstBusyUs,busyUs);
        }
        __atomic_store_n(&lastFrameDrawUs,unsigned(frame.drawUs),__ATOMIC_RELAXED);
        for(auto& v:probeUs)v=0;probeTarget=0;probeNotes=0;
        window.drawUs+=frame.drawUs;window.planUs+=frame.planUs;window.issueUs+=frame.issueUs;window.convertUs+=frame.convertUs;window.uploadBytes+=frame.uploadBytes;
        window.maskStageUs+=frame.maskStageUs;
        window.vertexConvertUs+=frame.vertexConvertUs;window.coverageUs+=frame.coverageUs;
        window.helperVertexUs+=frame.helperVertexUs;window.preparedDraws+=frame.preparedDraws;
        window.helperVertexWaitUs+=frame.helperVertexWaitUs;
        window.primaryStageBytes+=frame.primaryStageBytes;window.omittedStageBytes+=frame.omittedStageBytes;
        window.presentUs+=frame.presentUs;window.presentFenceUs+=frame.presentFenceUs;
        window.gameDraws+=frame.gameDraws;window.passes+=frame.passes;window.uploads+=frame.uploads;window.unstaged+=frame.unstaged;++window.frames;
        frame=Window{};lastPresentUs=t;lastSlept=slept;lastStats=st;
        if(window.frames>=600){
            const double n=window.frames;const auto& ps=planner.stats;
            const auto dt=touhou::vitacore::displayTiming();
            touhou_vita_log("[Vita display] frame=%u avg_present_call_ms=%.3f avg_present_fence_wait_ms=%.3f vblank_calls=%u callback_vblank_ms=%.1f (overlaps_renderer) queue_calls=%u avg_queue_add_ms=%.3f scene_calls=%u avg_scene_begin_ms=%.3f\n",
                renderer.stats.frames,window.presentUs/n/1000,window.presentFenceUs/n/1000,u32(dt.vblankCalls-displayWindow.vblankCalls),u32(dt.vblankUs-displayWindow.vblankUs)/1000.0,
                u32(dt.queueCalls-displayWindow.queueCalls),u32(dt.queueUs-displayWindow.queueUs)/n/1000,u32(dt.sceneCalls-displayWindow.sceneCalls),u32(dt.sceneUs-displayWindow.sceneUs)/n/1000);
            displayWindow=dt;touhou::vitacore::snapshot("frame600");
#if defined(TOUHOU_STATE_CENSUS) && TOUHOU_STATE_CENSUS
            for(const auto& row:census)touhou_vita_log("GXM census frame=%u draws=%u vertices=%u %s\n",renderer.stats.frames,row.second.first,row.second.second,row.first.c_str());
            census.clear();
#endif
            touhou_vita_log("GXM costs frame=%u avg_frame_ms=%.2f worst_frame_ms=%.1f avg_busy_ms=%.2f worst_busy_ms=%.1f draw_cpu_ms=%.2f plan_ms=%.2f issue_ms=%.2f convert_ms=%.2f device_ms=%.2f wait_ms=%.1f game_draws=%.1f passes=%.1f gxm_draws=%.1f upload_kb=%.1f unstaged=%u\n",
                renderer.stats.frames,window.frameUs/n/1000,window.worstFrameUs/1000.0,window.busyUs/n/1000,window.worstBusyUs/1000.0,window.drawUs/n/1000,window.planUs/n/1000,window.issueUs/n/1000,window.convertUs/n/1000,
                (st.drawUs-windowStats.drawUs)/n/1000,(st.waitUs-windowStats.waitUs)/1000.0,window.gameDraws/n,window.passes/n,(st.draws-windowStats.draws)/n,window.uploadBytes/n/1024,window.unstaged);
            touhou_vita_log("GXM plan frame=%u groups=%u group_passes=%u runs=%u fog_split=%u viewport_clipped=%u alpha_culled=%u step_mask=%u masked_depth=%u mask_tris=%u mask_fallbacks=%u | approx combiner=%u clamp=%u alpha_test_ignored=%u alpha_test_faint=%u alpha_test_depth=%u alpha_target=%u gouraud=%u blend=%u\n",
                renderer.stats.frames,ps.groups,ps.groupPasses,ps.runs,ps.splitTriangles,ps.viewportClipped,ps.culledAlphaTriangles,ps.stepMaskGroups,ps.maskedDepthDraws,ps.maskTriangles,ps.maskFallbacks,
                ps.unsupportedCombiner,ps.clampApprox,ps.alphaTestIgnored,ps.alphaTestFaint,ps.alphaTestDepth,ps.alphaTargetApprox,ps.gouraudApprox,ps.blendUnsupported);
#if defined(TH08_FRAGMENT_PIPELINE) && TH08_FRAGMENT_PIPELINE
            touhou_vita_log("GXM fragment frame=%u direct_draws_per_frame=%.3f fog_draws_per_frame=%.3f fallback_draws_per_frame=%.3f alpha_test=fragment fog=fragment\n",
                renderer.stats.frames,fragmentDraws/n,fragmentFogDraws/n,fragmentFallbacks/n);
            fragmentDraws=fragmentFogDraws=fragmentFallbacks=0;
#endif
            touhou_vita_log("GXM primary staging frame=%u requested_kb_per_frame=%.3f omitted_kb_per_frame=%.3f unstaged=%u (primary arrays only; fallback copies not included)\n",
                renderer.stats.frames,window.primaryStageBytes/n/1024,window.omittedStageBytes/n/1024,window.unstaged);
            if(diagnostics)touhou_vita_log("[Vita tiles] frame=%u draws=%llu scenes=%llu targetSwitches=%llu readbacks=%llu waits=%llu uploadBytes=%llu copies=%u readRequests=%u resamples=%u\n",renderer.stats.frames,static_cast<unsigned long long>(st.draws),static_cast<unsigned long long>(st.scenes),static_cast<unsigned long long>(st.targetSwitches),static_cast<unsigned long long>(st.readbacks),static_cast<unsigned long long>(st.gpuWaits),static_cast<unsigned long long>(st.uploadBytes),copyCalls,readCalls,renderer.stats.resamples);
            touhou_vita_log("GXM plan timing frame=%u mask_total_ms=%.3f mask_interp_ms=%.3f mask_clip_ms=%.3f viewport_ms=%.3f fog_ms=%.3f groups_incl_emit_ms=%.3f (nested times overlap; zero when TOUHOU_PLAN_TIMING disabled)\n",
                renderer.stats.frames,ps.maskUs/n/1000,ps.maskInterpUs/n/1000,ps.maskClipUs/n/1000,ps.viewportUs/n/1000,ps.fogUs/n/1000,ps.groupsUs/n/1000);
            touhou_vita_log("GXM plan work frame=%u evaluate_ms=%.3f classify_ms=%.3f emit_ms=%.3f (emit overlaps groups; timing OFF for normal performance)\n",
                renderer.stats.frames,ps.evaluateUs/n/1000,ps.classifyUs/n/1000,ps.emitUs/n/1000);
            touhou_vita_log("GXM alpha fusion frame=%u fused_groups=%u eliminated_passes=%u\n",renderer.stats.frames,ps.fusedAlphaScales,ps.fusedAlphaScales*2);
            touhou_vita_log("GXM exact direction frame=%u cache_hits=%u cache_misses=%u\n",renderer.stats.frames,ps.directionHits,ps.directionMisses);
            touhou_vita_log("GXM shared channels frame=%u merged_channels=%u unit_scales=%u\n",renderer.stats.frames,ps.sharedChannels,ps.unitScales);
            touhou_vita_log("GXM mask volume frame=%u source_vertices_per_frame=%.0f output_vertices_per_frame=%.0f cache_misses=%u\n",
                renderer.stats.frames,ps.maskSourceVertices/n,ps.maskTriangles*3.0/n,ps.maskCacheMisses);
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
            touhou_vita_log("GXM GPU mask frame=%u transformed_vertices_per_frame=%.0f gpu_draws_per_frame=%.3f cpu_fallback_vertices_per_frame=%.0f existing_stock_vertex=1 cpu_viewport_clip_retained=1\n",
                renderer.stats.frames,ps.maskGpuVertices/n,ps.maskGpuDraws/n,ps.maskGpuFallbackVertices/n);
#endif
            touhou_vita_log("GXM hardware colour clip frame=%u draws=%u (depth clipping remains on CPU)\n",renderer.stats.frames,ps.hardwareColourClippedDraws);
            touhou_vita_log("GXM strict mask batch frame=%u whole_fast_vertices_per_frame=%.0f mixed_scalar_vertices_per_frame=%.0f\n",
                renderer.stats.frames,ps.maskWholeFastVertices/n,ps.maskMixedScalarVertices/n);
            touhou_vita_log("GXM depth clip frame=%u certified_inside_vertices_per_frame=%.0f walked_triangles_per_frame=%.0f intersections_per_frame=%.0f\n",
                renderer.stats.frames,ps.maskCertifiedInsideVertices/n,ps.maskWalkedTriangles/n,ps.maskClipIntersections/n);
            touhou_vita_log("GXM certified depth planes frame=%u skipped_plane_tests_per_frame=%.0f\n",renderer.stats.frames,ps.maskSkippedPlanes/n);
            touhou_vita_log("GXM certified mask rejection frame=%u early_rejected_triangles_per_frame=%.0f\n",renderer.stats.frames,ps.maskEarlyRejectedTriangles/n);
            touhou_vita_log("GXM mask position cache frame=%u hits=%llu misses=%llu reused_source_vertices_per_frame=%.0f\n",renderer.stats.frames,ps.maskPositionCacheHits,ps.maskPositionCacheMisses,ps.maskCachedSourceVertices/n);
            touhou_vita_log("GXM certified mask chunks frame=%u tests=%llu skipped_source_vertices_per_frame=%.0f inside_source_vertices_per_frame=%.0f\n",renderer.stats.frames,ps.maskChunkTests,ps.maskChunkSkippedVertices/n,ps.maskChunkInsideVertices/n);
            touhou_vita_log("GXM direct mask output frame=%u vertices_per_frame=%.0f (certified-inside CPU scratch copy removed; GPU unchanged)\n",renderer.stats.frames,ps.maskDirectInsideVertices/n);
            touhou_vita_log("GXM mask vertex reuse frame=%u unique_projected_per_frame=%.0f duplicate_copied_per_frame=%.0f\n",renderer.stats.frames,ps.maskUniqueProjectedVertices/n,ps.maskDuplicateCopiedVertices/n);
            touhou_vita_log("GXM fine mask chunks frame=%u tests=%llu skipped_clip_vertices_per_frame=%.0f inside_vertices_per_frame=%.0f\n",renderer.stats.frames,ps.maskFineTests,ps.maskFineSkippedVertices/n,ps.maskFineInsideVertices/n);
#if defined(TH08_MASK_FINE_PROJECT) && TH08_MASK_FINE_PROJECT
            touhou_vita_log("GXM fine projection frame=%u skipped_source_vertices_per_frame=%.0f output_bits_order_unchanged=1\n",renderer.stats.frames,ps.maskFineProjectionSkippedVertices/n);
#endif
#if defined(TH08_MASK_FINE_USAGE) && TH08_MASK_FINE_USAGE
            touhou_vita_log("GXM fine usage frame=%u cached_selections_per_frame=%.0f bytes_per_cached_chunk=48\n",renderer.stats.frames,ps.maskFineUsageLookups/n);
#endif
            touhou_vita_log("GXM mask worker frame=%u jobs_per_frame=%.1f helper_source_vertices_per_frame=%.0f join_ms=%.3f (join timing zero when planner timing disabled)\n",
                renderer.stats.frames,ps.maskWorkerJobs/n,ps.maskWorkerSourceVertices/n,ps.maskWorkerWaitUs/n/1000);
            touhou_vita_log("GXM mask balance frame=%u main_work_ms=%.3f helper_work_ms=%.3f main_units_per64=%.1f (wall completion from shared dispatch; scheduling only)\n",
                renderer.stats.frames,ps.maskParentWorkUs/n/1000,ps.maskHelperWorkUs/n/1000,ps.maskWorkerJobs?double(ps.maskBalanceUnits)/ps.maskWorkerJobs:0);
#if defined(TH08_MASK_SUBJOB_SPLIT) && TH08_MASK_SUBJOB_SPLIT
            touhou_vita_log("GXM mask split granularity frame=%u split_jobs_per_frame=%.3f boundary_vertices=96 dispatches_unchanged=1\n",renderer.stats.frames,ps.maskSubjobSplits/n);
#endif
            touhou_vita_log("GXM mask coarse frame=%u grouped_ms=%.3f setup_in_grouped_ms=%.3f deferred_ms=%.3f grouped_source_vertices_per_frame=%.0f deferred_source_vertices_per_frame=%.0f (nested; per-call clocks only, not per vertex)\n",
                renderer.stats.frames,ps.maskGroupedPhaseUs/n/1000,ps.maskSetupPhaseUs/n/1000,ps.maskDeferredPhaseUs/n/1000,ps.maskGroupedSourceVertices/n,ps.maskDeferredSourceVertices/n);
#if defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
            touhou_vita_log("GXM build coarse frame=%u front_ms=%.3f geometry_ms=%.3f evaluate_ms=%.3f classify_ms=%.3f emit_incl_mask_ms=%.3f (exclusive phases; five transitions per general build, zero vertex clocks)\n",
                renderer.stats.frames,ps.buildFrontUs/n/1000,ps.buildGeometryUs/n/1000,ps.buildEvaluateUs/n/1000,ps.buildClassifyUs/n/1000,ps.buildEmitUs/n/1000);
#endif
#if defined(TH08_VERTEX_FACTS) && TH08_VERTEX_FACTS
            touhou_vita_log("GXM prepared geometry frame=%u draws_per_frame=%.3f predicates_exact=1 vertex_bytes_unchanged=1\n",renderer.stats.frames,ps.preparedGeometryDraws/n);
#endif
            touhou_vita_log("GXM batched outside flags frame=%u vertices_per_frame=%.0f (normal/zero proof; unsafe positions retain scalar predicate)\n",renderer.stats.frames,ps.maskOutsideBatchVertices/n);
            touhou_vita_log("GXM input costs frame=%u vertex_convert_ms=%.3f opaque_coverage_ms=%.3f\n",renderer.stats.frames,window.vertexConvertUs/n/1000,window.coverageUs/n/1000);
            touhou_vita_log("GXM sprite path frame=%u per_frame: sprite_ms=%.3f sprite_source_vertices=%.0f sprite_draws=%.1f reconverted_draws=%.1f reconverted_vertices=%.0f other_ms=%.3f other_vertices=%.0f other_draws=%.1f\n",renderer.stats.frames,
                spriteStats[0]/n/1000,spriteStats[1]/n,spriteStats[2]/n,spriteStats[3]/n,spriteStats[4]/n,spriteStats[5]/n/1000,spriteStats[6]/n,spriteStats[7]/n);
            for(auto& v:spriteStats)v=0;
            touhou_vita_log("GXM vertex helper frame=%u prepared_draws_per_frame=%.1f conversion_wall_ms=%.3f core1_gate_wait_ms=%.3f (core2; preemptible by audio and mask; may overlap core1)\n",
                renderer.stats.frames,window.preparedDraws/n,window.helperVertexUs/n/1000,window.helperVertexWaitUs/n/1000);
            const auto uniforms=gpu.uniformCacheStats();
            touhou_vita_log("GXM uniform cache frame=%u hits=%llu misses=%llu (frame/ring epoch invalidation)\n",renderer.stats.frames,uniforms[0],uniforms[1]);
            touhou_vita_log("GXM device detail frame=%u program_ms=%.3f copy_ms=%.3f mask_position_stage_ms=%.3f other_issue_ms=%.3f\n",
                renderer.stats.frames,(st.programUs-windowStats.programUs)/n/1000,(st.copyUs-windowStats.copyUs)/n/1000,
                window.maskStageUs/n/1000,(window.issueUs-double(st.copyUs-windowStats.copyUs)-double(st.programUs-windowStats.programUs)-window.maskStageUs)/n/1000);
            planner.stats.clear();window=Window{};windowStats=st;
            touhou_vita_log("GXM deferred depth frame=%u queued=%llu flushed=%llu discarded=%llu pending=%u\n",renderer.stats.frames,deferredDepth,flushedDepth,droppedDepth,unsigned(pendingDepth.size()));
        }
    }
};
// The simulation thread records immutable bytes and state only. GXM creation,
// fog/overlap planning, issuing, presentation and destruction belong to core1.
// An optional approved lower-priority core2 helper preconverts only sealed
// next-frame vertices. Resource readback remains an explicit ordered barrier.
struct RenderPipeline {
    struct Snapshot {
        Surface surface;const u8* original=nullptr;bool originalTarget=false;std::vector<u8> bytes;
        // The owner version this snapshot stands for, as the recording thread knows it (a rectangle write
        // moves it there at once; the render thread moves surface.version when it comes to that write).
        u32 frontVersion=0;
        explicit Snapshot(Surface s,bool copyData=true):surface(s),original(s.data),originalTarget(s.render_target),frontVersion(s.version){
            const bool depth=s.format==PixelFormat::Depth16||s.format==PixelFormat::Depth24||s.format==PixelFormat::Depth24Stencil8;
            if(s.data&&!depth&&copyData){const size_t n=s.size?s.size:size_t(s.pitch)*s.height;bytes.assign(s.data,s.data+n);surface.data=bytes.data();}
            else surface.data=nullptr;
        }
        bool matches(const Surface& s)const{return surface.handle==s.handle&&frontVersion==s.version&&surface.width==s.width&&surface.height==s.height&&
            surface.pitch==s.pitch&&surface.format==s.format&&surface.size==s.size&&originalTarget==s.render_target&&original==s.data;}
    };
    Renderer& front;std::unique_ptr<Renderer> render;
    touhou::vitacore::FrameWorker worker;
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
    touhou::vitacore::FrameWorker vertexWorker;
    touhou::vitaplan::VertexInputWorkspace vertexWorkspace;
    uint64_t vertexSubmitBlockedUs=0;
#endif
    touhou::vitacore::FrameWorker::Tasks recording;
    std::map<u32,std::shared_ptr<Snapshot>> cached,surfaces;
    std::map<u32,u32> gpuVersions;
    std::atomic<bool> failed{false};
    std::atomic<unsigned> completedFrames{0};
    uint64_t submitted=0,blockedUs=0,recordBytes=0,snapshotBytes=0;
    explicit RenderPipeline(Renderer& r):front(r){}
    ~RenderPipeline(){barrier();worker.stop();
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
        vertexWorker.stop();
#endif
    }
    static Surface resolve(void* owner,u32 id){auto& self=*static_cast<RenderPipeline*>(owner);auto it=self.surfaces.find(id);return it==self.surfaces.end()?Surface{}:it->second->surface;}
    bool initialize(){const unsigned controls=touhou::vitacore::mathControls();
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
        if(!vertexWorker.start([controls]{
            touhou::breakdown::lane(touhou::breakdown::Vertex);
            if(!touhou::vitacore::bind("vertex-next-frame-helper",2)||sceKernelChangeThreadPriority(sceKernelGetThreadId(),191)<0)return false;
            SceKernelThreadInfo info{};info.size=sizeof(info);
            if(sceKernelGetThreadInfo(sceKernelGetThreadId(),&info)<0||info.currentPriority!=191)return false;
            touhou::vitacore::inheritMathControls(controls);
            const bool mathOK=touhou::vitacore::mathControls()==controls&&touhou::strictvec::selftest();
            bool bytesOK=mathOK&&touhou::vitaplan::vertexPreparationSelftest<State>();
#if defined(TH08_COLOUR_WORD_COMPARE) && TH08_COLOUR_WORD_COMPARE
            const bool colourBitsOK=touhou::colourbits::selftest();
            touhou_vita_log("[Vita math] core=%d colour_word_selftest=20000 passed=%d raw_bits_exact=1\n",sceKernelGetCpuId(),int(colourBitsOK));
            bytesOK=bytesOK&&colourBitsOK;
#endif
            touhou_vita_log("[Vita vertex worker] core=%d priority=%d audio_priority=160 mask_priority=190 controls=%08x strict_selftest=%d conversion_selftest=64 passed=%d gxm_calls=0 rng_calls=0\n",
                sceKernelGetCpuId(),info.currentPriority,touhou::vitacore::mathControls(),int(mathOK),int(bytesOK));
            return bytesOK;
        },[]{})){
            front.failure="vertex helper affinity/priority/math/bytes selftest failed";failed=true;
            touhou_vita_log("[Vita renderer] error: vertex helper initialization failed; no GPU rendering started\n");
            touhou_vita_log_flush();return false;
        }
#endif
        return worker.start([this,controls]{
        if(!touhou::vitacore::bind("render-prepare-gxm",1)){failed=true;return false;}
        touhou::vitacore::inheritMathControls(controls);
        render.reset(new Renderer(front.version,resolve,this));render->workerMode=true;
        const bool ok=render->initialize();failed=!ok;
        touhou::vitacore::snapshot("renderer-ready");return ok;
    },[this]{render.reset();surfaces.clear();});}
    // The snapshots last matched, by id (three captures a draw went through the map each time).
    struct CaptureMemo {u32 id=0;const Snapshot* snapshot=nullptr;} captureMemo[16];
    void forgetCapture(u32 id){auto& m=captureMemo[id&15u];if(m.id==id)m=CaptureMemo{};}
    void capture(u32 id){
        if(!id)return;const Surface s=front.resolve(front.owner,id);
        {const auto& m=captureMemo[id&15u];if(m.id==id&&m.snapshot->matches(s))return;}
        auto it=cached.find(id);
        if(it!=cached.end()&&it->second->matches(s)){captureMemo[id&15u]={id,it->second.get()};return;}
        const auto gpuVersion=gpuVersions.find(s.handle);
        // copy/resample writes version+1; draws/clear keep the current version.
        // At that exact version the CPU pixels are stale, not a new upload.
        // A CPU map/read barrier invalidates this proof before a later write.
        const bool gpuOwned=gpuVersion!=gpuVersions.end()&&gpuVersion->second==s.version;
        auto copy=std::make_shared<Snapshot>(s,!gpuOwned);snapshotBytes+=copy->bytes.size();cached[id]=copy;captureMemo[id&15u]={id,copy.get()};
        if(gpuOwned)copy->surface.render_target=true;
        recording.emplace_back([this,id,copy]{surfaces[id]=copy;});
    }
    void gpuWrite(u32 id,bool advance){auto it=cached.find(id);if(it!=cached.end())gpuVersions[it->second->surface.handle]=it->second->frontVersion+u32(advance);}
    void cpuAccess(u32 id){auto it=cached.find(id);if(it!=cached.end())gpuVersions.erase(it->second->surface.handle);else gpuVersions.erase(id);}
#if defined(TOUHOU_FRAME_ARENA) && TOUHOU_FRAME_ARENA
    struct RecordedState {State state;int stage;unsigned stageFrame;bool sprites;};
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
    using RecordedDraw=touhou::vitaplan::VertexSourceDraw;
#else
    struct RecordedDraw {Topology topology;u32 primitives,stride;size_t offset;};
#endif
    struct FrameArena {
        std::vector<RecordedState> states;
        std::vector<RecordedDraw> draws;
        std::vector<u8> bytes;
        size_t byteUsed=0;
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
        touhou::vitaplan::PreparedVertexFrame prepared;
#endif
        void clear(){states.clear();draws.clear();byteUsed=0;}
    } arenas[2];
    unsigned recordingArena=0;bool arenaPrepared=false;
    u32 arenaKey(size_t index)const{return (u32(recordingArena)<<31)|u32(index);}
    // Room in this frame's vertex arena for the caller to fill before it draws from it (no copy at the
    // draw). The arena never moves once it has its room, so the pointer stays good for the frame; null
    // when there is no room left (the caller then uses its own memory and draw() copies as before).
    // The arena has arenaRoom bytes from its first staging on; staging stops stageLimit bytes in, so that the
    // frame's ordinary draws (copied in after it) never make the vector grow and move under staged vertices.
    static constexpr size_t arenaRoom=7u*1024u*1024u,stageLimit=5u*1024u*1024u;
    unsigned stagedArenas=0;   // arenas with vertices staged since the last present
    void* stage(size_t byteCount){
        auto* packet=&arena();stagedArenas|=1u<<recordingArena;if(packet->bytes.capacity()<arenaRoom)packet->bytes.reserve(arenaRoom);
        const size_t padding=(16-packet->byteUsed%16)%16,offset=packet->byteUsed+padding;
        if(offset+byteCount>stageLimit)return nullptr;
        packet->byteUsed=offset+byteCount;if(packet->bytes.size()<packet->byteUsed)packet->bytes.resize(packet->byteUsed);
        return packet->bytes.data()+offset;
    }
    size_t lastDrawMark=~size_t(0);unsigned statesReused=0;
    FrameArena& arena(){
        auto& a=arenas[recordingArena];
        // An arena that holds vertices staged in this frame (stage()) keeps them when a barrier in the middle
        // of the frame brings it round again: the next records go after them.
        if(!arenaPrepared){if(stagedArenas&(1u<<recordingArena)){a.states.clear();a.draws.clear();}else a.clear();arenaPrepared=true;}
        return a;
    }
#endif
    void state(){
#if defined(TOUHOU_FRAME_ARENA) && TOUHOU_FRAME_ARENA
        capture(front.state.texture);capture(front.state.target);capture(front.state.depth);
        auto* packet=&arena();const size_t index=packet->states.size();
        packet->states.push_back({front.state,frameStage,frameStageFrame,spritePhase});
        // Two words of capture (this and arena+index in one): std::function keeps that inside itself here;
        // with three it allocated for every command (two a draw, freed on the render thread).
        const u32 key=arenaKey(index);
        recording.emplace_back([this,key]{
            const auto& row=arenas[key>>31].states[key&0x7fffffffu];render->state=row.state;
            frameStage=row.stage;frameStageFrame=row.stageFrame;spritePhase=row.sprites;
        });
#else
        const State copy=front.state;capture(copy.texture);capture(copy.target);capture(copy.depth);
        const int stage=frameStage;const unsigned stageFrame=frameStageFrame;const bool sprites=spritePhase;
        recording.emplace_back([this,copy,stage,stageFrame,sprites]{render->state=copy;frameStage=stage;frameStageFrame=stageFrame;spritePhase=sprites;});
#endif
    }
    template<class F> void command(F action){recording.emplace_back([this,action=std::move(action)]{
        if(!failed.load(std::memory_order_relaxed)){action(*render);if(*render->error())failed.store(true,std::memory_order_release);}
    });}
    void publish(){
        if(recording.empty())return;
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
        auto* packet=&arena();packet->prepared.begin(packet->draws.size());
        touhou::vitacore::FrameWorker::Tasks preparation;
        preparation.emplace_back([this,packet
#if defined(TH08_FRAME_BREAKDOWN) && TH08_FRAME_BREAKDOWN
            ,diagnosticFrame=unsigned(front.stats.frames)
#endif
        ]{
            {touhou::breakdown::Scope convertScope(touhou::breakdown::Convert);
            const bool ok=touhou::vitaplan::prepareVertexFrame(packet->states,packet->draws,packet->bytes,packet->prepared,vertexWorkspace,+[]()->std::uint64_t{return now();});
            // Last access to this packet by this task is its completion notice.
            packet->prepared.finish(ok);
            }
#if defined(TH08_FRAME_BREAKDOWN) && TH08_FRAME_BREAKDOWN
            touhou::breakdown::boundary(touhou::breakdown::Vertex,diagnosticFrame);
#endif
        });
        const auto submittedAt=now();{touhou::breakdown::Scope scope(touhou::breakdown::VertexSlot);vertexWorker.submit(std::move(preparation));}vertexSubmitBlockedUs+=now()-submittedAt;
        // Retain a final lifetime barrier, but do not block the first draw on
        // unrelated later vertices. Each draw below waits for its own prefix.
        recording.emplace_back([this,packet]{
            const auto started=now();bool ok=false;{touhou::breakdown::Scope scope(touhou::breakdown::VertexGate);ok=packet->prepared.wait();}
            if(render->device)render->device->frame.helperVertexWaitUs+=now()-started;
            if(!ok){
                touhou_vita_log("[Vita renderer] error: sealed vertex packet conversion failed; remaining draws skipped\n");
                touhou_vita_log_flush();failed=true;
            }
            const auto frames=completedFrames.load(std::memory_order_acquire);
            if(frames&&frames%600==0)touhou_vita_log("[Vita vertex pool] frame=%u current_arena_kb=%u retained_draw_slots=%u (CPU-only high-water pool, two arenas total)\n",
                frames,unsigned(packet->prepared.storageBytes()/1024),unsigned(packet->prepared.draws.size()));
        });
#endif
        const auto begin=now();{touhou::breakdown::Scope scope(touhou::breakdown::RenderSlot);worker.submit(std::move(recording));}recording.clear();recording.reserve(1024);lastDrawMark=~size_t(0);blockedUs+=now()-begin;producerWaitTotalUs=blockedUs;
#if defined(TOUHOU_FRAME_ARENA) && TOUHOU_FRAME_ARENA
        // submit waits for the PREVIOUS packet, not this packet. With exactly
        // one in flight, the opposite arena is already complete and may be
        // reused. Flip for every packet, including mid-frame read barriers.
        recordingArena^=1;arenaPrepared=false;
#endif
    }
    void barrier(){publish();touhou::breakdown::Scope scope(touhou::breakdown::RenderSlot);worker.drain();}
    // DIAGNOSTIC (TOUHOU_DRAW_TIMERS): the recording thread's own time in draw(), and state()'s part of it.
    unsigned long long frontDrawUs=0,frontStateUs=0;unsigned frontDraws=0;
    void draw(Topology topology,u32 primitives,const void* data,u32 stride,const void* indices,IndexType type){
        const unsigned long long f0=tnow();
        struct Front {RenderPipeline& p;unsigned long long f0;~Front(){if(f0){p.frontDrawUs+=tnow()-f0;++p.frontDraws;
            if(p.frontDraws>=60000){touhou_vita_log("GXM front draws=%u record_us_per_draw=%.2f state_us_per_draw=%.2f states_reused=%u\n",p.frontDraws,double(p.frontDrawUs)/p.frontDraws,double(p.frontStateUs)/p.frontDraws,p.statesReused);p.statesReused=0;p.frontDraws=0;p.frontDrawUs=p.frontStateUs=0;}}}} front_timer{*this,f0};
        if(!data||!primitives)return;state();if(f0)frontStateUs+=tnow()-f0;
        gpuWrite(front.state.target,false);
        const size_t count=touhou::graphics::vertex_count(topology,primitives);
        if(!stride||count>size_t(16u*1024u*1024u)/stride){front.failure="invalid frame snapshot size";failed=true;return;}
        const size_t byteCount=count*stride;
#if defined(TOUHOU_FRAME_ARENA) && TOUHOU_FRAME_ARENA
        auto* packet=&arena();
        // Vertices the caller already wrote into this arena (stage()): the draw records where they are.
        const auto* given=static_cast<const u8*>(data);
        const bool staged=!indices&&!packet->bytes.empty()&&given>=packet->bytes.data()&&given+byteCount<=packet->bytes.data()+packet->byteUsed;
        const size_t padding=staged?0:(16-packet->byteUsed%16)%16;
        if(!staged&&packet->bytes.max_size()-packet->byteUsed<padding+byteCount){front.failure="frame arena overflow";failed=true;return;}
        const size_t offset=staged?size_t(given-packet->bytes.data()):packet->byteUsed+padding;
        if(!staged){packet->byteUsed=offset+byteCount;if(packet->bytes.size()<packet->byteUsed)packet->bytes.resize(packet->byteUsed);}
        auto* output=packet->bytes.data()+offset;
        if(!staged)
#else
        std::vector<u8> bytes(byteCount);auto* output=bytes.data();
#endif
        {
        if(indices)for(size_t i=0;i<count;++i){u32 index=0;
            if(type==IndexType::UInt16){u16 n;std::memcpy(&n,static_cast<const u8*>(indices)+i*2,2);index=n;}
            else std::memcpy(&index,static_cast<const u8*>(indices)+i*4,4);
            std::memcpy(output+i*stride,static_cast<const u8*>(data)+size_t(index)*stride,stride);
        }else std::memcpy(output,data,byteCount);}
        recordBytes+=byteCount;
#if defined(TOUHOU_FRAME_ARENA) && TOUHOU_FRAME_ARENA
        const size_t drawIndex=packet->draws.size();packet->draws.push_back({topology,primitives,stride,offset
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
            ,packet->states.size()-1
#endif
        });
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
        command([packet,drawIndex](Renderer& r){
            const auto& d=packet->draws[drawIndex];
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
            const auto started=now();bool ready=false;{touhou::breakdown::Scope scope(touhou::breakdown::VertexGate);ready=packet->prepared.waitForDraw(drawIndex);}
            if(r.device)r.device->frame.helperVertexWaitUs+=now()-started;
            if(!ready){
                if(r.device)r.device->fail("sealed vertex snapshot conversion failed; no draw issued");
                return;
            }
            struct PreparedScope {PreparedScope(const touhou::vitaplan::PreparedVertexDraw& draw){preparedVertexDraw=&draw;}~PreparedScope(){preparedVertexDraw=nullptr;}} scope(packet->prepared.draws[drawIndex]);
#endif
            r.draw(d.topology,d.primitives,packet->bytes.data()+d.offset,d.stride);
        });
#else
        {const u32 key=arenaKey(drawIndex);   // two words, as the state command above
            recording.emplace_back([this,key]{
                if(failed.load(std::memory_order_relaxed))return;
                const auto& a=arenas[key>>31];const auto& d=a.draws[key&0x7fffffffu];
                render->draw(d.topology,d.primitives,a.bytes.data()+d.offset,d.stride);
                if(*render->error())failed.store(true,std::memory_order_release);
            });lastDrawMark=recording.size();}
#endif
#else
        command([topology,primitives,stride,bytes=std::move(bytes)](Renderer& r){r.draw(topology,primitives,bytes.data(),stride);});
#endif
    }
    bool present(u32 id){
        capture(id);state();
        command([this,id](Renderer& r){r.present(id);if(!*r.error())completedFrames.fetch_add(1,std::memory_order_release);});publish();stagedArenas=0;++submitted;spritePhase=false;
        if(submitted==1||submitted%600==0){
            touhou_vita_log("[Vita pipeline] submitted_frames=%llu completed_frames=%u completed_packets=%u max_inflight=1 dropped=0 game_core=%d queued_vertex_kb=%llu snapshot_kb=%llu producer_wait_ms=%.2f\n",
                submitted,completedFrames.load(std::memory_order_acquire),worker.finished(),sceKernelGetCpuId(),recordBytes/1024,snapshotBytes/1024,blockedUs/1000.0);
            recordBytes=snapshotBytes=blockedUs=0;
#if defined(TH08_VERTEX_WORKER) && TH08_VERTEX_WORKER
            touhou_vita_log("[Vita vertex pipeline] submitted_frames=%llu helper_submit_wait_ms=%.3f max_render_inflight=1 dropped=0\n",submitted,vertexSubmitBlockedUs/1000.0);
            vertexSubmitBlockedUs=0;
#endif
        }
        return !failed.load(std::memory_order_acquire);
    }
};
State::State(){for(auto& m:matrix)m=identity;}
Renderer* current(){return active;}void set_current(Renderer* renderer){active=renderer;}
Renderer::Renderer(int v,Resolve r,void* p):version(v),resolve(r),owner(p){}
Renderer::~Renderer(){delete async;delete device;if(active==this)active=nullptr;}
bool Renderer::initialize(){
    if(workerMode){device=new GxmDevice(*this);return device->initialize();}
    if(FILE* f=std::fopen("vita-render-serial.txt","rb")){std::fclose(f);workerMode=true;device=new GxmDevice(*this);
        touhou_vita_log("[Vita pipeline] diagnostic synchronous renderer on game core; normal mode is max_inflight=1\n");
        if(!device->initialize())return false;set_current(this);return true;}
    async=new RenderPipeline(*this);if(!async->initialize()){failure="render worker initialization failed";return false;}
    set_current(this);return true;
}
const char* Renderer::error()const {return async&&async->failed.load(std::memory_order_acquire)?"render worker failed; see runtime.log":failure.c_str();}
void Renderer::flush(){} // Draws are submitted in order; do not force tile-store/sync.
void Renderer::discard(){pending=0;}
void Renderer::transform(MatrixKind kind,const void* matrix){if(u32(kind)<state.matrix.size())std::memcpy(state.matrix[u32(kind)].data(),matrix,64);}
void Renderer::viewport(const Viewport& value){state.viewport=value;}
void Renderer::draw(Topology topology,u32 count,const void* data,u32 stride,const void* indices,IndexType type){++stats.calls;++frame_draws;state.stride=stride;if(async)async->draw(topology,count,data,stride,indices,type);else if(device)device->draw(topology,count,data,stride,indices,type);}
void Renderer::draw_timed(Topology p,u32 n,const void* v,u32 s,const void* i,IndexType t){draw(p,n,v,s,i,t);}
void Renderer::draw_batch(u32 n,const void* v,u32 s){draw(Topology::Triangles,n,v,s);}
void Renderer::clear(u32 flags,u32 color,float depth,u32 stencil,const i32* rects,u32 count){
    if(async){async->state();std::vector<i32> boxes;if(rects)boxes.assign(rects,rects+size_t(count)*4);
        async->gpuWrite(state.target,false);
        async->command([flags,color,depth,stencil,count,boxes=std::move(boxes)](Renderer& r){r.clear(flags,color,depth,stencil,boxes.empty()?nullptr:boxes.data(),count);});return;}
    if(!device)return;auto* output=device->target();if(!output)return;float value[4];rgba(color,value);
    if(output->opaque)value[3]=1;   // X-format target: its alpha reads as 1
    const auto& v=state.viewport;const i32 fallback[]={i32(v.x),i32(v.y),i32(v.x+v.width),i32(v.y+v.height)};if(!rects){rects=fallback;count=1;}
    if((flags&2)&&state.depth){device->beforeDepthClear(state.depth,rects,count);output=device->target();if(!output)return;}
    for(u32 i=0;i<count;++i){const auto* r=rects+i*4;if(!device->checked(device->gpu.clear(flags&1,flags&2,value,depth,r[0],r[1],r[2]-r[0],r[3]-r[1])))return;}output->rendered=true;}
void Renderer::copy(u32 a,const i32* r,u32 b,const i32* p){
    if(async){async->capture(a);async->capture(b);std::vector<i32> rect,point;if(r)rect.assign(r,r+4);if(p)point.assign(p,p+2);
        async->gpuWrite(b,true);
        async->command([a,b,rect=std::move(rect),point=std::move(point)](Renderer& g){g.copy(a,rect.empty()?nullptr:rect.data(),b,point.empty()?nullptr:point.data());});return;}
    if(device)device->copy(a,r,b,p);
}
bool Renderer::resample(u32 a,const i32* from,u32 b,const i32* to,const float* weights,u32,u32){
    if(async){if(weights||a==b||!from||!to||from[2]<=from[0]||from[3]<=from[1]||to[2]<=to[0]||to[3]<=to[1])return false;
        async->capture(a);async->capture(b);const std::vector<i32> src(from,from+4),dst(to,to+4);
        async->gpuWrite(b,true);
        async->command([a,b,src,dst](Renderer& r){if(!r.resample(a,src.data(),b,dst.data(),nullptr,0,0))r.failure="queued resample failed";});return true;}
    if(!device)return false;return device->resample(a,from,b,to,weights);
}
void Renderer::read(u32 id){
    if(async){async->capture(id);const Surface original=resolve(owner,id);
        async->command([this,id,original](Renderer& r){auto old=async->surfaces[id];auto temporary=std::make_shared<RenderPipeline::Snapshot>(Surface{});temporary->surface=original;
            async->surfaces[id]=temporary;r.read(id);async->surfaces[id]=old;});
        async->barrier();async->cpuAccess(id);async->forgetCapture(id);async->cached.erase(id);return;}
    if(device)device->read(id);
}
void Renderer::release(u32 id){
    if(async){async->command([this,id](Renderer& r){r.release(id);async->surfaces.erase(id);});async->cpuAccess(id);async->forgetCapture(id);async->cached.erase(id);return;}
    if(!device)return;for(const auto& p:device->pendingDepth)if(p.texture==id||p.target==id||p.state.depth==id){device->flushPendingDepth();break;}auto it=device->images.find(id);if(it!=device->images.end()){device->gpu.destroyTexture(it->second.texture);device->images.erase(it);}auto z=device->depths.find(id);if(z!=device->depths.end()){device->gpu.destroyDepth(z->second.buffer);device->depths.erase(z);}
}
void Renderer::prepare(u32 id){
    if(async){async->capture(id);async->command([id](Renderer& r){r.prepare(id);});return;}
    if(!device)return;const auto s=resolve(owner,id);if(s.format==PixelFormat::Depth16||s.format==PixelFormat::Depth24||s.format==PixelFormat::Depth24Stencil8)device->depth(id,s.width,s.height);else device->image(id);
}void Renderer::preconvert(u32 id){prepare(id);}
#if defined(TH10_STAGE_VERTICES) && TH10_STAGE_VERTICES
void* Renderer::stage_vertices(u32 bytes){
#if defined(TOUHOU_FRAME_ARENA) && TOUHOU_FRAME_ARENA
    return async?async->stage(bytes):nullptr;
#else
    (void)bytes;return nullptr;
#endif
}
#endif
#if defined(TH10_FAST_TEXT_UPLOAD) && TH10_FAST_TEXT_UPLOAD
// A rectangle of a CPU-owned texture (the text atlas). The owner's pixels are written here; the caller
// then moves the owner version by one. With a render thread, the snapshot that thread holds gets the
// same rectangle as a recorded command (in order with the draws) and only that rectangle is converted
// and uploaded, instead of a wait for the thread, a new copy of the whole surface and a whole upload.
bool Renderer::write_rect(u32 id,const i32* r,const u8* pixels,u32 pitch){
    const auto s=resolve(owner,id);
    if(!s.data||!r||!pixels||r[0]<0||r[1]<0||r[2]<=r[0]||r[3]<=r[1]||u32(r[2])>s.width||u32(r[3])>s.height||s.render_target)return false;
    const u32 bytes=bpp(s.format),w=u32(r[2]-r[0]),h=u32(r[3]-r[1]);if(!bytes||pitch<w*bytes)return false;
    if(!async)return false;   // the caller's lock path
    if(async->gpuVersions.find(s.handle)!=async->gpuVersions.end())return false;   // the GPU may hold newer pixels: lock path (reads back)
    for(u32 y=0;y<h;++y)std::memcpy(s.data+size_t(u32(r[1])+y)*s.pitch+size_t(r[0])*bytes,pixels+size_t(y)*pitch,size_t(w)*bytes);
    auto it=async->cached.find(id);
    if(it==async->cached.end())return true;   // not with the render thread yet: the next use takes the whole surface
    auto snapshot=it->second;
    if(!snapshot->matches(s)||snapshot->bytes.empty()){async->forgetCapture(id);async->cached.erase(it);return true;}
    const u32 oldVersion=s.version;snapshot->frontVersion=oldVersion+1;
    auto copy=std::make_shared<std::vector<u8>>(size_t(w)*h*bytes);
    for(u32 y=0;y<h;++y)std::memcpy(copy->data()+size_t(y)*w*bytes,pixels+size_t(y)*pitch,size_t(w)*bytes);
    const i32 x0=r[0],y0=r[1],x1=r[2],y1=r[3];
    async->command([this,id,snapshot,copy,oldVersion,x0,y0,x1,y1,w,h,bytes](Renderer& render){
        auto& surface=snapshot->surface;
        for(u32 y=0;y<h;++y)std::memcpy(snapshot->bytes.data()+size_t(u32(y0)+y)*surface.pitch+size_t(x0)*bytes,copy->data()+size_t(y)*w*bytes,size_t(w)*bytes);
        surface.version=oldVersion+1;
        auto held=async->surfaces.find(id);
        const i32 rectangle[4]{x0,y0,x1,y1};
        if(held!=async->surfaces.end()&&held->second==snapshot&&render.device)render.device->imageRect(id,oldVersion,rectangle);
    });
    return true;
}
#endif
void Renderer::present(u32 id){pending=id;++stats.frames;presented_draws=frame_draws;frame_draws=0;if(!defer)commit();}
bool Renderer::commit(){if(!pending||(!device&&!async))return false;const auto id=pending;pending=0;if(async?!async->present(id):!device->present(id))return false;++stats.presentations;return true;}
}
extern "C" {
int touhou_vita_graphics_ok(){auto* r=touhou::sdl::current();return !r||!*r->error();}
void headless_set_hash(bool){}
const touhou::sdl::Statistics* sdl_stats(){static touhou::sdl::Statistics empty;auto* r=touhou::sdl::current();return r?&r->stats:&empty;}
void sdl_defer(int value){if(auto* r=touhou::sdl::current())r->defer=value!=0;}
int sdl_commit(){auto* r=touhou::sdl::current();return r&&r->commit();}
const char* sdl_error(){auto* r=touhou::sdl::current();return r?r->error():"no native GXM renderer";}
int sdl_version(){return 0;}
double sdl_ticks(){return double(touhou_vita_time_us())/1000;}
// Titles report the stage and its frame number every tick (shots by stage frame).
void touhou_vita_frame_info(int stage,unsigned stageFrame){touhou::sdl::frameStage=stage;touhou::sdl::frameStageFrame=stageFrame;}
// The stage background of this frame is complete: textured draws stop writing depth until the frame is presented.
void touhou_vita_stage_background_done(){touhou::sdl::spritePhase=true;}
}
