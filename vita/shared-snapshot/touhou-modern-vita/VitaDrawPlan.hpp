#pragma once
// Pass planner for the native Vita renderer (TH08/TH10/TH11, 2026-10-13).
//
// The real Vita runs only three fragment programs reliably (shaders/proven_*.gxp):
//   Uniform     = tint                      (proven_uniform_f, uniform uClearColor)
//   Diffuse     = interpolated vertex color  (proven_diffuse_f, TEXCOORD1)
//   TextureTint = texel * tint               (proven_tint_f, uniform tint)
// The 849-instruction combine program (draw_f.gxp) and texel*a+b (texmad_f) stop
// the GPU, so nothing here ever asks for them.
//
// The games' draws are the D3D9-style combiner of portable/sdl/Shaders.hpp
// (texture stage colour/alpha operations, vertex fog, alpha test, blending).
// This planner turns one such draw into passes of the three programs with
// fixed-function blending. Per pixel products that no single program can make
// (texel x per-vertex value) use the target's alpha channel as a scratch value:
// the same geometry is drawn several times, and the scratch is only valid for
// triangles that do not overlap on screen, so those passes run per group of
// non-overlapping consecutive triangles (TH06's fogPasses, generalised).
//
// No GXM / Vita headers: the same code runs in the PC check
// (hostref/RefRaster.hpp) that draws the pass list in software and compares it
// with the reference shader semantics.
#include <cstdint>
#include <array>
#include <map>
#include <vector>
#include <limits>
#include "MaskChunkCertificate.hpp"
#include "MaskWorkBalance.hpp"
#include "VertexGeometryFacts.hpp"
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
#include "GpuMaskCommands.hpp"
#endif
#if defined(TH08_MASK_FINE_USAGE) && TH08_MASK_FINE_USAGE
#include "FineMaskUsage.hpp"
#endif
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
#include "FrameWorker.hpp"
#include <memory>
#endif

namespace touhou::vitaplan {
using u8 = std::uint8_t;
using u32 = std::uint32_t;

// Same layout as touhou::vita::Vertex (GxmRenderer.hpp): staged as is.
struct Vertex {
    float position[4];   // clip space, 0 <= z <= w
    float diffuse[4];    // RGBA 0..1
    float uv[2];
    float specular[4];   // RGBA 0..1
    float fog[4];        // fog colour RGB, [3] = fog factor (unclamped; 1 = no fog)
};

enum class Program : u8 { Uniform, Diffuse, TextureTint };
// Numbering of touhou::graphics::BlendFactor / BlendEquation / Topology.
enum class Factor : u8 { Zero, One, SrcColor, InvSrcColor, SrcAlpha, InvSrcAlpha, DstAlpha, InvDstAlpha, DstColor, InvDstColor, SrcAlphaSaturate };
enum class Equation : u8 { Add, Subtract, ReverseSubtract, Min, Max };
enum class Topology : u8 { Points, Lines, LineStrip, Triangles, Strip, Fan };
enum : u8 { MaskR = 1, MaskG = 2, MaskB = 4, MaskA = 8, MaskRGB = 7, MaskRGBA = 15 };

struct Blend {
    bool enable = false;
    Factor src = Factor::One, dst = Factor::Zero, srcA = Factor::One, dstA = Factor::Zero;
    Equation eq = Equation::Add, eqA = Equation::Add;
};

// Texels of a texture that pass an alpha test, as rectangles (texel coordinates).
// The alpha test decides which texels write depth; no Vita program can discard,
// so a draw that writes depth through transparent texels writes its depth in a
// separate pass over these rectangles only (Uniform program, colour writes off).
struct AlphaMask {
    struct Rect { std::uint16_t x0, y0, x1, y1; };   // [x0, x1) x [y0, y1)
    u32 width = 0, height = 0, cell = 32, cellsX = 0, cellsY = 0;
    u8 compare = 7; u32 ref = 0;
    // Blocks of block x block texels (a block counts when any texel passes: a little
    // more depth, far fewer rectangles), and the edge moved outwards by `dilate`
    // texels: with bilinear filtering a low reference passes almost up to the
    // neighbouring transparent texel's centre (dilate = 0.5 - ref / 255).
    u32 block = 2; float dilate = 0;
    u32 serial = 0;   // changes with every build (cache key: a rebuilt mask may reuse the address)
    std::vector<Rect> rects;
    std::vector<u32> cellStart, cellRects;   // rect indices per cell of `cell` x `cell` texels
    // rgba: 4 bytes per texel, alpha at +3, rows `pitch` bytes apart.
    // pixelStride=1 accepts a cached alpha-only plane; default RGBA remains unchanged.
    void build(const u8 *rgba, u32 pitch, u32 width, u32 height, u8 compare, u32 ref, u32 pixelStride=4);
};

// Vertex arrays a pass can draw from (all the same length and order, except ArrayMask).
enum Array : u8 {
    ArrayGeometry,   // positions/uv; diffuse unused (TextureTint, Uniform passes) or the draw's colour (Diffuse single pass)
    ArrayAdd,        // diffuse.rgb = additive term B (fog colour part, ADD ops), alpha 1
    ArrayAlpha,      // diffuse.a = the per-vertex alpha factor M.a (or the untextured alpha)
    ArrayScale0,     // diffuse.a = per-vertex texel multiplier (all channels, or red)
    ArrayScale1,     // green
    ArrayScale2,     // blue
    ArrayMask,       // depth-only triangles over the texels that pass the alpha test (own length)
    ArrayCount
};
using ColourVertex=std::array<float,8>; // position[4], diffuse[4]; same float bits, no quantization
static_assert(sizeof(ColourVertex)==32);

struct Pass {
    Program program = Program::TextureTint;
    u8 array = ArrayGeometry;
    u8 mask = MaskRGBA;
    bool depthWrite = false;
    bool texture = false;         // sample the draw's texture (otherwise a white texel)
    Topology topology = Topology::Triangles;
    Blend blend;
    float tint[4] = {1, 1, 1, 1};
    u32 first = 0, count = 0;     // vertex range in the array
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    bool gpuMaskCommands=false; // first/count index ordered commands, not vertices
#endif
};

struct Arg { u8 source = 0; bool complement = false, alphaOnly = false; };   // source: diffuse 0, texture 1, factor 2, specular 3
struct Combiner { u8 op = 3; Arg first{1}, second{}; };                       // op: graphics::ColorOperation numbering

struct Input {
    const Vertex *vertices = nullptr;
    u32 count = 0;
    GeometryFacts geometryFacts; // self-contained immutable conversion metadata, no borrowed lifetime
    Topology topology = Topology::Triangles;
    bool texture = false;         // a texture is bound (the combiner is active)
    bool textureOpaque = false;   // its format has no alpha (texel alpha is always 1)
    Combiner color, alpha;
    float factor[4] = {1, 1, 1, 1};
    bool fog = false;
    float fogColor[3] = {0, 0, 0};
    Blend blend;
    u8 mask = MaskRGBA;           // the game's colour write mask
    bool alphaTest = false;
    u8 alphaCompare = 7;          // graphics::Compare numbering
    u32 alphaRef = 0;
    bool depthTest = false, depthWrite = false;
    u8 depthCompare = 7;          // graphics::Compare numbering (used when depthTest)
    // A masked depth write of a draw whose own depth test is ALWAYS does not change its colour: the
    // caller may keep it back (maskDeferred) and draw it with buildMask() only if something later
    // tests that depth before it is cleared (TH08 sprites write depth nothing reads).
    bool deferDepthMask = false;
    bool deferLastDepthGroup=false; // caller handles the returned original-triangle subset
    bool targetOpaque = false;    // X-format target (Bgrx8, Rgb565, ...): its alpha must stay 1
    bool hardwareColourClip=false; // measured exact colour-store clip; NEVER a depth scissor
    // The bound texture's alpha-test texels (see AlphaMask) for a texel threshold: the game tests
    // texel alpha x the draw's alpha factor, so the planner asks for ceil(ref / factor alpha).
    const AlphaMask *(*depthMask)(void *user, u8 compare, u32 texelRef) = nullptr;
    void *depthMaskUser = nullptr;
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    bool gpuMaskTransform=false; // opt-in; crossing masks retain CPU clipping
#endif
};

struct Stats {
    std::uint64_t maskSourceVertices=0;
    std::uint64_t maskGpuVertices=0,maskGpuDraws=0,maskGpuFallbackVertices=0;
    std::uint64_t maskWholeFastVertices=0,maskMixedScalarVertices=0;
    std::uint64_t maskCertifiedInsideVertices=0,maskWalkedTriangles=0,maskClipIntersections=0;
    std::uint64_t maskEarlyRejectedTriangles=0;
    std::uint64_t maskPositionCacheHits=0,maskPositionCacheMisses=0,maskCachedSourceVertices=0;
    std::uint64_t maskChunkTests=0,maskChunkSkippedVertices=0,maskChunkInsideVertices=0;
    std::uint64_t maskDirectInsideVertices=0;
    std::uint64_t maskUniqueProjectedVertices=0,maskDuplicateCopiedVertices=0;
#if defined(TH08_MASK_GLOBAL_REUSE_DIAG) && TH08_MASK_GLOBAL_REUSE_DIAG
    std::uint64_t maskGlobalUniqueProjected=0,maskGlobalDuplicateProjected=0;
#endif
    std::uint64_t maskFineTests=0,maskFineSkippedVertices=0,maskFineInsideVertices=0;
    std::uint64_t maskFineProjectionSkippedVertices=0;
    std::uint64_t maskFineUsageLookups=0;
    std::uint64_t maskWorkerJobs=0,maskWorkerSourceVertices=0,maskWorkerWaitUs=0;
    std::uint64_t maskParentWorkUs=0,maskHelperWorkUs=0,maskBalanceUnits=0;
    std::uint64_t maskSubjobSplits=0;
    std::uint64_t maskGroupedPhaseUs=0,maskSetupPhaseUs=0,maskDeferredPhaseUs=0;
    std::uint64_t maskGroupedSourceVertices=0,maskDeferredSourceVertices=0;
    std::uint64_t buildFrontUs=0,buildGeometryUs=0,buildEvaluateUs=0,buildClassifyUs=0,buildEmitUs=0;
    std::uint64_t preparedGeometryDraws=0;
    std::uint64_t maskOutsideBatchVertices=0;
    std::uint64_t maskUs=0,maskInterpUs=0,maskClipUs=0,viewportUs=0,fogUs=0,groupsUs=0;
    std::uint64_t evaluateUs=0,classifyUs=0,emitUs=0;
    u32 fusedAlphaScales=0;
    u32 directionHits=0,directionMisses=0;
    u32 maskSkippedPlanes=0;
    u32 sharedChannels=0,unitScales=0;
    // Per frame (reset by the caller).
    u32 draws = 0, passes = 0, singlePasses = 0, groups = 0, groupPasses = 0;
    u32 triangles = 0, splitTriangles = 0, culledAlphaTriangles = 0, viewportClipped = 0;
    u32 runs = 0;
    u32 hardwareColourClippedDraws=0;
    // Approximations, counted per draw (each is visible in the log; nothing is hidden).
    u32 unsupportedCombiner = 0;  // texel^2, texel alpha in RGB, negative texel multiplier
    u32 clampApprox = 0;          // combiner can exceed 1 before the clamp (ADD, MODULATE2X ...)
    u32 alphaTestIgnored = 0;     // alpha test changes the colour here but is not emulated
    u32 alphaTestDepth = 0;       // depth written by texels the alpha test would have rejected
    u32 alphaTargetApprox = 0;    // scratch passes on a target whose alpha is sampled later
    u32 gouraudApprox = 0;        // product of two per-vertex values interpolated per vertex
    u32 blendUnsupported = 0;     // a blend the multi-pass form does not cover (drawn single pass)
    u32 stepMaskGroups = 0;       // alpha test emulated with the 8-doubling step mask
    u32 maskedDepthDraws = 0, maskTriangles = 0, maskFallbacks = 0, maskCacheMisses = 0;   // depth written over alpha-test texels only
    u32 alphaTestFaint = 0;       // alpha test with reference > 1 on SRC_ALPHA blending: texels of alpha 1..ref-1 blend in faintly
    void clear() { *this = Stats(); }
};

class Planner {
    friend bool maskAlphaSelftest();
public:
    // Builds `passes` (in order) and the vertex arrays they use.
    // Returns false when there is nothing to draw.
    bool build(const Input &input);
    // TH08 fragment path: retain only viewport clipping, no fog subdivision,
    // alpha-mask geometry, overlap grouping or scratch-alpha multipass work.
    bool buildFragmentGeometry(const Input& input,Topology& topology);
    // After build(): its masked depth was kept back (Input::deferDepthMask); the caller keeps the vertices.
    bool maskDeferred = false;
    u32 maskDeferredFirst=0,maskDeferredTriangles=0;
    const Vertex* deferredMaskVertices()const{return originals.data()+size_t(maskDeferredFirst)*3;}
    // Only the masked depth pass of a draw (for a kept-back one). Returns false when nothing writes depth.
    bool buildMask(const Input &input);
    std::vector<Pass> passes;
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    std::vector<GpuMaskCommand> gpuMaskCommands;
#endif
    // Array contents. ArrayGeometry may be the input vertices themselves
    // (geometryIsInput) when the draw stays a single pass in its own topology.
    const Vertex *array(u8 which) const;
    u32 arrayVertices(u8 which = ArrayGeometry) const { return which == ArrayMask ? maskVertexCount : vertexCount; }
    bool arrayUsed(u8 which) const { return (used >> which) & 1; }
    const std::array<float,4>* maskPositions() const { return maskOutputPositions.data(); }
    const ColourVertex* colourArray(u8 which)const {return which<ArrayCount&&(colourUsed&(1u<<which))?colourArrays[which].data():nullptr;}
    Stats stats;
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
    // The caller owns this already-started numeric-only worker and drains it
    // before destruction. Each mask call joins before any input/cache changes.
    void setMaskWorker(touhou::vitacore::FrameWorker* worker,std::uint64_t (*clock)()=nullptr){
        maskWorker=worker;
        maskWorkClock=clock;
        if(worker&&!maskPeer)maskPeer.reset(new Planner);
    }
#endif
private:
    struct Term { float m[4], b[4]; };   // value = texel * m + b, per channel (alpha uses texel alpha)
    bool evaluate(const Input &in, const Vertex &v, Term &out, u32 &flags) const;
    void emitSingle(const Input &in, u32 first, u32 count, Topology topology, const Term &term, bool untextured);
    void emitGroup(const Input &in, u32 firstTriangle, u32 triangleCount);
    void emitStepMask(const Input &in, u32 firstTriangle, u32 triangleCount);
    void expand(const Input &in);
    void splitFog(const Input &in);
    void clipViewport();
    void cullViewportOnly();
    void appendDepthToViewport(std::vector<Vertex>& tris,size_t count);
    void alphaClip(const Input &in);
    int maskDepth(const Input &in, const Vertex *triangles, u32 firstTriangle, u32 triangleCount, u32 &maskFirst, u32 &maskCount);   // 0 emitted, 1 nothing passes, 2 no mask
    void clipTrianglesToViewport(std::vector<Vertex> &tris, size_t from);
    static void clipTriangle(const Vertex *v, std::vector<Vertex> &out);   // appends the part of one triangle inside the viewport
    void emitRange(const Input &in, u32 firstTriangle, u32 endTriangle, bool stepMask);
    Pass base(const Input &in) const;
    std::vector<Vertex> arrays[ArrayCount];
    std::vector<ColourVertex> colourArrays[ArrayCount];
    u32 colourUsed=0;
    std::vector<Vertex> scratch, originals, clipScratch;   // originals: the draw's triangles before clipping / fog bands (mask source)
    std::vector<u32> source, sourceScratch;   // per triangle of ArrayGeometry: its original triangle
    std::vector<Term> terms;         // per vertex of the expanded list
    std::vector<u8> kinds;           // per triangle: 0 untextured, 1 uniform texel x tint, 2 multi-pass
    struct Box { float x[3], y[3], minX, maxX, minY, maxY; bool unbounded; };
    struct Grouping {   // overlap bookkeeping of groups(); one per nesting level
        std::vector<Box> boxes;
        std::vector<int> grid[16 * 16];
        std::vector<int> touched;
        std::vector<u32> tested;
        u32 stamp = 1;
    };
    Grouping grouping, outerGrouping;
    // Mask triangles of a sprite triangle as barycentric weights, keyed by mask and the triangle's UVs
    // (the same sprites come back every frame; only the positions move).
    struct MaskKey { const AlphaMask *mask; u32 serial; float uv[6]; bool operator<(const MaskKey &o) const; };
    struct Bary { float l[3]; };
    struct MaskWeights {
        std::vector<Bary> vertices; std::vector<u8> safe; bool allSafe=true;
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
        std::shared_ptr<const std::vector<GpuMaskVertex>> gpuWeights;
#if defined(TH08_GPU_MASK_CPU_DEPTH) && TH08_GPU_MASK_CPU_DEPTH
        std::vector<u32> gpuDepthBadPrefix;
        bool gpuDepthNearest=false;
#endif
#endif
        double minimumSum=0,maximumNegative=0,maximumAbsoluteSum=0;
        std::array<std::array<float,4>,3> lastPositions{};
        std::vector<std::array<float,4>> clippedPositions;
        u32 mathMode=0;bool positionCacheValid=false;
        std::vector<touhou::maskchunk::Bounds> chunks;
        std::vector<touhou::maskchunk::Bounds> fineChunks;
        std::vector<Bary> uniqueVertices;
        std::vector<u32> uniqueFirst;
        std::vector<u8> repeatedVertices;
#if defined(TH08_MASK_FINE_USAGE) && TH08_MASK_FINE_USAGE
        std::vector<touhou::fineusage::Usage> uniqueFineUsage;
#endif
    };
    void projectMaskRange(const Vertex* v,const MaskWeights& cached,size_t first,size_t end,
                          bool inside,u8 certifiedPlanes,float rejectMargin,bool chunks,
                          const touhou::maskchunk::Prepared* classified=nullptr);
#if defined(TH08_MASK_POSITION_CACHE) && TH08_MASK_POSITION_CACHE
    using MaskWorkWeights=MaskWeights;
#else
    using MaskWorkWeights=const MaskWeights;
#endif
    void appendMaskTriangle(const Vertex* v,MaskWorkWeights& cached,size_t rangeFirst=0,size_t rangeEnd=std::numeric_limits<size_t>::max());
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
    touhou::vitacore::FrameWorker* maskWorker=nullptr;
    std::uint64_t (*maskWorkClock)()=nullptr;
    MaskWorkBalance maskBalance;
    std::unique_ptr<Planner> maskPeer;
    struct MaskJob {const Vertex* v;MaskWorkWeights* cached;size_t first=0,end=std::numeric_limits<size_t>::max();};
    std::vector<MaskJob> maskJobs;
    void mergeMaskPeer();
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    struct GpuCpuJob {const Vertex* v;MaskWorkWeights* cached;size_t first,end,command,proof;u8 planes;};
    std::vector<GpuCpuJob> gpuCpuJobs;
    std::vector<touhou::maskchunk::Prepared> gpuCpuProofs;
    void finishGpuMaskCommands();
#endif
#if defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH
    struct MaskRequest {size_t firstJob,endJob,pass;};
    std::vector<MaskRequest> maskRequests;
    std::vector<u32> maskRequestCounts,maskPeerRequestCounts;
    bool collectMaskJobs=false;
    void finishMaskRequests();
#endif
#endif
    std::map<MaskKey, MaskWeights> maskCache;
    size_t maskPositionCacheBytes=0;
    std::vector<std::array<float,4>> depthClipPositions;
#if defined(TH08_OUTSIDE_BATCH) && TH08_OUTSIDE_BATCH
    std::vector<u32> depthOutsideFlags;
    bool depthOutsideFlagsValid=false;
#endif
    struct DepthClipSpan { size_t end; bool inside; u8 planes=0; float rejectMargin=std::numeric_limits<float>::infinity(); bool outside=false; };
    std::vector<DepthClipSpan> depthClipSpans;
    std::vector<std::array<float,4>> maskOutputPositions;
    static std::vector<Bary> maskBarycentrics(const AlphaMask &mask, const Vertex *v);
    template<class Emit> void groups(Grouping &g, const Vertex *triangles, u32 start, u32 end, Emit &&emit);
    const Vertex *input = nullptr;
    u32 vertexCount = 0;
    u32 maskVertexCount = 0; // active prefix of the zero-initialized high-water pool
    u32 used = 0;
    bool geometryIsInput = false;
    u32 drawFlags = 0;
};
bool maskAlphaSelftest();
}
