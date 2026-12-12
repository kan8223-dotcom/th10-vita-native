// See VitaDrawPlan.hpp. Plain C++ (Vita and PC check).
#include "VitaDrawPlan.hpp"
#include "StrictVecMath.hpp"
#include "ExactDirection.hpp"
#include "CertifiedDepthPlanes.hpp"
#include "MaskAlphaWeight.hpp"
#if defined(TH08_OUTSIDE_BATCH) && TH08_OUTSIDE_BATCH
#include "DepthOutsideBatch.hpp"
#endif
#if defined(TH08_INTEGER_INSIDE_TEST) && TH08_INTEGER_INSIDE_TEST
#include "DepthOutside.hpp"
#endif
#if defined(TH08_MASK_EARLY_REJECT) && TH08_MASK_EARLY_REJECT
#include "DepthRejectCertificate.hpp"
#endif
#include <algorithm>
#include <cmath>
#include <cstring>
#include <chrono>
#include <limits>
#if defined(TH08_MASK_GLOBAL_REUSE_DIAG) && TH08_MASK_GLOBAL_REUSE_DIAG
#include <set>
#endif
#if defined(TH08_MASK_POSITION_CACHE) && TH08_MASK_POSITION_CACHE && defined(__SSE__)
#include <xmmintrin.h>
#endif
#ifndef TOUHOU_PLAN_TIMING
#define TOUHOU_PLAN_TIMING 0
#endif
#if TOUHOU_PLAN_TIMING && defined(__arm__) && (defined(TH08_VITA) || defined(TH10_VITA) || defined(TH11_VITA))
#include <psp2/kernel/processmgr.h>
#define TOUHOU_PLAN_KERNEL_CLOCK 1
#endif

namespace touhou::vitaplan {
namespace {
struct PlanTimer {
#if TOUHOU_PLAN_TIMING
#if defined(TOUHOU_PLAN_KERNEL_CLOCK)
    std::uint64_t& total;std::uint64_t start;
    explicit PlanTimer(std::uint64_t& n):total(n),start(sceKernelGetProcessTimeWide()){}
    ~PlanTimer(){total+=sceKernelGetProcessTimeWide()-start;}
#else
    std::uint64_t& total;std::chrono::steady_clock::time_point start;
    explicit PlanTimer(std::uint64_t& n):total(n),start(std::chrono::steady_clock::now()){}
    ~PlanTimer(){total+=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();}
#endif
#else
    explicit PlanTimer(std::uint64_t&) {}
#endif
};
enum Flag : u32 { FlagUnsupported = 1, FlagClamp = 2, FlagGouraud = 4 };
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
struct MaskPhaseTimer {
    std::uint64_t& time;std::uint64_t (*clock)();std::uint64_t started;
    const std::uint64_t* source;std::uint64_t* volume;std::uint64_t before;
    MaskPhaseTimer(std::uint64_t& t,std::uint64_t (*c)(),const std::uint64_t* s=nullptr,std::uint64_t* v=nullptr)
        :time(t),clock(c),started(c?c():0),source(s),volume(v),before(s?*s:0){}
    ~MaskPhaseTimer(){if(clock)time+=clock()-started;if(source&&volume)*volume+=*source-before;}
};
// Five clocks per whole build, never per vertex or emitted pass. The emission
// phase includes masks; the more detailed mask times above are nested in it.
struct BuildPhaseTimer {
    std::uint64_t* total;std::uint64_t (*clock)();std::uint64_t last;
    BuildPhaseTimer(std::uint64_t& t,std::uint64_t (*c)()):total(&t),clock(c),last(c?c():0){}
    void next(std::uint64_t& t){if(clock){const auto now=clock();*total+=now-last;last=now;}total=&t;}
    ~BuildPhaseTimer(){if(clock)*total+=clock()-last;}
};
#endif
#if defined(TH08_MASK_POSITION_CACHE) && TH08_MASK_POSITION_CACHE
u32 positionMathMode(){
#if defined(__arm__)
    u32 flags;asm volatile("vmrs %0, fpscr":"=r"(flags));return flags&((3u<<22)|(1u<<24)|(1u<<25));
#elif defined(__SSE__)
    return u32(std::fegetround())<<16|(_mm_getcsr()&((3u<<13)|(1u<<15)|(1u<<6)));
#else
    return u32(std::fegetround());
#endif
}
#endif
constexpr float kZero = 1e-6f;
constexpr size_t kMaskChunkVertices=96; // divisible by three: never cut a triangle
constexpr size_t kMaskFineVertices=24;
static_assert(kMaskChunkVertices%kMaskFineVertices==0&&kMaskFineVertices%3==0);
template<class Weight> touhou::maskchunk::Bounds chunkBounds(const Weight* weights,size_t count){
    touhou::maskchunk::Bounds bounds;
    bounds.minimumSum=std::numeric_limits<double>::infinity();bounds.maximumSum=-bounds.minimumSum;
    for(unsigned c=0;c<3;++c){bounds.minimum[c]=std::numeric_limits<float>::infinity();bounds.maximum[c]=-bounds.minimum[c];}
    for(size_t k=0;k<count;++k){double absolute=0,sum=0;
        for(unsigned c=0;c<3;++c){const float l=weights[k].l[c];bounds.minimum[c]=std::min(bounds.minimum[c],l);bounds.maximum[c]=std::max(bounds.maximum[c],l);absolute+=std::fabs(double(l));sum+=l;}
        bounds.absoluteSum=std::max(bounds.absoluteSum,absolute*(1+1e-12));
        bounds.minimumSum=std::min(bounds.minimumSum,sum-1e-12*absolute);bounds.maximumSum=std::max(bounds.maximumSum,sum+1e-12*absolute);
    }
    return bounds;
}
inline float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
inline bool isZero(float v) { return v > -kZero && v < kZero; }
// Bound the actual three-multiply/two-add barycentric results, not just the
// mathematical triangle. Negative UV-edge weights and float rounding are
// included. A failed proof keeps the original per-vertex clipping walk.
bool certifyMaskInside(const Vertex* v,double minimumSum,double maximumNegative,double maximumAbsoluteSum){
    if(!(minimumSum>0)||!(maximumAbsoluteSum>0))return false;
    double magnitude=0;
    for(int k=0;k<3;++k){
        if(!touhou::strictvec::bounded4(v[k].position))return false;
        for(float p:v[k].position)magnitude=std::max(magnitude,std::fabs(double(p)));
    }
    // 32 float epsilons conservatively cover both coordinate results (three
    // products and two sums each), plus the double bound's rounding. Bounded
    // inputs/weights also make this valid for the native NEON FZ path.
    const double error=32*double(std::numeric_limits<float>::epsilon())*magnitude*maximumAbsoluteSum+
                       32*double(std::numeric_limits<float>::min());
    for(int plane=0;plane<5;++plane){
        double lo=std::numeric_limits<double>::infinity(),hi=-lo;
        for(int k=0;k<3;++k){
            const float* p=v[k].position;
            const double d=plane==0?double(p[3]):plane==1?double(p[3])+p[0]:plane==2?double(p[3])-p[0]:plane==3?double(p[3])+p[1]:double(p[3])-p[1];
            lo=std::min(lo,d);hi=std::max(hi,d);
        }
        if(!(lo>0)||!(lo*minimumSum-(hi-lo)*maximumNegative>error))return false;
    }
    return true;
}
// Compile the five plane expressions separately; preserve their original
// order and all intermediate rounding. Four-component scalar interpolation
// avoids repeated FPSCR/range guards for every newly clipped mask edge.
template<unsigned Plane>
void clipDepthPlane(std::array<float,4>*& poly,std::array<float,4>*& next,int& n,Stats& stats,unsigned certified=0){
    if(n<3)return;
#if defined(TOUHOU_PLAN_CERTIFIED_PLANES) && TOUHOU_PLAN_CERTIFIED_PLANES
    if(certified&(1u<<Plane)){++stats.maskSkippedPlanes;return;}
#endif
    float distances[12];bool allInside=true,allOutside=true;
    for(int k=0;k<n;++k){
        const auto& p=poly[k];
        const float d=distances[k]=Plane==0?p[3]-1e-6f:Plane==1?p[3]+p[0]:Plane==2?p[3]-p[0]:Plane==3?p[3]+p[1]:p[3]-p[1];
        allInside&=d>=0;allOutside&=d<0;
    }
    if(allOutside){n=0;return;}if(allInside)return;
    int m=0;
    for(int k=0;k<n&&m<11;++k){
        const int j=k+1==n?0:k+1;
        const auto& p=poly[k];const auto& q=poly[j];const float dp=distances[k],dq=distances[j];
        if(dp>=0)next[m++]=p;
        if((dp>=0)!=(dq>=0)){
            ++stats.maskClipIntersections;
            const float t=dp/(dp-dq);
            touhou::strictvec::scalarLerp(next[m].data(),p.data(),q.data(),t);++m;
        }
    }
    n=m;
#if defined(TOUHOU_PLAN_DOUBLE_BUFFER_CLIP) && TOUHOU_PLAN_DOUBLE_BUFFER_CLIP
    std::swap(poly,next);
#else
    std::memcpy(poly,next,size_t(n)*sizeof(poly[0]));
#endif
}
struct Aff { float m[4], b[4]; };
inline void lerpVertex(const Vertex &a, const Vertex &b, float t, Vertex &out,unsigned invariant=0) {
    const float *pa = reinterpret_cast<const float *>(&a), *pb = reinterpret_cast<const float *>(&b);
    float *po = reinterpret_cast<float *>(&out);
    if(invariant){
        touhou::strictvec::lerp4(po,pa,pb,t);
        for(unsigned i=4;i<sizeof(Vertex)/sizeof(float);++i)
            po[i]=(invariant&(1u<<i))?pa[i]:pa[i]+(pb[i]-pa[i])*t;
        return;
    }
    unsigned i=0;
    for(;i+3<sizeof(Vertex)/sizeof(float);i+=4)touhou::strictvec::lerp4(po+i,pa+i,pb+i,t);
    for(;i<sizeof(Vertex)/sizeof(float);++i)po[i]=pa[i]+(pb[i]-pa[i])*t;
}
// graphics::Compare: Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always.
inline bool comparePass(u8 compare, float a255, float ref) {
    switch (compare) {
    case 0: return false;
    case 1: return a255 < ref;
    case 2: return a255 == ref;
    case 3: return a255 <= ref;
    case 4: return a255 > ref;
    case 5: return a255 != ref;
    case 6: return a255 >= ref;
    default: return true;
    }
}
struct ScreenBox { float x[3], y[3], minX, maxX, minY, maxY; bool unbounded; };
// A triangle wholly beyond any clipping plane contributes no viewport depth.
// Reject it before expanding thousands of alpha-mask texel triangles, not after.
bool outsideTriangle(const Vertex *v) {
    for(int k=0;k<3;++k){
        const float* p=v[k].position;
        if(p[3]>=1e-6f&&std::fabs(p[0])<=p[3]&&std::fabs(p[1])<=p[3])return false;
    }
    for (int plane = 0; plane < 5; ++plane) {
        bool all = true;
        for (int k = 0; k < 3; ++k) {
            const auto *p = v[k].position;
            const float d = plane == 0 ? p[3] - 1e-6f : plane == 1 ? p[3] + p[0] :
                            plane == 2 ? p[3] - p[0] : plane == 3 ? p[3] + p[1] : p[3] - p[1];
            if (!(d < 0)) { all = false; break; }
        }
        if (all) return true;
    }
    return false;
}
// Screen bounds of a triangle in normalised device units (TH06 GxmGfx ScreenTriangle).
ScreenBox screenBox(const Vertex *v) {
    ScreenBox t{};
    t.minX = t.minY = 1e30f; t.maxX = t.maxY = -1e30f;
    for (int i = 0; i < 3; ++i) {
        const float w = v[i].position[3];
        if (!(w > 1e-6f)) { t.unbounded = true; return t; }
        t.x[i] = v[i].position[0] / w; t.y[i] = v[i].position[1] / w;
        t.minX = std::min(t.minX, t.x[i]); t.maxX = std::max(t.maxX, t.x[i]);
        t.minY = std::min(t.minY, t.y[i]); t.maxY = std::max(t.maxY, t.y[i]);
    }
    return t;
}
// Separating axis test on the six edge normals; touching (a shared edge) is not an overlap.
bool overlaps(const ScreenBox &a, const ScreenBox &b) {
    if (a.unbounded || b.unbounded) return true;
    constexpr float slack = 1e-4f;
    if (a.maxX <= b.minX + slack || b.maxX <= a.minX + slack || a.maxY <= b.minY + slack || b.maxY <= a.minY + slack) return false;
    const ScreenBox *both[2] = {&a, &b};
    for (const ScreenBox *t : both) for (int e = 0; e < 3; ++e) {
        const float nx = -(t->y[(e + 1) % 3] - t->y[e]), ny = t->x[(e + 1) % 3] - t->x[e];
        const float length2 = nx * nx + ny * ny;
        if (length2 < 1e-18f) continue;
        float minA = 1e30f, maxA = -1e30f, minB = 1e30f, maxB = -1e30f;
        for (int i = 0; i < 3; ++i) {
            const float pa = a.x[i] * nx + a.y[i] * ny, pb = b.x[i] * nx + b.y[i] * ny;
            minA = std::min(minA, pa); maxA = std::max(maxA, pa); minB = std::min(minB, pb); maxB = std::max(maxB, pb);
        }
        const float limit2 = slack * slack * length2, ab = maxA - minB, ba = maxB - minA;
        if (ab <= 0 || ab * ab <= limit2 || ba <= 0 || ba * ba <= limit2) return false;
    }
    return true;
}
}

const Vertex *Planner::array(u8 which) const {
    if (which == ArrayGeometry && geometryIsInput) return input;
    if(colourUsed&(1u<<which))return nullptr; // the compact consumer must use colourArray()
    return arrays[which].data();
}

// value per channel = texel * m + b (the alpha channel uses texel alpha). Mirrors
// arg()/op() of portable/sdl/Shaders.hpp; whatever leaves this affine form
// (texel squared, texel alpha in RGB, negative texel weight) sets FlagUnsupported.
bool Planner::evaluate(const Input &in, const Vertex &v, Term &out, u32 &flags) const {
    const float *D = v.diffuse, *S = v.specular, *K = in.factor;
    if (!in.texture) {
        for (int c = 0; c < 4; ++c) { out.m[c] = 0; out.b[c] = D[c]; }
    } else {
        auto arg = [&](const Arg &a, Aff &r, bool colorChannels) {
            const bool texel = a.source == 1;
            const float *src = a.source == 2 ? K : a.source == 3 ? S : D;
            for (int c = 0; c < 4; ++c) { r.m[c] = texel ? 1.f : 0.f; r.b[c] = texel ? 0.f : src[c]; }
            if (a.complement) for (int c = 0; c < 4; ++c) { r.m[c] = -r.m[c]; r.b[c] = 1 - r.b[c]; }
            if (a.alphaOnly) {
                if (texel && colorChannels) flags |= FlagUnsupported;   // texel alpha in RGB: no program has it
                for (int c = 0; c < 3; ++c) { r.m[c] = r.m[3]; r.b[c] = r.b[3]; }
            }
        };
        auto op = [&](const Combiner &cb, Aff &r, bool colorChannels) {
            Aff a, b;
            arg(cb.first, a, colorChannels); arg(cb.second, b, colorChannels);
            const int lo = colorChannels ? 0 : 3, hi = colorChannels ? 3 : 4;
            auto bothTexel = [&](int c) { return !isZero(a.m[c]) && !isZero(b.m[c]); };
            for (int c = 0; c < 4; ++c) { r.m[c] = 0; r.b[c] = D[c]; }
            switch (cb.op) {
            case 1: r = a; break;
            case 2: r = b; break;
            case 3: case 4: case 5: {
                const float scale = cb.op == 3 ? 1.f : cb.op == 4 ? 2.f : 4.f;
                for (int c = lo; c < hi; ++c) {
                    if (bothTexel(c)) flags |= FlagUnsupported;
                    r.m[c] = (a.m[c] * b.b[c] + b.m[c] * a.b[c]) * scale; r.b[c] = a.b[c] * b.b[c] * scale;
                }
                break;
            }
            case 6: case 7: case 8: case 9: {
                const float sign = cb.op == 9 ? -1.f : 1.f, scale = cb.op == 8 ? 2.f : 1.f, bias = cb.op == 7 || cb.op == 8 ? -.5f : 0.f;
                for (int c = 0; c < 4; ++c) { r.m[c] = (a.m[c] + sign * b.m[c]) * scale; r.b[c] = (a.b[c] + sign * b.b[c] + bias) * scale; }
                break;
            }
            case 10:   // a + b * (1 - a)
                for (int c = lo; c < hi; ++c) {
                    if (bothTexel(c)) flags |= FlagUnsupported;
                    r.m[c] = a.m[c] * (1 - b.b[c]) + b.m[c] * (1 - a.b[c]); r.b[c] = a.b[c] + b.b[c] - a.b[c] * b.b[c];
                }
                break;
            case 11: case 13: case 15: {   // lerp(b, a, diffuse.a or factor.a)
                const float t = cb.op == 13 ? K[3] : D[3];
                for (int c = 0; c < 4; ++c) { r.m[c] = a.m[c] * t + b.m[c] * (1 - t); r.b[c] = a.b[c] * t + b.b[c] * (1 - t); }
                break;
            }
            case 12:   // lerp(b, a, texel.a)
                for (int c = lo; c < hi; ++c) {
                    if (!isZero(a.m[c]) || !isZero(b.m[c])) flags |= FlagUnsupported;
                    if (c == 3) { r.m[c] = a.b[c] - b.b[c]; r.b[c] = b.b[c]; }
                    else { if (!isZero(a.b[c] - b.b[c])) flags |= FlagUnsupported; r.m[c] = 0; r.b[c] = b.b[c]; }
                }
                break;
            case 14:   // a + b * (1 - texel.a)
                for (int c = lo; c < hi; ++c) {
                    if (!isZero(b.m[c])) flags |= FlagUnsupported;
                    if (c == 3) { r.m[c] = a.m[c] - b.b[c]; r.b[c] = a.b[c] + b.b[c]; }
                    else { if (!isZero(b.b[c])) flags |= FlagUnsupported; r.m[c] = a.m[c]; r.b[c] = a.b[c] + b.b[c]; }
                }
                break;
            default: break;   // the shader returns vColor
            }
        };
        Aff color, alpha;
        if (in.color.op) op(in.color, color, true); else for (int c = 0; c < 4; ++c) { color.m[c] = 0; color.b[c] = D[c]; }
        if (in.alpha.op) op(in.alpha, alpha, false); else for (int c = 0; c < 4; ++c) { alpha.m[c] = 0; alpha.b[c] = D[c]; }
        for (int c = 0; c < 3; ++c) { out.m[c] = color.m[c]; out.b[c] = color.b[c]; }
        out.m[3] = alpha.m[3]; out.b[3] = alpha.b[3];
        if (in.textureOpaque) { out.b[3] += out.m[3]; out.m[3] = 0; }   // texel alpha is 1
        for (int c = 0; c < 4; ++c) {
            if (out.m[c] < -kZero) { flags |= FlagUnsupported; out.m[c] = 0; }
            const float lo = std::min(out.b[c], out.b[c] + out.m[c]), hi = std::max(out.b[c], out.b[c] + out.m[c]);
            if (lo < -kZero || hi > 1 + kZero) flags |= FlagClamp;   // the shader clamps before fog and blending
        }
    }
    if (in.fog) {
        const float f = clamp01(v.fog[3]);
        for (int c = 0; c < 3; ++c) { out.m[c] *= f; out.b[c] = out.b[c] * f + in.fogColor[c] * (1 - f); }
    }
    return true;
}

bool maskAlphaSelftest(){
    Planner reference;unsigned rng=0x92517u,fast=0;
    const auto random=[&](){rng=rng*1664525u+1013904223u;return rng;};
    for(unsigned test=0;test<100000;++test){Input in;Vertex v{};
        for(unsigned c=0;c<4;++c){v.diffuse[c]=float(random()%256)/255;v.specular[c]=float(random()%256)/255;in.factor[c]=float(random()%256)/255;}
        if(test%13==0)v.diffuse[3]=-0.f;if(test%17==0)v.specular[3]=0x1p-140f;
        if(test%19==0){const u32 bits=random();std::memcpy(&in.factor[3],&bits,4);}
        in.texture=test%7;in.textureOpaque=test%11==0;in.fog=test%3;v.fog[3]=float(int(random()%17)-4)/8;
        for(float& f:in.fogColor)f=float(random()%256)/255;
        for(Combiner* cb:{&in.color,&in.alpha}){
            cb->op=random()%20;cb->first={u8(random()%5),bool(random()%2),bool(random()%2)};
            cb->second={u8(random()%5),bool(random()%2),bool(random()%2)};
        }
        Planner::Term expected;u32 flags=0;reference.evaluate(in,v,expected,flags);
        float got;if(maskAlphaWeight(in,v,got)){++fast;if(std::memcmp(&got,expected.m+3,4))return false;}
    }
    return fast>80000;
}

Pass Planner::base(const Input &in) const {
    Pass p;
    p.blend = in.blend;
    p.mask = in.targetOpaque ? u8(in.mask & MaskRGB) : in.mask;
    p.depthWrite = in.depthWrite;
    p.topology = Topology::Triangles;
    return p;
}

void Planner::emitSingle(const Input &in, u32 first, u32 count, Topology topology, const Term &term, bool untextured) {
    PlanTimer timer(stats.emitUs);
    Pass p = base(in);
    p.topology = topology; p.first = first; p.count = count;
    if (untextured) { p.program = Program::Diffuse; p.texture = false; }
    else {
        p.program = Program::TextureTint; p.texture = true;
        for (int c = 0; c < 4; ++c) p.tint[c] = term.m[c];
        if (in.textureOpaque) p.tint[3] = term.b[3];   // the texel alpha is 1: alpha = the vertex value
    }
    passes.push_back(p);
    ++stats.singlePasses;
}

// Triangle list in ArrayGeometry (strips keep their culling winding).
void Planner::expand(const Input &in) {
    auto &out = arrays[ArrayGeometry];
    const Vertex *v = in.vertices;
    out.clear();
    if (in.topology == Topology::Triangles) out.assign(v, v + (in.count / 3) * 3);
    else if (in.topology == Topology::Strip) {
        out.reserve(in.count > 2 ? (in.count - 2) * 3 : 0);
        for (u32 i = 0; i + 2 < in.count; ++i) {
            if (i & 1) { out.push_back(v[i + 1]); out.push_back(v[i]); out.push_back(v[i + 2]); }
            else { out.push_back(v[i]); out.push_back(v[i + 1]); out.push_back(v[i + 2]); }
        }
    } else if (in.topology == Topology::Fan) {
        for (u32 i = 1; i + 1 < in.count; ++i) { out.push_back(v[0]); out.push_back(v[i]); out.push_back(v[i + 1]); }
    }
    geometryIsInput = false;
    source.resize(out.size() / 3);
    for (u32 t = 0; t < source.size(); ++t) source[t] = t;
}

// The shader clamps the interpolated fog factor per pixel; a per-vertex clamp is
// the same only where the factor stays on one side of 0 and of 1 in a triangle.
// Triangles crossing 0 or 1 are cut along f = 0 and f = 1 (every attribute
// interpolated linearly, as the GPU does), giving pieces with f in [0, 1] or
// entirely outside.
void Planner::splitFog(const Input &) {
    PlanTimer timer(stats.fogUs);
    auto &tri = arrays[ArrayGeometry];
    auto crosses = [](float a, float b, float c) {
        const float lo = std::min(a, std::min(b, c)), hi = std::max(a, std::max(b, c));
        return (lo < 0 && hi > 0) || (lo < 1 && hi > 1);
    };
    bool needed = false;
    for (u32 i = 0; i + 2 < tri.size() && !needed; i += 3) needed = crosses(tri[i].fog[3], tri[i + 1].fog[3], tri[i + 2].fog[3]);
    if (!needed) return;
    scratch.clear(); sourceScratch.clear();
    Vertex poly[8], next[8];
    for (u32 i = 0; i + 2 < tri.size(); i += 3) {
        if (!crosses(tri[i].fog[3], tri[i + 1].fog[3], tri[i + 2].fog[3])) { scratch.push_back(tri[i]); scratch.push_back(tri[i + 1]); scratch.push_back(tri[i + 2]); sourceScratch.push_back(source[i / 3]); continue; }
        ++stats.splitTriangles;
        // Bands f <= 0, 0 <= f <= 1, f >= 1: the triangle clipped by up to two half planes.
        const float lows[3] = {-1e30f, 0.f, 1.f}, highs[3] = {0.f, 1.f, 1e30f};
        for (int band = 0; band < 3; ++band) {
            int n = 3;
            poly[0] = tri[i]; poly[1] = tri[i + 1]; poly[2] = tri[i + 2];
            for (int side = 0; side < 2 && n >= 3; ++side) {
                const float limit = side == 0 ? lows[band] : highs[band];
                if (limit < -1e29f || limit > 1e29f) continue;
                int m = 0;
                for (int k = 0; k < n; ++k) {
                    const Vertex &p = poly[k], &q = poly[(k + 1) % n];
                    const float dp = side == 0 ? p.fog[3] - limit : limit - p.fog[3];
                    const float dq = side == 0 ? q.fog[3] - limit : limit - q.fog[3];
                    if (dp >= 0) next[m++] = p;
                    if ((dp >= 0) != (dq >= 0)) {
                        // From the lower fog value, so an edge shared by two triangles is cut at the same point.
                        const bool forward = p.fog[3] <= q.fog[3];
                        const Vertex &from = forward ? p : q, &to = forward ? q : p;
                        const float t = (limit - from.fog[3]) / (to.fog[3] - from.fog[3]);
                        lerpVertex(from, to, t, next[m]); next[m].fog[3] = limit; ++m;
                    }
                }
                n = m; for (int k = 0; k < n; ++k) poly[k] = next[k];
            }
            for (int k = 1; k + 1 < n; ++k) { scratch.push_back(poly[0]); scratch.push_back(poly[k]); scratch.push_back(poly[k + 1]); sourceScratch.push_back(source[i / 3]); }
        }
    }
    tri.swap(scratch); source.swap(sourceScratch);
}

// GL and D3D9 keep every primitive inside the viewport; GXM only has the
// viewport transform here (the region clip is the whole target), so geometry
// reaching outside |x| <= w, |y| <= w is clipped on the CPU, all attributes
// interpolated as the GPU would.
void Planner::clipTriangle(const Vertex *v, std::vector<Vertex> &out) {
    Vertex poly[12], next[12];
    int n = 3;
    poly[0] = v[0]; poly[1] = v[1]; poly[2] = v[2];
    unsigned invariant=0;
    const float* attributes[3]={reinterpret_cast<const float*>(v),reinterpret_cast<const float*>(v+1),reinterpret_cast<const float*>(v+2)};
    for(unsigned i=4;i<sizeof(Vertex)/sizeof(float);++i){
        std::uint32_t bits[3];for(int k=0;k<3;++k)std::memcpy(bits+k,attributes[k]+i,sizeof(float));
        // Exclude infinities/NaNs and -0: old a+(b-a)*t may quiet a NaN
        // or turn -0 into +0. Other identical finite attributes are invariant
        // under every finite [0,1] clipping interpolation.
        if(bits[0]==bits[1]&&bits[0]==bits[2]&&(bits[0]&0x7fffffff)<0x7f800000&&bits[0]!=0x80000000)
            invariant|=1u<<i;
    }
    for (int plane = 0; plane < 5 && n >= 3; ++plane) {
        auto dist = [plane](const Vertex &q) {
            const float w = q.position[3];
            switch (plane) { case 0: return w - 1e-6f; case 1: return w + q.position[0]; case 2: return w - q.position[0]; case 3: return w + q.position[1]; default: return w - q.position[1]; }
        };
        // A plane that keeps the entire polygon cannot change any attribute.
        // Avoid copying 72-byte vertices through four other planes when, for
        // example, a screen-space sprite only intersects the right boundary.
        // NaNs keep the old walk (neither allInside nor allOutside is true).
        float distances[12]; bool allInside = true, allOutside = true;
        for (int k = 0; k < n; ++k) {
            distances[k] = dist(poly[k]);
            allInside &= distances[k] >= 0; allOutside &= distances[k] < 0;
        }
        if (allOutside) return;
        if (allInside) continue;
        int m = 0;
        for (int k = 0; k < n && m < 11; ++k) {
            const int j = k + 1 == n ? 0 : k + 1;
            const Vertex &p = poly[k], &q = poly[j];
            const float dp = distances[k], dq = distances[j];
            if (dp >= 0) next[m++] = p;
            if ((dp >= 0) != (dq >= 0)) {
                const float t=dp/(dp-dq);
                lerpVertex(p,q,t,next[m++],std::isfinite(t)&&t>=0&&t<=1?invariant:0);
            }
        }
        n = m;std::memcpy(poly,next,size_t(n)*sizeof(Vertex));
    }
    for (int k = 1; k + 1 < n; ++k) { out.push_back(poly[0]); out.push_back(poly[k]); out.push_back(poly[k + 1]); }
}
void Planner::clipViewport() {
    PlanTimer timer(stats.viewportUs);
    auto &tri = arrays[ArrayGeometry];
    auto outside = [](const Vertex &v) { const float w = v.position[3]; return !(w > 0) || std::fabs(v.position[0]) > w || std::fabs(v.position[1]) > w; };
    scratch.clear(); sourceScratch.clear();
    for (u32 i = 0; i + 2 < tri.size(); i += 3) {
        const size_t before = scratch.size();
        if (outside(tri[i]) || outside(tri[i + 1]) || outside(tri[i + 2])) {
            ++stats.viewportClipped;
            if(!outsideTriangle(&tri[i]))clipTriangle(&tri[i], scratch);
        }
        else { scratch.push_back(tri[i]); scratch.push_back(tri[i + 1]); scratch.push_back(tri[i + 2]); }
        for (size_t k = before; k + 2 < scratch.size(); k += 3) sourceScratch.push_back(source[i / 3]);
    }
    tri.swap(scratch); source.swap(sourceScratch);
}
void Planner::cullViewportOnly(){
    auto& tri=arrays[ArrayGeometry];scratch.clear();sourceScratch.clear();
    for(u32 i=0;i+2<tri.size();i+=3)if(!outsideTriangle(&tri[i])){
        scratch.insert(scratch.end(),tri.begin()+i,tri.begin()+i+3);sourceScratch.push_back(source[i/3]);
    }
    tri.swap(scratch);source.swap(sourceScratch);
}
// Clips the triangles of tris[from..] to |x| <= w, |y| <= w, w > 0 (in place, fan-triangulated).
void Planner::clipTrianglesToViewport(std::vector<Vertex> &tris, size_t from) {
    clipScratch.assign(tris.begin() + std::ptrdiff_t(from), tris.end());
    tris.resize(from);
    auto outside = [](const Vertex &v) { const float w = v.position[3]; return !(w > 0) || std::fabs(v.position[0]) > w || std::fabs(v.position[1]) > w; };
    for (size_t i = 0; i + 2 < clipScratch.size(); i += 3) {
        if (outside(clipScratch[i]) || outside(clipScratch[i + 1]) || outside(clipScratch[i + 2])) clipTriangle(&clipScratch[i], tris);
        else { tris.push_back(clipScratch[i]); tris.push_back(clipScratch[i + 1]); tris.push_back(clipScratch[i + 2]); }
    }
}

// The mask pass uses Uniform, colourMask=0, no blend/discard/depth output.
// Only positions affect its depth. Preserve clipTriangle's exact plane/walk
// order and scalar arithmetic, without copying/interpolating 14 unused floats.
void Planner::appendDepthToViewport(std::vector<Vertex>& tris,size_t count){
    PlanTimer timer(stats.maskClipUs);
    auto outside=[this](size_t index){
#if defined(TH08_OUTSIDE_BATCH) && TH08_OUTSIDE_BATCH
        if(depthOutsideFlagsValid)return depthOutsideFlags[index]!=0;
#endif
        const auto& p=depthClipPositions[index];
#if defined(TH08_INTEGER_INSIDE_TEST) && TH08_INTEGER_INSIDE_TEST
        return touhou::depthoutside::outside(p.data());
#else
        return !(p[3]>0)||std::fabs(p[0])>p[3]||std::fabs(p[1])>p[3];
#endif
    };
    size_t span=0;
    for(size_t i=0;i+2<count;i+=3){
        while(span<depthClipSpans.size()&&i>=depthClipSpans[span].end)++span;
        const size_t spanEnd=span<depthClipSpans.size()?depthClipSpans[span].end:count;
        const bool certified=span<depthClipSpans.size()&&depthClipSpans[span].inside;
        const unsigned certifiedPlanes=span<depthClipSpans.size()?depthClipSpans[span].planes:0;
        if(span<depthClipSpans.size()&&depthClipSpans[span].outside){i=spanEnd-3;continue;}
        if(certified||(!outside(i)&&!outside(i+1)&&!outside(i+2))){
            // Preserve the exact bytes of an uninterrupted inside run. Most
            // alpha texel triangles need no polygon scratch/copy at all.
            size_t end=certified?spanEnd:i+3;
            if(certified)stats.maskCertifiedInsideVertices+=end-i;
            else while(end+2<spanEnd&&!outside(end)&&!outside(end+1)&&!outside(end+2))end+=3;
            const size_t first=maskVertexCount;maskVertexCount+=u32(end-i);
            if(maskOutputPositions.size()<maskVertexCount)maskOutputPositions.resize(maskVertexCount);
            std::memcpy(maskOutputPositions.data()+first,depthClipPositions.data()+i,(end-i)*sizeof(depthClipPositions[0]));
#ifndef TOUHOU_PLAN_COMPACT_MASK
            if(tris.size()<maskVertexCount)tris.resize(maskVertexCount);
            for(size_t k=i;k<end;++k){std::memcpy(tris[first+k-i].position,depthClipPositions[k].data(),16);tris[first+k-i].fog[3]=1;}
#endif
            i=end-3;continue;
        }
#if defined(TH08_MASK_EARLY_REJECT) && TH08_MASK_EARLY_REJECT
        const float rejectMargin=span<depthClipSpans.size()?depthClipSpans[span].rejectMargin:std::numeric_limits<float>::infinity();
        if(touhou::depthcertificate::rejectTriangle(depthClipPositions.data()+i,rejectMargin)){
            ++stats.maskEarlyRejectedTriangles;continue;
        }
#endif
        std::array<float,4> work[2][12];auto* poly=work[0];auto* next=work[1];int n=3;
        ++stats.maskWalkedTriangles;
        poly[0]=depthClipPositions[i];poly[1]=depthClipPositions[i+1];poly[2]=depthClipPositions[i+2];
        clipDepthPlane<0>(poly,next,n,stats,certifiedPlanes);
        clipDepthPlane<1>(poly,next,n,stats,certifiedPlanes);
        clipDepthPlane<2>(poly,next,n,stats,certifiedPlanes);
        clipDepthPlane<3>(poly,next,n,stats,certifiedPlanes);
        clipDepthPlane<4>(poly,next,n,stats,certifiedPlanes);
        if(n<3)continue;
        const size_t base=maskVertexCount;maskVertexCount+=u32(n-2)*3;
        if(maskOutputPositions.size()<maskVertexCount)maskOutputPositions.resize(maskVertexCount);
#ifndef TOUHOU_PLAN_COMPACT_MASK
        if(tris.size()<maskVertexCount)tris.resize(maskVertexCount);
#endif
        size_t at=base;
        for(int k=1;k+1<n;++k)for(int v:{0,k,k+1}){
            maskOutputPositions[at]=poly[v];
#ifndef TOUHOU_PLAN_COMPACT_MASK
            std::memcpy(tris[at].position,poly[v].data(),4*sizeof(float));tris[at].fog[3]=1;
#endif
            ++at;
        }
    }
}

// Alpha test where the tested alpha is a per-vertex value (no texel alpha in it):
// exact, by keeping the part of each triangle that passes (the alpha is linear
// across the triangle). Triangles whose alpha comes from the texel are kept.
void Planner::alphaClip(const Input &in) {
    auto &tri = arrays[ArrayGeometry];
    const float ref = float(in.alphaRef);
    const bool above = in.alphaCompare == 4 || in.alphaCompare == 6, below = in.alphaCompare == 1 || in.alphaCompare == 3;
    scratch.clear(); sourceScratch.clear();
    std::vector<Term> kept;
    kept.reserve(terms.size());
    Vertex poly[8];
    Term tpoly[8];
    for (u32 i = 0; i + 2 < tri.size(); i += 3) {
        const bool texelAlpha = !isZero(terms[i].m[3]) || !isZero(terms[i + 1].m[3]) || !isZero(terms[i + 2].m[3]);
        bool pass[3];
        for (int k = 0; k < 3; ++k) pass[k] = comparePass(in.alphaCompare, clamp01(terms[i + k].b[3]) * 255.f, ref);
        if (texelAlpha || (pass[0] && pass[1] && pass[2]) || (!above && !below && (pass[0] || pass[1] || pass[2]))) {
            for (int k = 0; k < 3; ++k) { scratch.push_back(tri[i + k]); kept.push_back(terms[i + k]); }
            sourceScratch.push_back(source[i / 3]);
            continue;
        }
        if (!pass[0] && !pass[1] && !pass[2]) { ++stats.culledAlphaTriangles; continue; }
        if (!above && !below) { ++stats.culledAlphaTriangles; continue; }
        int m = 0;
        for (int k = 0; k < 3; ++k) {
            const int j = (k + 1) % 3;
            const float ap = clamp01(terms[i + k].b[3]) * 255.f, aq = clamp01(terms[i + j].b[3]) * 255.f;
            const float dp = above ? ap - ref : ref - ap, dq = above ? aq - ref : ref - aq;
            if (dp >= 0) { poly[m] = tri[i + k]; tpoly[m] = terms[i + k]; ++m; }
            if ((dp >= 0) != (dq >= 0)) {
                const float t = dp / (dp - dq);
                lerpVertex(tri[i + k], tri[i + j], t, poly[m]);
                for (int c = 0; c < 4; ++c) { tpoly[m].m[c] = terms[i + k].m[c] + (terms[i + j].m[c] - terms[i + k].m[c]) * t; tpoly[m].b[c] = terms[i + k].b[c] + (terms[i + j].b[c] - terms[i + k].b[c]) * t; }
                ++m;
            }
        }
        for (int k = 1; k + 1 < m; ++k) {
            const int order[3] = {0, k, k + 1};
            for (int o : order) { scratch.push_back(poly[o]); kept.push_back(tpoly[o]); }
            sourceScratch.push_back(source[i / 3]);
        }
    }
    tri.swap(scratch);
    terms.swap(kept);
    source.swap(sourceScratch);
}

// Calls emit(first, count) for consecutive triangles of `kind` in [start, end),
// split into groups whose triangles do not overlap on screen (16 x 16 grid of
// the screen, separating-axis test within a cell).
template<class Emit> void Planner::groups(Grouping &g, const Vertex *triangles, u32 start, u32 end, Emit &&emit) {
    PlanTimer timer(stats.groupsUs); // includes callback emission/masks: do not add to maskUs
    auto &grid = g.grid; auto &touched = g.touched; auto &groupBoxes = g.boxes; auto &tested = g.tested; auto &stamp = g.stamp;
    constexpr int kGrid = 16;
    auto cellRange = [](float lo, float hi, int &a, int &b) {
        a = std::max(0, std::min(kGrid - 1, int((lo + 1.f) * .5f * kGrid)));
        b = std::max(0, std::min(kGrid - 1, int((hi + 1.f) * .5f * kGrid)));
    };
    auto reset = [&] { for (int cell : touched) grid[cell].clear(); touched.clear(); groupBoxes.clear(); ++stamp; };
    reset();
    u32 groupStart = start;
    for (u32 t = start; t < end; ++t) {
        const ScreenBox s = screenBox(&triangles[t * 3]);
        Box box;
        std::memcpy(box.x, s.x, sizeof box.x); std::memcpy(box.y, s.y, sizeof box.y);
        box.minX = s.minX; box.maxX = s.maxX; box.minY = s.minY; box.maxY = s.maxY; box.unbounded = s.unbounded;
        bool clash = (box.unbounded && !groupBoxes.empty()) || (!groupBoxes.empty() && groupBoxes.back().unbounded);
        int x0 = 0, x1 = kGrid - 1, y0 = 0, y1 = kGrid - 1;
        if (!box.unbounded && !clash) {
            cellRange(box.minX, box.maxX, x0, x1); cellRange(box.minY, box.maxY, y0, y1);
            for (int y = y0; y <= y1 && !clash; ++y) for (int x = x0; x <= x1 && !clash; ++x)
                for (int other : grid[y * kGrid + x]) {
                    if (tested[other] == stamp) continue;
                    tested[other] = stamp;
                    ScreenBox o;
                    const Box &g = groupBoxes[other];
                    std::memcpy(o.x, g.x, sizeof o.x); std::memcpy(o.y, g.y, sizeof o.y);
                    o.minX = g.minX; o.maxX = g.maxX; o.minY = g.minY; o.maxY = g.maxY; o.unbounded = g.unbounded;
                    if (overlaps(s, o)) { clash = true; break; }
                }
            ++stamp;
        } else if (!box.unbounded) { cellRange(box.minX, box.maxX, x0, x1); cellRange(box.minY, box.maxY, y0, y1); }
        if (clash) { emit(groupStart, t - groupStart); reset(); groupStart = t; }
        const int index = int(groupBoxes.size());
        groupBoxes.push_back(box);
        if (tested.size() < groupBoxes.size()) tested.resize(groupBoxes.size() * 2, 0);
        tested[index] = 0;
        if (!box.unbounded) for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
            auto &cell = grid[y * kGrid + x];
            if (cell.empty()) touched.push_back(y * kGrid + x);
            cell.push_back(index);
        }
    }
    if (end > groupStart) emit(groupStart, end - groupStart);
}

// One group of non-overlapping triangles whose colour needs a per-pixel product
// of the texel and a per-vertex value:
//   out.rgb = W * (T*m + b) + Dst * Fd(a),   W = a (SRC_ALPHA), 1 (ONE) or 0
// m, b per vertex; a = T.a * m.a (texel alpha) or the vertex alpha. The target
// alpha holds the per-pixel weights between passes; at the end it is set back
// (1 on targets without alpha).
void Planner::emitGroup(const Input &in, u32 firstTriangle, u32 triangleCount) {
    PlanTimer timer(stats.emitUs);
    ++stats.groups;
    const u32 first = firstTriangle * 3, count = triangleCount * 3, last = first + count;
    bool alphaTex = false, maUniform = true, baZero = true, rgbTex = false, bZero = true;
    const float ka = terms[first].m[3];
    for (u32 i = first; i < last; ++i) {
        const Term &t = terms[i];
        if (!isZero(t.m[3])) alphaTex = true;
        if (t.m[3] != ka) maUniform = false;
        if (!isZero(t.b[3])) baZero = false;
        for (int c = 0; c < 3; ++c) { if (!isZero(t.m[c])) rgbTex = true; if (!isZero(t.b[c])) bZero = false; }
    }
    // Texel multiplier m.rgb = u * s(x) with one direction u (scalar), or per channel.
    float u[3] = {1, 1, 1}, s0 = -1;
    bool scalar = true, haveU = false, sUniform = true;
#if defined(TOUHOU_PLAN_EXACT_DIRECTION) && TOUHOU_PLAN_EXACT_DIRECTION
    touhou::exactdirection::Cache directionCache;
#endif
    for (u32 i = first; i < last; ++i) {
        const Term &t = terms[i];
        const float mx = std::max(t.m[0], std::max(t.m[1], t.m[2]));
        if (s0 < 0) s0 = mx; else if (std::fabs(mx - s0) > 1e-6f) sUniform = false;
        if (mx <= kZero) continue;
        float d[3];
#if defined(TOUHOU_PLAN_EXACT_DIRECTION) && TOUHOU_PLAN_EXACT_DIRECTION
        if(directionCache.get(t.m,mx,d))++stats.directionHits;else ++stats.directionMisses;
#else
        d[0]=t.m[0]/mx;d[1]=t.m[1]/mx;d[2]=t.m[2]/mx;
#endif
        if (!haveU) { u[0] = d[0]; u[1] = d[1]; u[2] = d[2]; haveU = true; }
        else for (int c = 0; c < 3; ++c) if (std::fabs(d[c] - u[c]) > 1e-4f) scalar = false;
    }
    if (!scalar) sUniform = false;
    for (u32 i = first; i < last; ++i) for (int c = 0; c < 3; ++c) if (terms[i].m[c] > 1 + kZero) drawFlags |= FlagClamp;   // 8-bit alpha holds at most 1
    const Factor fs = in.blend.enable ? in.blend.src : Factor::One, fd = in.blend.enable ? in.blend.dst : Factor::Zero;
    const bool supported = (!in.blend.enable || (in.blend.eq == Equation::Add && in.blend.eqA == Equation::Add)) &&
        (fs == Factor::Zero || fs == Factor::One || fs == Factor::SrcAlpha) &&
        (fd == Factor::Zero || fd == Factor::One || fd == Factor::InvSrcAlpha || fd == Factor::SrcAlpha) &&
        !(alphaTex && !baZero);
    const size_t before = passes.size();
    const u8 rgbMask = u8(in.mask & MaskRGB);
    if (!supported) {
        // Not covered: each triangle drawn with its first vertex's multiplier, the game's blend.
        ++stats.blendUnsupported;
        for (u32 t = 0; t < triangleCount; ++t) {
            const Term &term = terms[first + t * 3];
            Pass p = base(in); p.first = first + t * 3; p.count = 3; p.program = Program::TextureTint; p.texture = true;
            for (int c = 0; c < 4; ++c) p.tint[c] = term.m[c];
            p.depthWrite = false;
            passes.push_back(p);
        }
        passes.back().depthWrite = in.depthWrite;
        stats.groupPasses += u32(passes.size() - before);
        return;
    }
    const int weight = fs == Factor::SrcAlpha ? 2 : fs == Factor::One ? 1 : 0;   // W: a, 1, 0
    auto fill = [&](u8 which, auto &&value) {
#if defined(TOUHOU_PLAN_COMPACT_COLOUR) && TOUHOU_PLAN_COMPACT_COLOUR
        auto& a=colourArrays[which];
        if(a.size()<vertexCount)a.resize(vertexCount);
        used|=1u<<which;colourUsed|=1u<<which;
        for(u32 i=first;i<last;++i){
            std::memcpy(a[i].data(),arrays[ArrayGeometry][i].position,16);
            value(terms[i],a[i].data()+4);
        }
#else
        auto &a = arrays[which];
        if (!arrayUsed(which)) { a = arrays[ArrayGeometry]; used |= 1u << which; }
        for (u32 i = first; i < last; ++i) value(terms[i], a[i].diffuse);
#endif
    };
    auto pass = [&](Program program, u8 array, u8 mask) -> Pass & {
        Pass p = base(in);
        p.program = program; p.array = array; p.mask = mask; p.first = first; p.count = count;
        p.texture = program == Program::TextureTint; p.depthWrite = false; p.blend = Blend{};
        p.tint[0] = p.tint[1] = p.tint[2] = p.tint[3] = 1;
        passes.push_back(p);
        return passes.back();
    };
    auto colorBlend = [](Pass &p, Factor s, Factor d) {
        p.blend.enable = true; p.blend.src = s; p.blend.dst = d; p.blend.eq = Equation::Add;
        p.blend.srcA = Factor::Zero; p.blend.dstA = Factor::One; p.blend.eqA = Equation::Add;
    };
    auto alphaBlend = [](Pass &p, Factor s, Factor d) {
        p.blend.enable = true; p.blend.srcA = s; p.blend.dstA = d; p.blend.eqA = Equation::Add;
        p.blend.src = Factor::Zero; p.blend.dst = Factor::One; p.blend.eq = Equation::Add;
    };
    // What the target alpha currently holds (scratch): 0 nothing known, 1 a, 2 something else.
    int held = 0;
    bool scratchUsed = false;
    auto alphaFill = [&](u8 which, int source) {   // source: 0 = m.a, 1 = vertex alpha b.a, 2+k = scale of channel k / scalar
        fill(which, [&](const Term &t, float *d) {
            float value;
            if (source == 0) value = t.m[3];
            else if (source == 1) value = t.b[3];
            else if (scalar) value = std::max(t.m[0], std::max(t.m[1], t.m[2]));
            else value = t.m[source - 2];
            d[0] = d[1] = d[2] = 0; d[3] = clamp01(value);
        });
    };
    // dst alpha := a
    auto setA = [&] {
        if (held == 1) return;
        scratchUsed = true; held = 1;
        if (alphaTex) {
            if (maUniform) { Pass &p = pass(Program::TextureTint, ArrayGeometry, MaskA); p.tint[3] = ka; }
            else {
                alphaFill(ArrayAlpha, 0);
                pass(Program::Diffuse, ArrayAlpha, MaskA);
                Pass &p = pass(Program::TextureTint, ArrayGeometry, MaskA); p.tint[3] = 1; alphaBlend(p, Factor::DstAlpha, Factor::Zero);
            }
        } else {
            alphaFill(ArrayAlpha, 1);
            pass(Program::Diffuse, ArrayAlpha, MaskA);
        }
    };
    // dst alpha := s_k * (a if weighted)
    auto setScale = [&](int k, bool timesA) {
        scratchUsed = true; held = 2;
        const u8 which = u8(ArrayScale0 + (scalar ? 0 : k));
        alphaFill(which, 2 + (scalar ? 0 : k));
        pass(Program::Diffuse, which, MaskA);
        if (!timesA) return;
        if (alphaTex) {
            if (!maUniform) { alphaFill(ArrayAlpha, 0); Pass &p = pass(Program::Diffuse, ArrayAlpha, MaskA); alphaBlend(p, Factor::DstAlpha, Factor::Zero); }
            Pass &p = pass(Program::TextureTint, ArrayGeometry, MaskA); p.tint[3] = maUniform ? ka : 1.f; alphaBlend(p, Factor::DstAlpha, Factor::Zero);
        } else {
            alphaFill(ArrayAlpha, 1);
            Pass &p = pass(Program::Diffuse, ArrayAlpha, MaskA); alphaBlend(p, Factor::DstAlpha, Factor::Zero);
        }
    };
    const bool texSrcIsA = alphaTex && maUniform;   // a TextureTint pass with tint.a = m.a outputs alpha a
    const float texTintA = alphaTex ? (maUniform ? ka : 1.f) : 1.f;
    auto viaSrc = [&](Factor f) { return f == Factor::InvSrcAlpha ? Factor::InvSrcAlpha : f == Factor::SrcAlpha ? Factor::SrcAlpha : f; };
    auto viaDst = [&](Factor f) { return f == Factor::InvSrcAlpha ? Factor::InvDstAlpha : f == Factor::SrcAlpha ? Factor::DstAlpha : f; };
    const bool fdUsesA = fd == Factor::InvSrcAlpha || fd == Factor::SrcAlpha;
    // Per-channel scaling of Dst still to do (bit per channel).
    u8 dstPending = fd == Factor::One ? 0 : rgbMask;
    // Destination factor for a pass writing `mask`: folds the pending scaling of those channels.
    auto dstFor = [&](u8 mask, bool srcIsA, bool dstIsA) -> Factor {
        if (!(dstPending & mask)) return Factor::One;
        if (fd == Factor::Zero) { dstPending &= u8(~mask); return Factor::Zero; }
        if (srcIsA) { dstPending &= u8(~mask); return viaSrc(fd); }
        if (dstIsA) { dstPending &= u8(~mask); return viaDst(fd); }
        return Factor::One;   // not foldable here
    };
    auto flushDst = [&] {   // explicit Dst *= Fd(a) for the channels still pending
        if (!dstPending) return;
        if (fd == Factor::Zero) { Pass &p = pass(Program::Uniform, ArrayGeometry, dstPending); p.tint[0] = p.tint[1] = p.tint[2] = p.tint[3] = 0; dstPending = 0; return; }
        if (fdUsesA) setA();
        Pass &p = pass(Program::Uniform, ArrayGeometry, dstPending); p.tint[0] = p.tint[1] = p.tint[2] = p.tint[3] = 0;
        colorBlend(p, Factor::Zero, viaDst(fd));
        dstPending = 0;
    };
    const bool addTerm = weight && !bZero;
    const bool texTerm = weight && rgbTex;
    u8 channelMasks[3]={u8(rgbMask&1),u8(rgbMask&2),u8(rgbMask&4)};
    bool unitScale[3]={false,false,false};
    bool mergeRB=false;
#if defined(TOUHOU_PLAN_CHANNEL_SHARE) && TOUHOU_PLAN_CHANNEL_SHARE
    if(!scalar&&texTerm){
        bool equalRG=true,equalGB=true,equalRB=true;
        unitScale[0]=unitScale[1]=unitScale[2]=true;
        for(u32 i=first;i<last;++i){
            const auto* m=terms[i].m;
            equalRG&=std::memcmp(m,m+1,sizeof(float))==0;
            equalGB&=std::memcmp(m+1,m+2,sizeof(float))==0;
            equalRB&=std::memcmp(m,m+2,sizeof(float))==0;
            for(unsigned c=0;c<3;++c)unitScale[c]&=m[c]==1.0f;
        }
        // Only adjacent channels: keep both the first prepared scale and the
        // final scratch alpha exactly where the former RGB sequence put them.
        if(equalRG&&channelMasks[0]&&channelMasks[1]){
            channelMasks[0]|=channelMasks[1];channelMasks[1]=0;++stats.sharedChannels;
        }else if(equalGB&&channelMasks[1]&&channelMasks[2]){
            channelMasks[1]|=channelMasks[2];channelMasks[2]=0;++stats.sharedChannels;
        }
        else mergeRB=equalRB&&channelMasks[0]&&channelMasks[2];
    }
#endif
    int preparedScale=-1;
#if defined(TOUHOU_PLAN_FUSE_ALPHA_SCALE) && TOUHOU_PLAN_FUSE_ALPHA_SCALE
    const bool fuseAddScale=weight==2&&alphaTex&&maUniform&&addTerm&&texTerm&&!sUniform&&rgbMask&&dstPending&&fdUsesA;
    const int firstScaleComponent=scalar?0:(rgbMask&1)?0:(rgbMask&2)?1:2;
#else
    const bool fuseAddScale=false;
    const int firstScaleComponent=0;
#endif
    if(mergeRB&&!fuseAddScale){
        // Defer R to the final B pass, not the other way around: the final
        // scratch alpha is still B's original scale. Fusion may have prepared
        // R's scale earlier, so retain that original sequence when enabled.
        channelMasks[2]|=channelMasks[0];channelMasks[0]=0;++stats.sharedChannels;
    }
    // Order: the passes that can fold the destination factor come first.
    // (a) additive term B * W
    auto doAdd = [&] {
        if (weight == 1) {   // W = 1: plain addition; its own alpha can carry a vertex alpha
            fill(ArrayAdd, [&](const Term &t, float *d) { d[0] = clamp01(t.b[0]); d[1] = clamp01(t.b[1]); d[2] = clamp01(t.b[2]); d[3] = alphaTex ? 1.f : clamp01(t.b[3]); });
            Pass &p = pass(Program::Diffuse, ArrayAdd, rgbMask);
            colorBlend(p, Factor::One, dstFor(rgbMask, !alphaTex, held == 1));
        } else if (!alphaTex) {   // W = a per vertex: the Diffuse pass's own alpha
            fill(ArrayAdd, [&](const Term &t, float *d) { d[0] = clamp01(t.b[0]); d[1] = clamp01(t.b[1]); d[2] = clamp01(t.b[2]); d[3] = clamp01(t.b[3]); });
            Pass &p = pass(Program::Diffuse, ArrayAdd, rgbMask);
            colorBlend(p, Factor::SrcAlpha, dstFor(rgbMask, true, held == 1));
        } else {             // W = texel alpha: scratch
            setA();
            fill(ArrayAdd, [&](const Term &t, float *d) {
                d[0]=clamp01(t.b[0]);d[1]=clamp01(t.b[1]);d[2]=clamp01(t.b[2]);
                d[3]=fuseAddScale?clamp01(scalar?std::max(t.m[0],std::max(t.m[1],t.m[2])):t.m[firstScaleComponent]):1;
            });
            Pass &p = pass(Program::Diffuse, ArrayAdd, rgbMask);
            colorBlend(p, Factor::DstAlpha, dstFor(rgbMask, false, true));
            if(fuseAddScale){
                // RGB still adds B*a in its original place. Alpha becomes
                // s*a, the same UCHAR4 product as the two following passes.
                p.mask|=MaskA;p.blend.srcA=Factor::DstAlpha;p.blend.dstA=Factor::Zero;
                held=2;preparedScale=firstScaleComponent;++stats.fusedAlphaScales;
            }
        }
    };
    // (b) texel term T*m*W, component k (all channels when scalar)
    auto doTex = [&](int k) {
        const u8 mask = scalar ? rgbMask : channelMasks[k];
        if (!mask) return;
        float tint[3];
        for (int c = 0; c < 3; ++c) tint[c] = scalar ? u[c] : (mask&(1u<<c)?1.f:0.f);
        if (sUniform) {
            const float s = std::max(0.f, s0);
            for (int c = 0; c < 3; ++c) tint[c] *= s;
            if (weight == 1 || (weight == 2 && texSrcIsA)) {   // no scratch: the multiplier is uniform, W is the source alpha or 1
                Pass &p = pass(Program::TextureTint, ArrayGeometry, mask);
                for (int c = 0; c < 3; ++c) p.tint[c] = tint[c];
                p.tint[3] = texTintA;
                colorBlend(p, weight == 1 ? Factor::One : Factor::SrcAlpha, dstFor(mask, texSrcIsA, held == 1));
                return;
            }
            setA();   // W = a held in the target
            Pass &p = pass(Program::TextureTint, ArrayGeometry, mask);
            for (int c = 0; c < 3; ++c) p.tint[c] = tint[c];
            p.tint[3] = texTintA;
            colorBlend(p, Factor::DstAlpha, dstFor(mask, texSrcIsA, true));
            return;
        }
        if ((dstPending & mask) && fdUsesA && !texSrcIsA) flushDst();   // cannot fold after the scratch changes
        if(!scalar&&weight==2&&unitScale[k]){
            // The former seed(1), multiply(M.a), multiply(T.a) has exactly
            // setA()'s stored alpha. Reuse it; retain the old destination-factor
            // fold/flush above so no RGB quantization or product order changes.
            if(preparedScale==k){preparedScale=-1;held=1;}
            else setA();
            ++stats.unitScales;
        }else if(preparedScale==k)preparedScale=-1;else setScale(k,weight==2);
        Pass &p = pass(Program::TextureTint, ArrayGeometry, mask);
        for (int c = 0; c < 3; ++c) p.tint[c] = tint[c];
        p.tint[3] = texTintA;
        colorBlend(p, Factor::DstAlpha, dstFor(mask, texSrcIsA, false));
    };
    const int components = texTerm ? (scalar ? 1 : 3) : 0;
    if (dstPending && fdUsesA) {
        // Prefer the pass that holds a in the target anyway (additive term with texel alpha).
        if (addTerm && weight == 2 && alphaTex) { doAdd(); for (int k = 0; k < components; ++k) doTex(k); }
        else { for (int k = 0; k < components; ++k) doTex(k); if (addTerm) doAdd(); }
    } else {
        for (int k = 0; k < components; ++k) doTex(k);
        if (addTerm) doAdd();
    }
    flushDst();   // W = 0, or nothing could fold it
    // Target alpha.
    const bool gameAlpha = (in.mask & MaskA) != 0;
    if (in.targetOpaque) {
        if (scratchUsed) { Pass &p = pass(Program::Uniform, ArrayGeometry, MaskA); p.tint[0] = p.tint[1] = p.tint[2] = 0; p.tint[3] = 1; }
    } else if (gameAlpha) {
        const Factor sa = in.blend.enable ? in.blend.srcA : Factor::One, da = in.blend.enable ? in.blend.dstA : Factor::Zero;
        if (scratchUsed && da != Factor::Zero) {   // the destination alpha was overwritten: blend as if it were 1
            ++stats.alphaTargetApprox;
            Pass &one = pass(Program::Uniform, ArrayGeometry, MaskA); one.tint[0] = one.tint[1] = one.tint[2] = 0; one.tint[3] = 1;
        }
        Pass *p;
        if (alphaTex) {
            if (!maUniform) ++stats.gouraudApprox;
            p = &pass(Program::TextureTint, ArrayGeometry, MaskA); p->tint[3] = maUniform ? ka : 1.f;
        } else { alphaFill(ArrayAlpha, 1); p = &pass(Program::Diffuse, ArrayAlpha, MaskA); }
        if (in.blend.enable) { p->blend.enable = true; p->blend.srcA = sa; p->blend.dstA = da; p->blend.eqA = in.blend.eqA; p->blend.src = Factor::Zero; p->blend.dst = Factor::One; }
    } else if (scratchUsed) ++stats.alphaTargetApprox;
    if (passes.size() > before) passes.back().depthWrite = in.depthWrite;
    stats.groupPasses += u32(passes.size() - before);
}

// Alpha test where the texel alpha decides and blending would show the rejected
// texels (ONE / ZERO, premultiplied): with reference 1 a texel passes iff its
// alpha is not 0. The target alpha becomes the mask: a := texel alpha, then 8
// doublings (k/255 -> min(1, 256k/255)) give 1 for k >= 1 and 0 for k = 0.
//   rgb := T*tint * mask + Dst * (ZERO: 1 - mask, ONE: 1, INV_SRC_ALPHA: (1 - a) applied first)
void Planner::emitStepMask(const Input &in, u32 firstTriangle, u32 triangleCount) {
    PlanTimer timer(stats.emitUs);
    const u32 first = firstTriangle * 3, count = triangleCount * 3;
    const Term &term = terms[first];
    const Factor fd = in.blend.enable ? in.blend.dst : Factor::Zero;
    const size_t before = passes.size();
    auto pass = [&](Program program, u8 mask) -> Pass & {
        Pass p = base(in); p.program = program; p.array = ArrayGeometry; p.mask = mask; p.first = first; p.count = count;
        p.texture = program == Program::TextureTint; p.depthWrite = false; p.blend = Blend{};
        p.tint[0] = p.tint[1] = p.tint[2] = p.tint[3] = 1;
        passes.push_back(p); return passes.back();
    };
    const u8 rgbMask = u8(in.mask & MaskRGB);
    { Pass &a = pass(Program::TextureTint, MaskA); a.tint[3] = term.m[3]; }
    if (fd == Factor::InvSrcAlpha) {
        Pass &d = pass(Program::Uniform, rgbMask); d.tint[0] = d.tint[1] = d.tint[2] = d.tint[3] = 0;
        d.blend.enable = true; d.blend.src = Factor::Zero; d.blend.dst = Factor::InvDstAlpha; d.blend.srcA = Factor::Zero; d.blend.dstA = Factor::One;
    }
    for (int k = 0; k < 8; ++k) {
        Pass &d = pass(Program::Uniform, MaskA); d.tint[0] = d.tint[1] = d.tint[2] = 0; d.tint[3] = 1;
        d.blend.enable = true; d.blend.src = Factor::Zero; d.blend.dst = Factor::One; d.blend.srcA = Factor::DstAlpha; d.blend.dstA = Factor::One;
    }
    {
        Pass &c = pass(Program::TextureTint, rgbMask);
        for (int k = 0; k < 3; ++k) c.tint[k] = term.m[k];
        c.tint[3] = term.m[3];
        c.blend.enable = true; c.blend.src = Factor::DstAlpha; c.blend.dst = fd == Factor::Zero ? Factor::InvDstAlpha : Factor::One;
        c.blend.srcA = Factor::Zero; c.blend.dstA = Factor::One;
    }
    if (in.targetOpaque) { Pass &r = pass(Program::Uniform, MaskA); r.tint[0] = r.tint[1] = r.tint[2] = 0; r.tint[3] = 1; }
    else if (in.mask & MaskA) {   // passing texels: their alpha (ONE/ZERO) as the original; rejected ones lose theirs
        ++stats.alphaTargetApprox;
        Pass &r = pass(Program::TextureTint, MaskA); r.tint[3] = term.m[3];
        if (in.blend.enable && fd != Factor::Zero) { r.blend.enable = true; r.blend.srcA = in.blend.srcA; r.blend.dstA = in.blend.dstA; r.blend.src = Factor::Zero; r.blend.dst = Factor::One; }
    }
    passes.back().depthWrite = in.depthWrite;
    ++stats.stepMaskGroups; ++stats.groups;
    stats.groupPasses += u32(passes.size() - before);
}

bool Planner::MaskKey::operator<(const MaskKey &o) const {
    if (mask != o.mask) return mask < o.mask;
    if (serial != o.serial) return serial < o.serial;
    return std::memcmp(uv, o.uv, sizeof(uv)) < 0;
}

void AlphaMask::build(const u8 *rgba, u32 pitch, u32 w, u32 h, u8 cmp, u32 r, u32 pixelStride) {
    static u32 serials = 0;
    serial = ++serials;
    width = w; height = h; compare = cmp; ref = r;
    dilate = (cmp == 6 || cmp == 4) ? std::max(0.f, 0.5f - float(r) / 255.f) : 0.f;
    rects.clear();
    // Pass map in blocks.
    const u32 bw = (w + block - 1) / block, bh = (h + block - 1) / block;
    std::vector<u8> blocks(size_t(bw) * bh, 0);
    // Alpha bytes/ref are integers. Their comparisons are identical to the
    // former float path (refs above 255 are above every byte, even rounded).
    // Visit a block directly and stop on its first passing texel: no software
    // integer divide x/block for every passing pixel on Cortex-A9.
    const auto bytePass=[&](u8 a){switch(cmp){
        case 0:return false;case 1:return a<r;case 2:return a==r;case 3:return a<=r;
        case 4:return a>r;case 5:return a!=r;case 6:return a>=r;default:return true;
    }};
    for(u32 by=0,y0=0;by<bh;++by,y0+=block)for(u32 bx=0,x0=0;bx<bw;++bx,x0+=block){
        bool pass=false;
        const u32 y1=std::min(h,y0+block),x1=std::min(w,x0+block);
        for(u32 y=y0;y<y1&&!pass;++y){
            const u8* row=rgba+size_t(y)*pitch;
            for(u32 x=x0;x<x1;++x)if(bytePass(row[x*pixelStride+pixelStride-1])){pass=true;break;}
        }
        blocks[size_t(by)*bw+bx]=u8(pass);
    }
    struct Open { std::uint16_t x0, x1, y0; };
    std::vector<Open> open, next;
    std::vector<std::pair<std::uint16_t, std::uint16_t>> runs;
    auto texel = [&](u32 b, u32 limit) { return std::uint16_t(std::min(b * block, limit)); };
    for (u32 by = 0; by <= bh; ++by) {
        runs.clear();
        const u32 y = texel(by, h);
        if (by < bh) {
            const u8 *row = &blocks[size_t(by) * bw];
            u32 x = 0;
            while (x < bw) {
                while (x < bw && !row[x]) ++x;
                if (x >= bw) break;
                const u32 start = x;
                while (x < bw && row[x]) ++x;
                runs.emplace_back(texel(start, w), texel(x, w));
            }
        }
        // A rectangle stays open while the same run continues on the next row.
        next.clear();
        size_t k = 0;
        std::vector<bool> used(runs.size(), false);
        for (const Open &o : open) {
            while (k < runs.size() && runs[k].first < o.x0) ++k;
            if (k < runs.size() && runs[k].first == o.x0 && runs[k].second == o.x1 && !used[k]) { used[k] = true; next.push_back(o); }
            else rects.push_back({o.x0, o.y0, o.x1, std::uint16_t(y)});
        }
        for (size_t i = 0; i < runs.size(); ++i) if (!used[i]) next.push_back({runs[i].first, runs[i].second, std::uint16_t(y)});
        std::sort(next.begin(), next.end(), [](const Open &a, const Open &b) { return a.x0 < b.x0; });
        open.swap(next);
    }
    cellsX = (w + cell - 1) / cell; cellsY = (h + cell - 1) / cell;
    cellStart.assign(size_t(cellsX) * cellsY + 1, 0);
    auto cells = [&](const Rect &q, auto &&f) {
        for (u32 cy = q.y0 / cell; cy <= (u32(q.y1) - 1) / cell && cy < cellsY; ++cy)
            for (u32 cx = q.x0 / cell; cx <= (u32(q.x1) - 1) / cell && cx < cellsX; ++cx) f(cy * cellsX + cx);
    };
    for (const Rect &q : rects) cells(q, [&](u32 c) { ++cellStart[c + 1]; });
    for (size_t c = 1; c < cellStart.size(); ++c) cellStart[c] += cellStart[c - 1];
    cellRects.assign(cellStart.back(), 0);
    std::vector<u32> fillAt(cellStart.begin(), cellStart.end() - 1);
    for (u32 i = 0; i < rects.size(); ++i) cells(rects[i], [&](u32 c) { cellRects[fillAt[c]++] = i; });
}

// Depth-only triangles covering, in each triangle of the draw, the texels the
// alpha test lets through: the mask rectangles clipped to the triangle in texel
// space, positions interpolated with the same barycentrics (UV is affine over a
// triangle, as positions are). Returns false when nothing was emitted.
// Mask rectangles clipped to one triangle in texel space, as barycentric weights of
// the triangle's vertices (3 per output triangle). A single weight with l[0] < 0
// means "no usable texel mapping: the whole triangle".
std::vector<Planner::Bary> Planner::maskBarycentrics(const AlphaMask &mask, const Vertex *v) {
    std::vector<Bary> result;
    const float W = float(mask.width), H = float(mask.height);
    float x[3], y[3];
    for (int k = 0; k < 3; ++k) { x[k] = v[k].uv[0] * W; y[k] = v[k].uv[1] * H; }
    const float minX = std::min(x[0], std::min(x[1], x[2])), minY = std::min(y[0], std::min(y[1], y[2]));
    const float shiftX = std::floor(minX / W) * W, shiftY = std::floor(minY / H) * H;
    for (int k = 0; k < 3; ++k) { x[k] -= shiftX; y[k] -= shiftY; }
    const float maxX = std::max(x[0], std::max(x[1], x[2])), maxY = std::max(y[0], std::max(y[1], y[2]));
    const float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (maxX > W + 0.01f || maxY > H + 0.01f || std::fabs(area) < 1e-6f) { result.push_back({{-1, 0, 0}}); return result; }
    const float sign = area > 0 ? 1.f : -1.f;
    auto bary = [&](float px, float py, float *l) {
        l[0] = ((x[1] - px) * (y[2] - py) - (x[2] - px) * (y[1] - py)) / area;
        l[1] = ((x[2] - px) * (y[0] - py) - (x[0] - px) * (y[2] - py)) / area;
        l[2] = 1 - l[0] - l[1];
    };
    auto inside = [&](float px, float py) {
        for (int e = 0; e < 3; ++e) {
            const float ax = x[e], ay = y[e], bx = x[(e + 1) % 3], by = y[(e + 1) % 3];
            if (((bx - ax) * (py - ay) - (by - ay) * (px - ax)) * sign < 0) return false;
        }
        return true;
    };
    std::vector<u32> marks(mask.rects.size(), 0);
    const u32 cx0 = u32(std::max(0.f, minX - shiftX)) / mask.cell, cy0 = u32(std::max(0.f, minY - shiftY)) / mask.cell;
    const u32 cx1 = std::min(mask.cellsX - 1, u32(std::max(0.f, maxX)) / mask.cell), cy1 = std::min(mask.cellsY - 1, u32(std::max(0.f, maxY)) / mask.cell);
    const float d = mask.dilate;
    for (u32 cy = cy0; cy <= cy1 && mask.cellsX; ++cy) for (u32 cx = cx0; cx <= cx1; ++cx) {
        const u32 c = cy * mask.cellsX + cx;
        for (u32 n = mask.cellStart[c]; n < mask.cellStart[c + 1]; ++n) {
            const u32 r = mask.cellRects[n];
            if (marks[r]) continue;
            marks[r] = 1;
            const AlphaMask::Rect &q = mask.rects[r];
            float px[12] = {float(q.x0) - d, float(q.x1) + d, float(q.x1) + d, float(q.x0) - d}, py[12] = {float(q.y0) - d, float(q.y0) - d, float(q.y1) + d, float(q.y1) + d};
            int count = 4;
            if (!(inside(px[0], py[0]) && inside(px[1], py[1]) && inside(px[2], py[2]) && inside(px[3], py[3]))) {
                for (int e = 0; e < 3 && count >= 3; ++e) {
                    const float ax = x[e], ay = y[e], bx = x[(e + 1) % 3], by = y[(e + 1) % 3];
                    auto side = [&](float qx, float qy) { return ((bx - ax) * (qy - ay) - (by - ay) * (qx - ax)) * sign; };
                    float nx[12], ny[12]; int m = 0;
                    for (int k = 0; k < count && m < 11; ++k) {
                        const int j = (k + 1) % count;
                        const float dp = side(px[k], py[k]), dq = side(px[j], py[j]);
                        if (dp >= 0) { nx[m] = px[k]; ny[m] = py[k]; ++m; }
                        if ((dp >= 0) != (dq >= 0)) { const float t = dp / (dp - dq); nx[m] = px[k] + (px[j] - px[k]) * t; ny[m] = py[k] + (py[j] - py[k]) * t; ++m; }
                    }
                    count = m; for (int k = 0; k < m; ++k) { px[k] = nx[k]; py[k] = ny[k]; }
                }
            }
            if (count < 3) continue;
            Bary poly[12];
            for (int k = 0; k < count; ++k) bary(px[k], py[k], poly[k].l);
            for (int k = 1; k + 1 < count; ++k) { result.push_back(poly[0]); result.push_back(poly[k]); result.push_back(poly[k + 1]); }
        }
    }
    return result;
}

// Numeric-only work: immutable source/cache, private scratch/output/statistics.
// Ranges end on original triangles/chunks. There are no GXM calls or RNG here.
void Planner::projectMaskRange(const Vertex* v,const MaskWeights& cached,size_t rangeFirst,size_t rangeEnd,
                              bool inside,u8 certifiedPlanes,float rejectMargin,bool chunks,
                              const touhou::maskchunk::Prepared* classified){
    auto& out=arrays[ArrayMask];
    const auto& weights=cached.vertices;
    const touhou::strictvec::BaryKernel interpolate(v[0].position,v[1].position,v[2].position);
#if defined(TH08_MASK_GLOBAL_REUSE_DIAG) && TH08_MASK_GLOBAL_REUSE_DIAG
    // Host-only census. This intentionally has overhead and is NEVER used to
    // claim performance: count exact coefficients actually projected after
    // coarse rejection, across chunk boundaries within this one source job.
    std::set<std::array<u32,3>> globalProjected;
#endif
#if defined(TH08_OUTSIDE_BATCH) && TH08_OUTSIDE_BATCH
#if defined(__arm__)
    const bool normalOutputs=interpolate.batchFast(cached.allSafe);
#else
    // Exercise the same range proof/integration on a scalar PC build too.
    const bool normalOutputs=cached.allSafe&&std::fegetround()==FE_TONEAREST&&
        touhou::strictvec::bounded4(v[0].position)&&touhou::strictvec::bounded4(v[1].position)&&touhou::strictvec::bounded4(v[2].position);
#endif
#endif
    const auto project=[&](size_t first,size_t count,bool rangeInside,unsigned planes,size_t chunk=size_t(-1),const touhou::maskchunk::Prepared* proofSource=nullptr){
        if(!count)return;
        const auto prepareSpans=[&](){
            depthClipSpans.clear();bool outside=false;
#if defined(TH08_MASK_FINE_CHUNKS) && TH08_MASK_FINE_CHUNKS
            if(!rangeInside&&proofSource&&!cached.fineChunks.empty()&&count>kMaskFineVertices){
                for(size_t k=0;k<count;k+=kMaskFineVertices){
                    const size_t n=std::min(kMaskFineVertices,count-k);++stats.maskFineTests;
                    const auto proof=touhou::maskchunk::certify(*proofSource,cached.fineChunks[(first+k)/kMaskFineVertices],planes);
                    const bool inside=proof.insidePlanes==31;
                    if(proof.outside){stats.maskFineSkippedVertices+=n;outside=true;}
                    else if(inside)stats.maskFineInsideVertices+=n;
                    depthClipSpans.push_back({k+n,inside,u8(proof.insidePlanes),rejectMargin,proof.outside});
                }
            }else
#endif
            depthClipSpans.push_back({count,rangeInside,u8(planes),rejectMargin});
            return outside;
        };
        bool spansReady=false,selective=false;
#if defined(TH08_MASK_FINE_PROJECT) && TH08_MASK_FINE_PROJECT
        if(!rangeInside&&proofSource&&!cached.fineChunks.empty()&&count>kMaskFineVertices){
            selective=prepareSpans()&&cached.allSafe;spansReady=true;
        }
#endif
#if defined(TH08_MASK_GLOBAL_REUSE_DIAG) && TH08_MASK_GLOBAL_REUSE_DIAG
        for(size_t k=first;k<first+count;++k){std::array<u32,3> bits;std::memcpy(bits.data(),weights[k].l,12);
            if(globalProjected.insert(bits).second)++stats.maskGlobalUniqueProjected;else ++stats.maskGlobalDuplicateProjected;}
#endif
        std::array<float,4>* projected;
#if defined(TH08_MASK_DIRECT_INSIDE) && TH08_MASK_DIRECT_INSIDE
        const size_t outputFirst=maskVertexCount;
        if(rangeInside){
            if(maskOutputPositions.size()<outputFirst+count)maskOutputPositions.resize(outputFirst+count);
            projected=maskOutputPositions.data()+outputFirst;
        }else
#endif
        {
            if(depthClipPositions.size()<count)depthClipPositions.resize(count);
            projected=depthClipPositions.data();
        }
        (interpolate.batchFast(cached.allSafe)?stats.maskWholeFastVertices:stats.maskMixedScalarVertices)+=count;
        {
            PlanTimer interpolationTimer(stats.maskInterpUs);
#if defined(TH08_MASK_FINE_PROJECT) && TH08_MASK_FINE_PROJECT
            if(selective){
#if defined(TH08_FINE_PROJECT_POISON) && TH08_FINE_PROJECT_POISON
                // Host test only: any accidental read of a skipped slot must
                // not be masked by last frame's otherwise plausible contents.
                for(size_t k=0;k<count;++k)for(float& coordinate:projected[k])coordinate=std::numeric_limits<float>::quiet_NaN();
#endif
                size_t active=0,begin=0;
                for(const auto& span:depthClipSpans){if(!span.outside)active+=span.end-begin;begin=span.end;}
                stats.maskFineProjectionSkippedVertices+=count-active;
                bool reused=false;
#if defined(TH08_MASK_VERTEX_REUSE) && TH08_MASK_VERTEX_REUSE
                if(chunk!=size_t(-1)&&chunk+1<cached.uniqueFirst.size()){
                    const size_t start=cached.uniqueFirst[chunk],uniqueCount=cached.uniqueFirst[chunk+1]-start;
                    if(uniqueCount<count){
                        // Retain the original chunk IDs and immutable weights.
                        // Project contiguous live ID runs directly: packing a
                        // second coefficient array cost more than it saved.
                        std::array<std::array<float,4>,kMaskChunkVertices> positions;
                        unsigned n=0;
#if defined(TH08_MASK_FINE_USAGE) && TH08_MASK_FINE_USAGE
                        if(chunk<cached.uniqueFineUsage.size()){
                            unsigned live=0,spanIndex=0;
                            for(const auto& span:depthClipSpans){if(!span.outside)live|=1u<<spanIndex;++spanIndex;}
                            const auto needed=touhou::fineusage::select(cached.uniqueFineUsage[chunk],live);
                            ++stats.maskFineUsageLookups;
                            for(unsigned at=0;at<uniqueCount;){
                                at=touhou::fineusage::next(needed,at,unsigned(uniqueCount),true);
                                const unsigned end=touhou::fineusage::next(needed,at,unsigned(uniqueCount),false);
                                if(end>at){interpolate.applyMany(positions.data()+at,cached.uniqueVertices.data()+start+at,cached.safe.data()+first,end-at,true);n+=end-at;}
                                at=end;
                            }
                        }else
#endif
                        {
                        std::array<bool,kMaskChunkVertices> needed{};
                        begin=0;
                        for(const auto& span:depthClipSpans){if(!span.outside)for(size_t k=begin;k<span.end;++k)needed[cached.repeatedVertices[first+k]]=true;begin=span.end;}
                        for(size_t at=0;at<uniqueCount;){
                            while(at<uniqueCount&&!needed[at])++at;
                            size_t end=at;while(end<uniqueCount&&needed[end])++end;
                            if(end>at){interpolate.applyMany(positions.data()+at,cached.uniqueVertices.data()+start+at,cached.safe.data()+first,unsigned(end-at),true);n+=unsigned(end-at);}
                            at=end;
                        }
                        }
                        begin=0;
                        for(const auto& span:depthClipSpans){if(!span.outside)for(size_t k=begin;k<span.end;++k)projected[k]=positions[cached.repeatedVertices[first+k]];begin=span.end;}
                        stats.maskUniqueProjectedVertices+=n;stats.maskDuplicateCopiedVertices+=active-n;reused=true;
                    }
                }
#endif
                if(!reused){begin=0;for(const auto& span:depthClipSpans){if(!span.outside){
                    interpolate.applyMany(projected+begin,weights.data()+first+begin,cached.safe.data()+first+begin,unsigned(span.end-begin),cached.allSafe);
                    stats.maskUniqueProjectedVertices+=span.end-begin;
                }begin=span.end;}}
            }else
#endif
            {
#if defined(TH08_MASK_VERTEX_REUSE) && TH08_MASK_VERTEX_REUSE
            if(chunk!=size_t(-1)&&chunk+1<cached.uniqueFirst.size()){
                const size_t start=cached.uniqueFirst[chunk],uniqueCount=cached.uniqueFirst[chunk+1]-start;
                if(uniqueCount<count){
                    std::array<std::array<float,4>,kMaskChunkVertices> uniquePositions;
                    interpolate.applyMany(uniquePositions.data(),cached.uniqueVertices.data()+start,cached.safe.data()+first,unsigned(uniqueCount),cached.allSafe);
                    for(size_t k=0;k<count;++k)projected[k]=uniquePositions[cached.repeatedVertices[first+k]];
                    stats.maskUniqueProjectedVertices+=uniqueCount;stats.maskDuplicateCopiedVertices+=count-uniqueCount;
                }else{
                    interpolate.applyMany(projected,weights.data()+first,cached.safe.data()+first,unsigned(count),cached.allSafe);
                    stats.maskUniqueProjectedVertices+=count;
                }
            }else
#endif
            interpolate.applyMany(projected,weights.data()+first,cached.safe.data()+first,unsigned(count),cached.allSafe);
            }
        }
#if defined(TH08_MASK_DIRECT_INSIDE) && TH08_MASK_DIRECT_INSIDE
        if(rangeInside){
            // This certificate already selected appendDepthToViewport's exact
            // uninterrupted-copy path. Retain the same projection/reuse/order,
            // but avoid the intermediate CPU scratch and its memcpy entirely.
            // No GPU-visible allocation, mapping, cache policy or issue changes.
            maskVertexCount+=u32(count);stats.maskSourceVertices+=count;
            stats.maskCertifiedInsideVertices+=count;stats.maskDirectInsideVertices+=count;
#ifndef TOUHOU_PLAN_COMPACT_MASK
            if(out.size()<maskVertexCount)out.resize(maskVertexCount);
            for(size_t k=0;k<count;++k){std::memcpy(out[outputFirst+k].position,projected[k].data(),16);out[outputFirst+k].fog[3]=1;}
#endif
            return;
        }
#endif
        if(!spansReady)prepareSpans();
#if defined(TH08_OUTSIDE_BATCH) && TH08_OUTSIDE_BATCH
        depthOutsideFlagsValid=!rangeInside&&normalOutputs&&count>=24;
        if(depthOutsideFlagsValid){
            PlanTimer classifyTimer(stats.maskClipUs);
            if(depthOutsideFlags.size()<count)depthOutsideFlags.resize(count);
            size_t start=0;
            for(const auto& span:depthClipSpans){
                if(!span.inside&&!span.outside){
                    touhou::depthbatch::classify(depthClipPositions.data()+start,depthOutsideFlags.data()+start,unsigned(span.end-start),true);
                    stats.maskOutsideBatchVertices+=span.end-start;
                }
                start=span.end;
            }
        }
#endif
        stats.maskSourceVertices+=count;appendDepthToViewport(out,count);
    };
    if(classified){
        // The immutable setup already classified this triangle-aligned range.
        // Reuse its geometry proof; do not rebuild it in each CPU helper job.
        project(rangeFirst,rangeEnd-rangeFirst,inside,certifiedPlanes,rangeFirst/kMaskChunkVertices,classified);
        return;
    }
#if defined(TH08_MASK_CHUNKS) && TH08_MASK_CHUNKS
    if(chunks){
        const float* sourcePositions[3]={v[0].position,v[1].position,v[2].position};
        const auto prepared=touhou::maskchunk::prepare(sourcePositions);
        if(!prepared.valid){project(rangeFirst,rangeEnd-rangeFirst,inside,certifiedPlanes);}
        else for(size_t first=rangeFirst,chunk=rangeFirst/kMaskChunkVertices;first<rangeEnd;first+=kMaskChunkVertices,++chunk){
            const size_t count=std::min(kMaskChunkVertices,rangeEnd-first);++stats.maskChunkTests;
            const auto proof=touhou::maskchunk::certify(prepared,cached.chunks[chunk],certifiedPlanes);
            if(proof.outside){stats.maskChunkSkippedVertices+=count;continue;}
            const unsigned planes=certifiedPlanes|proof.insidePlanes;
            const bool rangeInside=planes==31;
            if(rangeInside)stats.maskChunkInsideVertices+=count;
            project(first,count,rangeInside,planes,chunk,&prepared);
        }
    }else
#endif
    project(rangeFirst,rangeEnd-rangeFirst,inside,certifiedPlanes);
}
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
void Planner::mergeMaskPeer(){
    const auto& peer=*maskPeer;
    const size_t first=maskVertexCount,count=peer.maskVertexCount;
    maskVertexCount+=u32(count);
    if(maskOutputPositions.size()<maskVertexCount)maskOutputPositions.resize(maskVertexCount);
    if(count)std::memcpy(maskOutputPositions.data()+first,peer.maskOutputPositions.data(),count*16);
#ifndef TOUHOU_PLAN_COMPACT_MASK
    auto& out=arrays[ArrayMask];if(out.size()<maskVertexCount)out.resize(maskVertexCount);
    for(size_t k=0;k<count;++k){std::memcpy(out[first+k].position,peer.maskOutputPositions[k].data(),16);out[first+k].fog[3]=1;}
#endif
    // Every field written by projectMaskRange/appendDepthToViewport, once.
#define MERGE_MASK_STAT(field) stats.field+=peer.stats.field
    MERGE_MASK_STAT(maskSourceVertices);MERGE_MASK_STAT(maskWholeFastVertices);MERGE_MASK_STAT(maskMixedScalarVertices);
    MERGE_MASK_STAT(maskCertifiedInsideVertices);MERGE_MASK_STAT(maskWalkedTriangles);MERGE_MASK_STAT(maskClipIntersections);
    MERGE_MASK_STAT(maskEarlyRejectedTriangles);MERGE_MASK_STAT(maskSkippedPlanes);
    MERGE_MASK_STAT(maskFallbacks);
    MERGE_MASK_STAT(maskOutsideBatchVertices);
    MERGE_MASK_STAT(maskChunkTests);MERGE_MASK_STAT(maskChunkSkippedVertices);MERGE_MASK_STAT(maskChunkInsideVertices);
    MERGE_MASK_STAT(maskDirectInsideVertices);
    MERGE_MASK_STAT(maskUniqueProjectedVertices);MERGE_MASK_STAT(maskDuplicateCopiedVertices);
#if defined(TH08_MASK_GLOBAL_REUSE_DIAG) && TH08_MASK_GLOBAL_REUSE_DIAG
    MERGE_MASK_STAT(maskGlobalUniqueProjected);MERGE_MASK_STAT(maskGlobalDuplicateProjected);
#endif
    MERGE_MASK_STAT(maskFineTests);MERGE_MASK_STAT(maskFineSkippedVertices);MERGE_MASK_STAT(maskFineInsideVertices);
    MERGE_MASK_STAT(maskFineProjectionSkippedVertices);
    MERGE_MASK_STAT(maskFineUsageLookups);
    MERGE_MASK_STAT(maskInterpUs);MERGE_MASK_STAT(maskClipUs);
#undef MERGE_MASK_STAT
    ++stats.maskWorkerJobs;stats.maskWorkerSourceVertices+=peer.stats.maskSourceVertices;
}
#endif

void Planner::appendMaskTriangle(const Vertex* v,MaskWorkWeights& cached,size_t rangeFirst,size_t rangeEnd){
    auto& out=arrays[ArrayMask];depthClipSpans.clear();
#if defined(TH08_OUTSIDE_BATCH) && TH08_OUTSIDE_BATCH
    depthOutsideFlagsValid=false;
#endif
    const auto &weights = cached.vertices;
    rangeEnd=std::min(rangeEnd,weights.size());
    if (weights.size() == 1 && weights[0].l[0] < 0) {   // no texel area / several periods: the whole triangle
        ++stats.maskFallbacks;
        if(depthClipPositions.size()<3)depthClipPositions.resize(3);
        for(int k=0;k<3;++k)std::memcpy(depthClipPositions[k].data(),v[k].position,4*sizeof(float));
        depthClipSpans.push_back({3,false});stats.maskSourceVertices+=3;
        appendDepthToViewport(out,3);
        return;
    }
#if defined(TH08_MASK_POSITION_CACHE) && TH08_MASK_POSITION_CACHE
    auto& positionCache=cached;
    std::array<std::array<float,4>,3> positions{};
    bool eligible=positionCache.allSafe&&weights.size()>=3000;
    if(eligible)for(unsigned k=0;k<3;++k){
        std::memcpy(positions[k].data(),v[k].position,16);
        for(float coordinate:positions[k])eligible&=std::isfinite(coordinate);
    }
    const u32 mathMode=eligible?positionMathMode():0;
    if(eligible&&positionCache.positionCacheValid&&mathMode==positionCache.mathMode&&
       std::memcmp(positions.data(),positionCache.lastPositions.data(),sizeof positions)==0){
        ++stats.maskPositionCacheHits;stats.maskCachedSourceVertices+=weights.size();stats.maskSourceVertices+=weights.size();
        const size_t first=maskVertexCount,count=positionCache.clippedPositions.size();maskVertexCount+=u32(count);
        if(maskOutputPositions.size()<maskVertexCount)maskOutputPositions.resize(maskVertexCount);
        if(count)std::memcpy(maskOutputPositions.data()+first,positionCache.clippedPositions.data(),count*16);
#ifndef TOUHOU_PLAN_COMPACT_MASK
        if(out.size()<maskVertexCount)out.resize(maskVertexCount);
        for(size_t k=0;k<count;++k){std::memcpy(out[first+k].position,positionCache.clippedPositions[k].data(),16);out[first+k].fog[3]=1;}
#endif
        return;
    }
    if(eligible)++stats.maskPositionCacheMisses;
    positionCache.positionCacheValid=false;
    const size_t clippedStart=maskVertexCount;
#endif
    const bool inside=cached.allSafe&&certifyMaskInside(v,cached.minimumSum,cached.maximumNegative,cached.maximumAbsoluteSum);
    u8 certifiedPlanes=0;
#if defined(TOUHOU_PLAN_CERTIFIED_PLANES) && TOUHOU_PLAN_CERTIFIED_PLANES
    if(!inside&&cached.allSafe){
        const float* positions[3]={v[0].position,v[1].position,v[2].position};
        certifiedPlanes=touhou::depthcertificate::planes(positions,cached.minimumSum,cached.maximumNegative,cached.maximumAbsoluteSum);
    }
#endif
    float rejectMargin=std::numeric_limits<float>::infinity();
#if defined(TH08_MASK_EARLY_REJECT) && TH08_MASK_EARLY_REJECT
    if(!inside&&cached.allSafe){
        const float* positions[3]={v[0].position,v[1].position,v[2].position};
        rejectMargin=touhou::depthcertificate::rejectMargin(positions,cached.maximumAbsoluteSum);
    }
#endif
    const bool chunks=!inside&&!cached.chunks.empty();
    projectMaskRange(v,cached,rangeFirst,rangeEnd,inside,certifiedPlanes,rejectMargin,chunks);
#if defined(TH08_MASK_POSITION_CACHE) && TH08_MASK_POSITION_CACHE
    // Exact input/mode/mask identity only, never a tolerance or temporal
    // approximation. The owning UV cache already includes mask serial.
    // Keep at most 4 MiB of retained positions in this planner.
    if(eligible){
        constexpr size_t budget=4u*1024u*1024u;
        const size_t count=maskVertexCount-clippedStart;
        const size_t oldBytes=positionCache.clippedPositions.capacity()*16;
        if(count<=budget/16&&maskPositionCacheBytes-oldBytes+count*16<=budget){
            positionCache.clippedPositions.reserve(count);
            const size_t newBytes=positionCache.clippedPositions.capacity()*16;
            if(maskPositionCacheBytes-oldBytes+newBytes<=budget){
                maskPositionCacheBytes=maskPositionCacheBytes-oldBytes+newBytes;
                positionCache.clippedPositions.resize(count);
                if(count)std::memcpy(positionCache.clippedPositions.data(),maskOutputPositions.data()+clippedStart,count*16);
                positionCache.lastPositions=positions;positionCache.mathMode=mathMode;positionCache.positionCacheValid=true;
            }else{
                std::vector<std::array<float,4>> empty;positionCache.clippedPositions.swap(empty);
                maskPositionCacheBytes-=oldBytes;
            }
        }
    }
#endif
}

#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH
// Keep each mask's pass position; postpone only its independent numerical work.
void Planner::finishMaskRequests(){
    PlanTimer timer(stats.maskUs);
    collectMaskJobs=false;
    maskRequestCounts.assign(maskRequests.size(),0);maskPeerRequestCounts.assign(maskRequests.size(),0);
    size_t total=0;for(const auto& job:maskJobs)total+=job.cached->vertices.size();
    size_t split=maskJobs.size();
    unsigned mainUnits=32;
#if (defined(TH08_MASK_BALANCE) && TH08_MASK_BALANCE) || (defined(TH08_MASK_PHASES) && TH08_MASK_PHASES)
    // Fixed-share runs also need the actual prefix/suffix completion times.
    // Only three clock samples per whole-draw job, never per mask vertex.
#if defined(TH08_MASK_BALANCE) && TH08_MASK_BALANCE
    mainUnits=maskBalance.units;
#endif
    const std::uint64_t dispatched=maskWorkClock?maskWorkClock():0;
    std::uint64_t helperEnded=0,parentEnded=0;
#endif
#if defined(TH08_MASK_SUBJOB_SPLIT) && TH08_MASK_SUBJOB_SPLIT
    if(total>=6144&&!maskJobs.empty()){
        // Cut at most ONE original job. This preserves the one dispatch and
        // one ordered merge; don't turn each small chunk into another task.
        const size_t target=std::uint64_t(total)*mainUnits/64;
        size_t work=0;split=0;
        do{work+=maskJobs[split++].cached->vertices.size();}while(split<maskJobs.size()&&work<target);
        const size_t index=split-1,count=maskJobs[index].cached->vertices.size();
        const size_t before=work-count,wanted=target>before?target-before:0;
        const size_t cut=(wanted/kMaskChunkVertices)*kMaskChunkVertices;
        if(!maskJobs[index].cached->chunks.empty()&&cut&&cut<count){
            MaskJob tail=maskJobs[index];tail.first=cut;
            maskJobs[index].end=cut;
            maskJobs.insert(maskJobs.begin()+split,tail);
            // Requests keep the SAME output pass and original triangle order.
            // Both slices belong to the request containing the old job.
            for(auto& request:maskRequests){if(request.firstJob>index)++request.firstJob;if(request.endJob>index)++request.endJob;}
            ++stats.maskSubjobSplits;
        }
    }
#else
    if(total>=6144&&maskJobs.size()>1){
        size_t work=0;split=0;
        do{work+=maskJobs[split++].cached->vertices.size();}
        while(split+1<maskJobs.size()&&work<std::uint64_t(total)*mainUnits/64);
    }
#endif
    const auto run=[this](Planner& destination,size_t first,size_t end,std::vector<u32>& counts){
        size_t request=0;
        while(request<maskRequests.size()&&first>=maskRequests[request].endJob)++request;
        for(size_t j=first;j<end;++j){
            while(request<maskRequests.size()&&j>=maskRequests[request].endJob)++request;
            const u32 before=destination.maskVertexCount;
            const auto& job=maskJobs[j];destination.appendMaskTriangle(job.v,*job.cached,job.first,job.end);
            counts[request]+=destination.maskVertexCount-before;
        }
    };
    if(split<maskJobs.size()){
        auto& peer=*maskPeer;peer.maskVertexCount=0;peer.stats.clear();
        touhou::vitacore::FrameWorker::Tasks task;
        task.emplace_back([this,run,split
#if (defined(TH08_MASK_BALANCE) && TH08_MASK_BALANCE) || (defined(TH08_MASK_PHASES) && TH08_MASK_PHASES)
                          ,&helperEnded
#endif
        ]{
            run(*maskPeer,split,maskJobs.size(),maskPeerRequestCounts);
#if (defined(TH08_MASK_BALANCE) && TH08_MASK_BALANCE) || (defined(TH08_MASK_PHASES) && TH08_MASK_PHASES)
            if(maskWorkClock)helperEnded=maskWorkClock();
#endif
        });
        maskWorker->submit(std::move(task));
    }
    run(*this,0,split,maskRequestCounts);
#if (defined(TH08_MASK_BALANCE) && TH08_MASK_BALANCE) || (defined(TH08_MASK_PHASES) && TH08_MASK_PHASES)
    if(maskWorkClock)parentEnded=maskWorkClock();
#endif
    if(split<maskJobs.size()){
        {PlanTimer wait(stats.maskWorkerWaitUs);maskWorker->drain();}
        mergeMaskPeer();
#if (defined(TH08_MASK_BALANCE) && TH08_MASK_BALANCE) || (defined(TH08_MASK_PHASES) && TH08_MASK_PHASES)
        // Read helperEnded only AFTER the worker's mutex/CV completion barrier.
        if(dispatched&&parentEnded>=dispatched&&helperEnded>=dispatched){
            const auto main=parentEnded-dispatched,helper=helperEnded-dispatched;
            stats.maskParentWorkUs+=main;stats.maskHelperWorkUs+=helper;stats.maskBalanceUnits+=mainUnits;
#if defined(TH08_MASK_BALANCE) && TH08_MASK_BALANCE
            maskBalance.observe(main,helper);
#endif
        }
#endif
    }
    u32 first=0;
    for(size_t i=0;i<maskRequests.size();++i){
        auto& pass=passes[maskRequests[i].pass];
        pass.array=ArrayMask;pass.first=first;pass.count=maskRequestCounts[i]+maskPeerRequestCounts[i];first+=pass.count;
    }
    stats.maskTriangles+=maskVertexCount/3;
    passes.erase(std::remove_if(passes.begin(),passes.end(),[](const Pass& p){return !p.count;}),passes.end());
}
#endif

#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM && defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
void Planner::finishGpuMaskCommands(){
    if(gpuCpuJobs.empty())return;
    PlanTimer timer(stats.maskUs);
    size_t total=0;for(const auto& job:gpuCpuJobs)total+=job.end-job.first;
    size_t split=gpuCpuJobs.size();
    if(total>=3072&&gpuCpuJobs.size()>1){
        size_t work=0;split=0;
        do{const auto& job=gpuCpuJobs[split++];work+=job.end-job.first;}
        while(split+1<gpuCpuJobs.size()&&work<total/2);
    }
    const auto run=[this](Planner& destination,size_t first,size_t end){
        for(size_t k=first;k<end;++k){const auto& job=gpuCpuJobs[k];
            const u32 before=destination.maskVertexCount;
            if(job.proof!=size_t(-1))destination.projectMaskRange(job.v,*job.cached,job.first,job.end,false,job.planes,
                std::numeric_limits<float>::infinity(),true,&gpuCpuProofs[job.proof]);
            else destination.appendMaskTriangle(job.v,*job.cached,job.first,job.end);
            auto& command=gpuMaskCommands[job.command];command.first=before;command.count=destination.maskVertexCount-before;
        }
    };
    const auto started=maskWorkClock?maskWorkClock():0;
    std::uint64_t helperEnded=0;
    if(split<gpuCpuJobs.size()){
        maskPeer->maskVertexCount=0;maskPeer->stats.clear();
        touhou::vitacore::FrameWorker::Tasks tasks;
        tasks.emplace_back([this,run,split,&helperEnded]{run(*maskPeer,split,gpuCpuJobs.size());if(maskWorkClock)helperEnded=maskWorkClock();});
        maskWorker->submit(std::move(tasks));
    }
    run(*this,0,split);const auto parentEnded=maskWorkClock?maskWorkClock():0;
    if(split<gpuCpuJobs.size()){
        {PlanTimer wait(stats.maskWorkerWaitUs);maskWorker->drain();}
        const u32 parentCount=maskVertexCount;
        for(size_t k=split;k<gpuCpuJobs.size();++k)gpuMaskCommands[gpuCpuJobs[k].command].first+=parentCount;
        mergeMaskPeer();
        if(started&&parentEnded>=started&&helperEnded>=started){
            stats.maskParentWorkUs+=parentEnded-started;stats.maskHelperWorkUs+=helperEnded-started;stats.maskBalanceUnits+=32;
        }
    }
    for(const auto& job:gpuCpuJobs)stats.maskGpuFallbackVertices+=gpuMaskCommands[job.command].count;
    // The maskDepth setup counted GPU vertices only; fallback output becomes
    // known after the numeric workers complete.
    stats.maskTriangles+=maskVertexCount/3;
    std::vector<GpuMaskCommand> finished;finished.reserve(gpuMaskCommands.size());
    for(auto& pass:passes)if(pass.gpuMaskCommands){
        const u32 begin=u32(finished.size());
        for(u32 k=pass.first;k<pass.first+pass.count;++k){auto& command=gpuMaskCommands[k];if(!command.count)continue;
            if(finished.size()>begin&&!finished.back().weights&&!command.weights&&finished.back().first+finished.back().count==command.first)
                finished.back().count+=command.count;
            else finished.push_back(std::move(command));
        }
        pass.first=begin;pass.count=u32(finished.size())-begin;
    }
    gpuMaskCommands.swap(finished);gpuCpuJobs.clear();
    passes.erase(std::remove_if(passes.begin(),passes.end(),[](const Pass& p){return !p.count;}),passes.end());
}
#endif

int Planner::maskDepth(const Input &in, const Vertex *triangles, u32 firstTriangle, u32 triangleCount, u32 &maskFirst, u32 &maskCount) {
    PlanTimer timer(stats.maskUs);
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES && defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH
    MaskPhaseTimer setup(stats.maskSetupPhaseUs,collectMaskJobs?maskWorkClock:nullptr);
#endif
    used |= 1u << ArrayMask;
    maskFirst = maskVertexCount; maskCount = 0;
    // The tested alpha is texel alpha x m.a (uniform here; first vertex otherwise, counted).
    const u32 firstVertex = firstTriangle * 3, endVertex = (firstTriangle + triangleCount) * 3;
    float ka = 1.f;
    {   // the multiplier of the texel alpha, from the triangles themselves (fog leaves alpha alone)
        PlanTimer evaluateTimer(stats.evaluateUs);
        u32 flags = 0; Term t;
        for (u32 i = firstVertex; i < endVertex; ++i) {
#if defined(TH08_MASK_ALPHA_ONLY) && TH08_MASK_ALPHA_ONLY
            if(!maskAlphaWeight(in,triangles[i],t.m[3]))evaluate(in,triangles[i],t,flags);
#else
            evaluate(in, triangles[i], t, flags);
#endif
            if (i == firstVertex) ka = t.m[3]; else if (t.m[3] != ka) { ++stats.gouraudApprox; break; }
        }
    }
    if (!(ka > 0)) return 1;   // nothing passes: no depth at all
    u32 texelRef = in.alphaRef;
    if (ka < 1) {
        const float need = float(in.alphaRef) / ka;
        texelRef = need > 255.f ? 256u : u32(std::ceil(need - 1e-4f));
        if (in.alphaCompare == 4) texelRef = u32(std::floor(need + 1e-4f));   // '>' stays strict
    }
    if (texelRef > 255 && (in.alphaCompare == 6 || in.alphaCompare == 4)) return 1;
    const AlphaMask *found = in.depthMask(in.depthMaskUser, in.alphaCompare, texelRef);
    if (!found) { ++stats.maskFallbacks; return 2; }
    const AlphaMask &mask = *found;
    const Vertex *tri = triangles;
    bool collecting=false;
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    const bool gpuTransform=in.gpuMaskTransform;
    const size_t firstCommand=gpuMaskCommands.size();
#endif
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH
    collecting=collectMaskJobs;
#endif
    if (!collecting
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
        &&!gpuTransform
#endif
        &&maskCache.size() > 4096) {maskCache.clear();maskPositionCacheBytes=0;}
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && (!defined(TH08_MASK_POSITION_CACHE) || !TH08_MASK_POSITION_CACHE)
    if(!collecting)maskJobs.clear();
    const size_t firstJob=maskJobs.size();
#endif
    for (u32 i = firstVertex; i + 2 < endVertex; i += 3) {
        const Vertex *v = &tri[i];
        if (outsideTriangle(v)) continue;
        MaskKey key{&mask, mask.serial, {v[0].uv[0], v[0].uv[1], v[1].uv[0], v[1].uv[1], v[2].uv[0], v[2].uv[1]}};
        auto found = maskCache.find(key);
        if (found == maskCache.end()) {
            MaskWeights cached;cached.vertices=maskBarycentrics(mask,v);cached.safe.reserve(cached.vertices.size());
#if defined(TH08_GPU_MASK_CPU_DEPTH) && TH08_GPU_MASK_CPU_DEPTH
            cached.gpuDepthBadPrefix.reserve(cached.vertices.size()+1);cached.gpuDepthBadPrefix.push_back(0);
            cached.gpuDepthNearest=touhou::depthcertificate::nearest();
#endif
            cached.minimumSum=std::numeric_limits<double>::infinity();
            for(const auto& weight:cached.vertices) {
                bool safe=true;double sum=0,negative=0,absolute=0;
                for(float l:weight.l){safe &= touhou::strictvec::boundedCoefficient(l);sum+=l;negative+=std::max(0.,-double(l));absolute+=std::fabs(double(l));}
                cached.allSafe &= safe;
                cached.safe.push_back(safe);
                cached.minimumSum=std::min(cached.minimumSum,sum-1e-12*absolute);
                cached.maximumNegative=std::max(cached.maximumNegative,negative+1e-12*absolute);
                cached.maximumAbsoluteSum=std::max(cached.maximumAbsoluteSum,absolute*(1+1e-12));
#if defined(TH08_GPU_MASK_CPU_DEPTH) && TH08_GPU_MASK_CPU_DEPTH
                const float sumRounded=(weight.l[0]+weight.l[1])+weight.l[2];
                cached.gpuDepthBadPrefix.push_back(cached.gpuDepthBadPrefix.back()+u32(sumRounded!=1));
#endif
            }
#if defined(TH08_MASK_CHUNKS) && TH08_MASK_CHUNKS
            if(cached.allSafe&&cached.vertices.size()>=kMaskChunkVertices){
                for(size_t first=0;first<cached.vertices.size();first+=kMaskChunkVertices){
                    const size_t end=std::min(first+kMaskChunkVertices,cached.vertices.size());
                    cached.chunks.push_back(chunkBounds(cached.vertices.data()+first,end-first));
#if defined(TH08_MASK_FINE_CHUNKS) && TH08_MASK_FINE_CHUNKS
                    for(size_t k=first;k<end;k+=kMaskFineVertices)
                        cached.fineChunks.push_back(chunkBounds(cached.vertices.data()+k,std::min(kMaskFineVertices,end-k)));
#endif
#if defined(TH08_MASK_VERTEX_REUSE) && TH08_MASK_VERTEX_REUSE
                    // The polygon fan repeats its anchor and shared corners.
                    // Index exact 12-byte weights only; keep every emitted
                    // triangle/vertex in its original order after projection.
                    const size_t uniqueStart=cached.uniqueVertices.size();
                    cached.uniqueFirst.push_back(u32(uniqueStart));
                    unsigned slots[256]{};
#if defined(TH08_MASK_FINE_USAGE) && TH08_MASK_FINE_USAGE
                    touhou::fineusage::Usage usage{};
#endif
                    for(size_t k=first;k<end;++k){
                        u32 bits[3];std::memcpy(bits,cached.vertices[k].l,sizeof bits);
                        u32 hash=(bits[0]*0x9e3779b9u)^(bits[1]*0x85ebca6bu)^(bits[2]*0xc2b2ae35u);hash^=hash>>16;
                        unsigned slot=hash&255;
                        while(slots[slot]&&std::memcmp(cached.uniqueVertices[uniqueStart+slots[slot]-1].l,bits,sizeof bits))slot=(slot+1)&255;
                        if(!slots[slot]){cached.uniqueVertices.push_back(cached.vertices[k]);slots[slot]=unsigned(cached.uniqueVertices.size()-uniqueStart);}
                        cached.repeatedVertices.push_back(u8(slots[slot]-1));
#if defined(TH08_MASK_FINE_USAGE) && TH08_MASK_FINE_USAGE
                        touhou::fineusage::record(usage,unsigned((k-first)/kMaskFineVertices),slots[slot]-1);
#endif
                    }
#if defined(TH08_MASK_FINE_USAGE) && TH08_MASK_FINE_USAGE
                    cached.uniqueFineUsage.push_back(usage);
#endif
#endif
                }
#if defined(TH08_MASK_VERTEX_REUSE) && TH08_MASK_VERTEX_REUSE
                cached.uniqueFirst.push_back(u32(cached.uniqueVertices.size()));
#endif
            }
#endif
            found = maskCache.emplace(key,std::move(cached)).first; ++stats.maskCacheMisses;
        }
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
        if(gpuTransform){
            auto& cached=found->second;
            const size_t sourceFirstCommand=gpuMaskCommands.size();
            touhou::maskchunk::Prepared sourcePrepared;bool sourceHasPrepared=false;
            size_t sourceProofIndex=size_t(-1);
            const auto depthSafe=[&](size_t first,size_t count){
#if defined(TH08_GPU_MASK_CPU_DEPTH) && TH08_GPU_MASK_CPU_DEPTH
                const bool sourceOK=cached.gpuDepthNearest&&v[0].position[3]==1&&v[1].position[3]==1&&v[2].position[3]==1;
#if defined(TH08_GPU_MASK_NORMALIZE_W) && TH08_GPU_MASK_NORMALIZE_W
                return sourceOK;
#else
                return sourceOK&&cached.gpuDepthBadPrefix[first]==cached.gpuDepthBadPrefix[first+count];
#endif
#else
                return true;
#endif
            };
            // Region clipping is not an exact replacement for CPU depth
            // clipping. Only whole, certified-inside masks qualify here.
            const bool eligible=touhou::depthcertificate::nearest()&&cached.allSafe&&cached.vertices.size()>=96&&depthSafe(0,cached.vertices.size())&&
                certifyMaskInside(v,cached.minimumSum,cached.maximumNegative,cached.maximumAbsoluteSum);
            const auto gpuRange=[&](size_t first,size_t count){
                if(!cached.gpuWeights){
                    auto weights=std::make_shared<std::vector<GpuMaskVertex>>(cached.vertices.size());
                    for(size_t k=0;k<weights->size();++k)std::memcpy((*weights)[k].weights,cached.vertices[k].l,12);
                    cached.gpuWeights=std::move(weights);
                }
                if(gpuMaskCommands.size()>sourceFirstCommand&&gpuMaskCommands.back().weights==cached.gpuWeights&&
                   gpuMaskCommands.back().first+gpuMaskCommands.back().count==first){
                    gpuMaskCommands.back().count+=u32(count);
                    stats.maskSourceVertices+=count;stats.maskGpuVertices+=count;return;
                }
                GpuMaskCommand command;command.weights=cached.gpuWeights;
#if defined(TH08_GPU_MASK_CPU_DEPTH) && TH08_GPU_MASK_CPU_DEPTH
                command.cpuDepth=1;
#if defined(TH08_GPU_MASK_NORMALIZE_W) && TH08_GPU_MASK_NORMALIZE_W
                command.cpuDepth=2;
#endif
#endif
                command.first=u32(first);command.count=u32(count);
                for(unsigned k=0;k<3;++k)std::memcpy(command.matrix.data()+4*k,v[k].position,16);
                gpuMaskCommands.push_back(std::move(command));
                stats.maskSourceVertices+=count;stats.maskGpuVertices+=count;++stats.maskGpuDraws;
            };
            const auto cpuRange=[&](size_t first,size_t end,u8 planes=0){
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
                if(maskWorker){
                    if(sourceHasPrepared&&sourceProofIndex==size_t(-1)){
                        sourceProofIndex=gpuCpuProofs.size();gpuCpuProofs.push_back(sourcePrepared);
                    }
                    gpuCpuJobs.push_back({v,&cached,first,end,gpuMaskCommands.size(),sourceProofIndex,planes});
                    gpuMaskCommands.emplace_back();return;
                }
#endif
                const u32 before=maskVertexCount;
                if(sourceHasPrepared)projectMaskRange(v,cached,first,end,false,planes,std::numeric_limits<float>::infinity(),true,&sourcePrepared);
                else appendMaskTriangle(v,cached,first,end);
                const u32 n=maskVertexCount-before;stats.maskGpuFallbackVertices+=n;
                if(n){
                    if(gpuMaskCommands.size()>firstCommand&&!gpuMaskCommands.back().weights&&
                       gpuMaskCommands.back().first+gpuMaskCommands.back().count==before)gpuMaskCommands.back().count+=n;
                    else {GpuMaskCommand command;command.first=before;command.count=n;gpuMaskCommands.push_back(std::move(command));}
                }
            };
            if(eligible)gpuRange(0,cached.vertices.size());
            else if(cached.allSafe&&!cached.chunks.empty()){
                const float* positions[3]={v[0].position,v[1].position,v[2].position};
                sourcePrepared=touhou::maskchunk::prepare(positions);const auto& prepared=sourcePrepared;
                sourceHasPrepared=prepared.valid;
                if(!prepared.valid)cpuRange(0,cached.vertices.size());
                else for(size_t first=0,chunk=0;first<cached.vertices.size();first+=kMaskChunkVertices,++chunk){
                    const size_t n=std::min(kMaskChunkVertices,cached.vertices.size()-first);
                    const auto proof=touhou::maskchunk::certify(prepared,cached.chunks[chunk]);
                    if(proof.outside){++stats.maskChunkTests;stats.maskChunkSkippedVertices+=n;continue;}
                    if(proof.insidePlanes==31&&depthSafe(first,n)){++stats.maskChunkTests;stats.maskChunkInsideVertices+=n;gpuRange(first,n);}
                    else if(!cached.fineChunks.empty()&&n>kMaskFineVertices){
                        // The original CPU path already visits these exact
                        // 24-vertex spans. Send its certified-inside spans to
                        // the GPU as well, preserving order and coefficients.
                        for(size_t at=first;at<first+n;at+=kMaskFineVertices){
                            const size_t count=std::min(kMaskFineVertices,first+n-at);++stats.maskFineTests;
                            const auto fine=touhou::maskchunk::certify(prepared,cached.fineChunks[at/kMaskFineVertices],proof.insidePlanes);
                            if(fine.outside){stats.maskFineSkippedVertices+=count;continue;}
                            if(fine.insidePlanes==31&&depthSafe(at,count)){stats.maskFineInsideVertices+=count;gpuRange(at,count);}
                            else cpuRange(at,at+count,u8(fine.insidePlanes));
                        }
                    }else cpuRange(first,first+n,u8(proof.insidePlanes));
                }
            }else cpuRange(0,cached.vertices.size());
            continue;
        }
#endif
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && (!defined(TH08_MASK_POSITION_CACHE) || !TH08_MASK_POSITION_CACHE)
        if(maskWorker){maskJobs.push_back({v,&found->second});continue;}
#endif
        appendMaskTriangle(v,found->second);
    }
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    if(gpuTransform){
        maskFirst=u32(firstCommand);maskCount=u32(gpuMaskCommands.size()-firstCommand);
        for(size_t k=firstCommand;k<gpuMaskCommands.size();++k)stats.maskTriangles+=gpuMaskCommands[k].count/3;
        return maskCount?4:1;
    }
#endif
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && (!defined(TH08_MASK_POSITION_CACHE) || !TH08_MASK_POSITION_CACHE)
#if defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH
    if(collecting){maskRequests.push_back({firstJob,maskJobs.size(),0});return 3;}
#endif
    if(maskWorker){
        size_t total=0;for(const auto& job:maskJobs)total+=job.cached->vertices.size();
        size_t split=maskJobs.size();
        if(total>=6144&&maskJobs.size()>1){
            size_t work=0;split=0;
            do{work+=maskJobs[split++].cached->vertices.size();}
            while(split+1<maskJobs.size()&&work<total/2);
            auto& peer=*maskPeer;peer.maskVertexCount=0;peer.stats.clear();
            touhou::vitacore::FrameWorker::Tasks task;
            task.emplace_back([this,&peer,split]{
                for(size_t j=split;j<maskJobs.size();++j){
                    const auto& job=maskJobs[j];peer.appendMaskTriangle(job.v,*job.cached);
                }
            });
            maskWorker->submit(std::move(task));
        }
        for(size_t j=0;j<split;++j){const auto& job=maskJobs[j];appendMaskTriangle(job.v,*job.cached);}
        if(split<maskJobs.size()){
            {PlanTimer wait(stats.maskWorkerWaitUs);maskWorker->drain();}
            mergeMaskPeer();
        }
    }
#endif
    maskCount = maskVertexCount - maskFirst;
    stats.maskTriangles += maskCount / 3;
    return maskCount ? 0 : 1;
}

void Planner::emitRange(const Input &I, u32 first, u32 triangles, bool stepMask) {
    (void)stepMask;
    u32 t = first;
    while (t < triangles) {
        const u8 kind = kinds[t];
        const u32 start = t;
        if (kind == 0) {
            while (t < triangles && kinds[t] == 0) ++t;
            Term none{}; emitSingle(I, start * 3, (t - start) * 3, Topology::Triangles, none, true);
            ++stats.runs; continue;
        }
        if (kind == 1) {
            const Term &ref = terms[t * 3];
            ++t;
            while (t < triangles && kinds[t] == 1 && touhou::colourbits::rgbaEqual(terms[t * 3].m, ref.m) &&
                   (!I.textureOpaque || terms[t * 3].b[3] == ref.b[3])) ++t;
            emitSingle(I, start * 3, (t - start) * 3, Topology::Triangles, ref, false);
            ++stats.runs; continue;
        }
        if (kind == 3) {   // step mask: also split where the multiplier changes
            while (t < triangles && kinds[t] == 3) ++t;
            u32 a = start;
            while (a < t) {
                u32 b = a + 1;
                while (b < t && touhou::colourbits::rgbaEqual(terms[b * 3].m, terms[a * 3].m)) ++b;
                groups(grouping, arrays[ArrayGeometry].data(), a, b, [&](u32 f, u32 n) { emitStepMask(I, f, n); });
                a = b;
            }
            continue;
        }
        while (t < triangles && kinds[t] == 2) ++t;
        groups(grouping, arrays[ArrayGeometry].data(), start, t, [&](u32 f, u32 n) { emitGroup(I, f, n); });
    }
}

bool Planner::buildMask(const Input &in) {
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
    MaskPhaseTimer phase(stats.maskDeferredPhaseUs,maskWorkClock,&stats.maskSourceVertices,&stats.maskDeferredSourceVertices);
#endif
    passes.clear();
    colourUsed=0;
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    gpuMaskCommands.clear();
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
    gpuCpuJobs.clear();
    gpuCpuProofs.clear();
#endif
    if(maskCache.size()>4096){maskCache.clear();maskPositionCacheBytes=0;}
#endif
    used = 1u << ArrayGeometry;
    geometryIsInput = false;
    maskDeferred = false;
    maskDeferredFirst=maskDeferredTriangles=0;
    maskVertexCount = 0;
    input = in.vertices;
    if (!in.vertices || !in.count || !in.depthMask || in.topology < Topology::Triangles) return false;
    expand(in);
    originals = arrays[ArrayGeometry];
    vertexCount = u32(originals.size());
    u32 maskFirst = 0, maskCount = 0;
    const int result = maskDepth(in, originals.data(), 0, vertexCount / 3, maskFirst, maskCount);
    if (result == 1) return false;
    Pass p;
    p.program = Program::Uniform; p.mask = 0; p.depthWrite = true; p.texture = false;
    p.topology = Topology::Triangles; p.blend = Blend{};
    p.tint[0] = p.tint[1] = p.tint[2] = p.tint[3] = 0;
    if (result == 0 || result == 4) { p.array = ArrayMask; p.first = maskFirst; p.count = maskCount; }
    else { p.array = ArrayGeometry; p.first = 0; p.count = vertexCount; }
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    p.gpuMaskCommands=result==4;
#endif
    if (!p.count) return false;
    passes.push_back(p);
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM && defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
    if(in.gpuMaskTransform&&maskWorker)finishGpuMaskCommands();
    if(passes.empty())return false;
#endif
    ++stats.maskedDepthDraws;
    stats.passes += 1;
    return true;
}

bool Planner::buildFragmentGeometry(const Input& in,Topology& topology){
    passes.clear();colourUsed=0;maskDeferred=false;
    maskDeferredFirst=maskDeferredTriangles=maskVertexCount=vertexCount=0;
    used=1u<<ArrayGeometry;geometryIsInput=true;input=in.vertices;
    topology=in.topology;
    if(!in.vertices||!in.count)return false;
    bool outsideViewport=false;
    if(!in.hardwareColourClip||in.depthWrite){
        for(u32 i=0;i<in.count&&!outsideViewport;++i){
            const auto* p=in.vertices[i].position;
            outsideViewport=!(p[3]>0)||std::fabs(p[0])>p[3]||std::fabs(p[1])>p[3];
        }
    }
    if(!outsideViewport||in.topology<Topology::Triangles){vertexCount=in.count;return true;}
    expand(in);geometryIsInput=false;clipViewport();topology=Topology::Triangles;
    vertexCount=u32(arrays[ArrayGeometry].size());return vertexCount!=0;
}

bool Planner::build(const Input &in) {
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
    BuildPhaseTimer coarse(stats.buildFrontUs,maskWorkClock);
#endif
    passes.clear();
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
    gpuMaskCommands.clear();
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
    gpuCpuJobs.clear();
    gpuCpuProofs.clear();
#endif
    if(maskCache.size()>4096){maskCache.clear();maskPositionCacheBytes=0;}
#endif
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH
    collectMaskJobs=false;maskRequests.clear();
#endif
    colourUsed=0;
    maskDeferred = false;
    maskDeferredFirst=maskDeferredTriangles=0;
    used = 1u << ArrayGeometry;
    geometryIsInput = false;
    vertexCount = 0;
    maskVertexCount = 0;
    drawFlags = 0;
    input = in.vertices;
    ++stats.draws;
    if (!in.vertices || !in.count) return false;
    const bool alphaInTexel = in.texture && !in.textureOpaque;
    const bool testActive = in.alphaTest && in.alphaCompare != 7;
    if (in.depthWrite && in.depthTest && testActive && alphaInTexel) ++stats.alphaTestDepth;
    // Points and lines: one pass; the first vertex decides a texel multiplier.
    if (in.topology < Topology::Triangles) {
        u32 flags = 0;
        terms.resize(in.count);
        bool untextured = true, uniform = true;
        for (u32 i = 0; i < in.count; ++i) {
            evaluate(in, in.vertices[i], terms[i], flags);
            for (int c = 0; c < 4; ++c) { if (!isZero(terms[i].m[c])) untextured = false; if (terms[i].m[c] != terms[0].m[c]) uniform = false; }
        }
        if (!untextured && !uniform) ++stats.gouraudApprox;
        auto &g = arrays[ArrayGeometry];
        g.assign(in.vertices, in.vertices + in.count);
        for (u32 i = 0; i < in.count; ++i) for (int c = 0; c < 4; ++c) g[i].diffuse[c] = clamp01(terms[i].b[c]);
        vertexCount = in.count;
        emitSingle(in, 0, in.count, in.topology, terms[0], untextured);
        if (flags & FlagUnsupported) ++stats.unsupportedCombiner;
        stats.passes += u32(passes.size());
        return true;
    }
    bool preparedFacts=false;
#if defined(TH08_VERTEX_FACTS) && TH08_VERTEX_FACTS
    preparedFacts=in.geometryFacts.validFor(in.count);
    if(preparedFacts)++stats.preparedGeometryDraws;
#endif
    bool fogActive = false;   // a factor below 1 somewhere (at or above 1 the fog changes nothing)
    if(in.fog&&preparedFacts)fogActive=in.geometryFacts.has(GeometryFogActive);
    else if (in.fog) for (u32 i = 0; i < in.count && !fogActive; ++i) fogActive = in.vertices[i].fog[3] < 1;
    Input local = in;
    if (!fogActive) local.fog = false;
    const Input &I = local;
    // Forms recognised without per-vertex evaluation.
    auto plainArg = [](const Arg &a, u8 source) { return a.source == source && !a.complement && !a.alphaOnly; };
    auto isMul = [&](const Combiner &c, u8 other) { return c.op == 3 && ((plainArg(c.first, 1) && plainArg(c.second, other)) || (plainArg(c.first, other) && plainArg(c.second, 1))); };
    auto isFirst = [&](const Combiner &c, u8 source) { return (c.op == 1 && plainArg(c.first, source)) || (c.op == 2 && plainArg(c.second, source)); };
    const bool untexturedForm = !I.texture || ((I.color.op == 0 || isFirst(I.color, 0)) && (I.alpha.op == 0 || isFirst(I.alpha, 0)));
    const bool texFactorForm = I.texture && isMul(I.color, 2) && isMul(I.alpha, 2);
    const bool texOnlyForm = I.texture && isFirst(I.color, 1) && isFirst(I.alpha, 1);
    const bool texDiffuseForm = I.texture && isMul(I.color, 0) && isMul(I.alpha, 0);
    // Alpha test. Per-vertex alpha (no texel alpha in it): exact clip. Texel alpha:
    // with SRC_ALPHA blending a rejected texel of alpha 0 adds nothing (reference 1);
    // with ONE / ZERO the step mask; anything else is counted, not emulated.
    const Factor fs = I.blend.enable ? I.blend.src : Factor::One, fd = I.blend.enable ? I.blend.dst : Factor::Zero;
    const bool zeroOnlyTest = (I.alphaCompare == 6 && I.alphaRef <= 1) || (I.alphaCompare == 4 && I.alphaRef == 0);
    const bool srcAlphaBlend = I.blend.enable && fs == Factor::SrcAlpha && (fd == Factor::InvSrcAlpha || fd == Factor::One);
    const bool texelAlphaForm = alphaInTexel && !untexturedForm;
    const bool clipNeeded = testActive && !texelAlphaForm && !(srcAlphaBlend && zeroOnlyTest && !I.depthWrite);
    bool stepMask = false;
    if (testActive && texelAlphaForm) {
        if (srcAlphaBlend) { if (!zeroOnlyTest) ++stats.alphaTestFaint; }
        else if (zeroOnlyTest && fs == Factor::One && (fd == Factor::Zero || fd == Factor::One || fd == Factor::InvSrcAlpha) &&
                 !fogActive && (texFactorForm || texOnlyForm || texDiffuseForm)) stepMask = true;
        else ++stats.alphaTestIgnored;
    }
    // Geometry reaching outside the viewport is clipped on the CPU (see clipViewport).
    bool outsideViewport = false;
    if(preparedFacts)outsideViewport=in.geometryFacts.has(GeometryOutside);
    else for (u32 i = 0; i < in.count && !outsideViewport; ++i) {
        const float *p = in.vertices[i].position;
        outsideViewport = !(p[3] > 0) || std::fabs(p[0]) > p[3] || std::fabs(p[1]) > p[3];
    }
    // Depth through the alpha test's texels only (a depth-only pass after the colour passes).
    bool maskMode = in.depthWrite && in.depthTest && testActive && texelAlphaForm && in.depthMask != nullptr;
    if (maskMode && in.deferDepthMask && in.depthCompare == 7) {
        // Colour as usual without depth; the caller keeps the depth back (see Input::deferDepthMask).
        local.depthWrite = false; maskMode = false; maskDeferred = true;
    } else if (maskMode) { local.depthWrite = false; ++stats.maskedDepthDraws; }
    bool gpuColourClip=false;
    if(outsideViewport&&I.hardwareColourClip&&!I.depthWrite){
        bool front=preparedFacts?in.geometryFacts.has(GeometryFront):true;
        if(!preparedFacts)for(u32 i=0;i<in.count&&front;++i){const auto* p=in.vertices[i].position;
            front=p[3]>1e-6f&&std::isfinite(p[0])&&std::isfinite(p[1])&&std::isfinite(p[2])&&std::isfinite(p[3]);}
        if(front){gpuColourClip=true;outsideViewport=false;++stats.hardwareColourClippedDraws;}
    }
    // Single pass in the draw's own topology.
    if (!fogActive && !clipNeeded && !stepMask && !outsideViewport && !maskMode) {
        Term t{};
        if (untexturedForm) {
            geometryIsInput = true; vertexCount = in.count;
            emitSingle(I, 0, in.count, in.topology, t, true);
            stats.passes += u32(passes.size()); return true;
        }
        if (texFactorForm || texOnlyForm) {
            geometryIsInput = true; vertexCount = in.count;
            for (int c = 0; c < 4; ++c) t.m[c] = texOnlyForm ? 1.f : I.factor[c];
            if (I.textureOpaque) t.b[3] = t.m[3];
            emitSingle(I, 0, in.count, in.topology, t, false);
            stats.passes += u32(passes.size()); return true;
        }
        if (texDiffuseForm) {
            bool same = preparedFacts?in.geometryFacts.has(GeometryUniformDiffuse):true;
            if(!preparedFacts)for (u32 i = 1; i < in.count && same; ++i) same = touhou::colourbits::rgbaEqual(in.vertices[i].diffuse, in.vertices[0].diffuse);
            if (same) {
                geometryIsInput = true; vertexCount = in.count;
                for (int c = 0; c < 4; ++c) t.m[c] = in.vertices[0].diffuse[c];
                if (I.textureOpaque) t.b[3] = t.m[3];
                emitSingle(I, 0, in.count, in.topology, t, false);
                stats.passes += u32(passes.size()); return true;
            }
        }
    }
    // Plain forms without fog, alpha clip or masks: a sprite batch whose quads each have one
    // colour (runs of one TextureTint tint), possibly reaching outside the viewport (clipped
    // copy). No per-vertex evaluation; the general path below handles the rest.
    const bool plainForm = untexturedForm || texFactorForm || texOnlyForm || texDiffuseForm;
    if (plainForm && !fogActive && !clipNeeded && !stepMask && !maskMode) {
        const Vertex *tri = in.vertices;
        u32 count = in.count;
        if (outsideViewport || in.topology != Topology::Triangles) {
            expand(I);
            if (outsideViewport) clipViewport();
            tri = arrays[ArrayGeometry].data(); count = u32(arrays[ArrayGeometry].size());
        } else { geometryIsInput = true; count = (count / 3) * 3; }
        vertexCount = count;
        const u32 triangles = count / 3;
        stats.triangles += triangles;
        if (untexturedForm || !texDiffuseForm) {
            Term t{};
            if (!untexturedForm) { for (int c = 0; c < 4; ++c) t.m[c] = texOnlyForm ? 1.f : I.factor[c]; if (I.textureOpaque) t.b[3] = t.m[3]; }
            if (count) emitSingle(I, 0, count, Topology::Triangles, t, untexturedForm);
            stats.passes += u32(passes.size()); return true;
        }
        bool uniformAll = true;
        const bool preparedTriangles=preparedFacts&&geometryIsInput&&count==in.count&&!(count%3);
        if(preparedTriangles)uniformAll=in.geometryFacts.has(GeometryUniformTriangles);
        else for (u32 t = 0; t < triangles && uniformAll; ++t)
            uniformAll = touhou::colourbits::rgbaEqual(tri[t * 3].diffuse, tri[t * 3 + 1].diffuse) && touhou::colourbits::rgbaEqual(tri[t * 3].diffuse, tri[t * 3 + 2].diffuse);
        if (uniformAll) {
            u32 t = 0;
            while (t < triangles) {
                const u32 start = t;
                const float *color = tri[t * 3].diffuse;
                ++t;
                while (t < triangles && touhou::colourbits::rgbaEqual(tri[t * 3].diffuse, color)) ++t;
                Term term{};
                for (int c = 0; c < 4; ++c) term.m[c] = color[c];
                if (I.textureOpaque) term.b[3] = term.m[3];
                emitSingle(I, start * 3, (t - start) * 3, Topology::Triangles, term, false);
                ++stats.runs;
            }
            stats.passes += u32(passes.size()); return true;
        }
        // Some quad has several colours: the general path (from the input again).
        passes.clear(); geometryIsInput = false;
    }
    // General: triangle list, fog bands, per-vertex terms, alpha clip, then runs and groups.
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
    coarse.next(stats.buildGeometryUs);
#endif
    expand(I);
    if (maskMode) originals = arrays[ArrayGeometry];   // the mask follows the unsplit triangles (stable UVs: cached)
    if(gpuColourClip)cullViewportOnly();
    if (outsideViewport) clipViewport();
    if (fogActive) splitFog(I);
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
    coarse.next(stats.buildEvaluateUs);
#endif
    auto &geometry = arrays[ArrayGeometry];
    vertexCount = u32(geometry.size());
    terms.resize(vertexCount);
    u32 flags = 0;
    {
    PlanTimer evaluateTimer(stats.evaluateUs);
    if (plainForm) {
        // The recognised forms directly (texel x factor / texel / texel x diffuse / diffuse), then fog.
        for (u32 i = 0; i < vertexCount; ++i) {
            Term &t = terms[i];
            const float *D = geometry[i].diffuse;
            for (int c = 0; c < 4; ++c) {
                if (untexturedForm) { t.m[c] = 0; t.b[c] = D[c]; }
                else { t.m[c] = texFactorForm ? I.factor[c] : texOnlyForm ? 1.f : D[c]; t.b[c] = 0; }
            }
            if (!untexturedForm && I.textureOpaque) { t.b[3] = t.m[3]; t.m[3] = 0; }
            if (I.fog) {
                const float f = clamp01(geometry[i].fog[3]);
                for (int c = 0; c < 3; ++c) { t.m[c] *= f; t.b[c] = t.b[c] * f + I.fogColor[c] * (1 - f); }
            }
        }
    } else for (u32 i = 0; i < vertexCount; ++i) evaluate(I, geometry[i], terms[i], flags);
    }
    if (testActive && (clipNeeded || stepMask)) { alphaClip(I); vertexCount = u32(geometry.size()); }
    if (flags & FlagUnsupported) ++stats.unsupportedCombiner;
    const u32 triangles = vertexCount / 3;
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
    coarse.next(stats.buildClassifyUs);
#endif
    {
    PlanTimer classifyTimer(stats.classifyUs);
    // A Diffuse pass draws the combined value (fog included) of untextured triangles.
    for (u32 i = 0; i < vertexCount; ++i) for (int c = 0; c < 4; ++c) geometry[i].diffuse[c] = clamp01(terms[i].b[c]);
    stats.triangles += triangles;
    kinds.resize(triangles);
    for (u32 t = 0; t < triangles; ++t) {
        const Term *v = &terms[t * 3];
        bool untextured = true, uniform = true, noAdd = true;
        for (int k = 0; k < 3; ++k) for (int c = 0; c < 4; ++c) {
            if (!isZero(v[k].m[c])) untextured = false;
            if (v[k].m[c] != v[0].m[c]) uniform = false;
            if (c < 3 && !isZero(v[k].b[c])) noAdd = false;
        }
        // Opaque texel: the alpha is the vertex value b.a; uniform needs it equal too.
        if (I.textureOpaque) for (int k = 1; k < 3; ++k) if (v[k].b[3] != v[0].b[3]) uniform = false;
        if (!I.textureOpaque) for (int k = 0; k < 3; ++k) if (!isZero(v[k].b[3])) noAdd = false;
        kinds[t] = untextured ? 0 : stepMask ? 3 : (uniform && noAdd) ? 1 : 2;
    }
    }
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
    coarse.next(stats.buildEmitUs);
#endif
    if (!maskMode) emitRange(I, 0, triangles, stepMask);
    else {
        // Colour, then depth over the passing texels, per group of non-overlapping (original)
        // triangles: a later quad of the same draw is still hidden by an earlier one's depth.
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_PHASES) && TH08_MASK_PHASES
        MaskPhaseTimer phase(stats.maskGroupedPhaseUs,maskWorkClock,&stats.maskSourceVertices,&stats.maskGroupedSourceVertices);
#endif
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH && (!defined(TH08_MASK_POSITION_CACHE) || !TH08_MASK_POSITION_CACHE)
        if(maskWorker
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
           &&!in.gpuMaskTransform
#endif
        ){
            if(maskCache.size()>4096){maskCache.clear();maskPositionCacheBytes=0;}
            maskJobs.clear();maskRequests.clear();collectMaskJobs=true;
        }
#endif
        const u32 originalCount = u32(originals.size() / 3);
        std::vector<u32> firstPiece(originalCount + 1, triangles);   // first processed triangle of each original
        for (u32 t = triangles; t-- > 0;) firstPiece[source[t]] = t;
        for (u32 o = originalCount; o-- > 0;) if (firstPiece[o] == triangles || firstPiece[o] > firstPiece[o + 1]) firstPiece[o] = firstPiece[o + 1];
        auto emitGroupWithMask = [&](u32 f, u32 n) {
            // All pieces clipped away (or rejected by the alpha test): no colour or depth lands.
            if (firstPiece[f] == firstPiece[f + n]) return;
            emitRange(I, firstPiece[f], firstPiece[f + n], stepMask);
            // No later colour group of this draw can read the final group's
            // depth. The caller may retain that exact original subset until a
            // subsequent depth read/write, or discard under a covering clear.
            if(in.deferLastDepthGroup&&f+n==originalCount){
                maskDeferred=true;maskDeferredFirst=f;maskDeferredTriangles=n;return;
            }
            u32 maskFirst = 0, maskCount = 0;
            const int result = maskDepth(in, originals.data(), f, n, maskFirst, maskCount);
            if (result == 1) return;   // nothing passes the alpha test: no depth
            Pass p;
            p.program = Program::Uniform; p.mask = 0; p.depthWrite = true; p.texture = false;
            p.topology = Topology::Triangles; p.blend = Blend{};
            p.tint[0] = p.tint[1] = p.tint[2] = p.tint[3] = 0;
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH
            if(result==3){p.array=ArrayMask;maskRequests.back().pass=passes.size();passes.push_back(p);return;}
#endif
            if (result == 0 || result == 4) { p.array = ArrayMask; p.first = maskFirst; p.count = maskCount; }
            else { p.array = ArrayGeometry; p.first = firstPiece[f] * 3; p.count = (firstPiece[f + n] - firstPiece[f]) * 3; }   // no mask: the whole geometry, as before
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM
            p.gpuMaskCommands=result==4;
#endif
            if (p.count) passes.push_back(p);
        };
        // A draw cannot hide its own triangles when its depth test always passes, or passes on
        // equality and all its vertices lie at one depth (a batch of screen-space sprites):
        // colour for all, then one mask.
        bool selfHiding = in.depthCompare != 7;
        if (selfHiding && (in.depthCompare == 3 || in.depthCompare == 6 || in.depthCompare == 2) && !originals.empty()) {
            const float z0 = originals[0].position[2] / originals[0].position[3];
            selfHiding = false;
            for (const Vertex &v : originals) if (v.position[2] / v.position[3] != z0) { selfHiding = true; break; }
        }
        if (!selfHiding) emitGroupWithMask(0, originalCount);
        else groups(outerGrouping, originals.data(), 0, originalCount, emitGroupWithMask);
#if defined(TH08_MASK_WORKER) && TH08_MASK_WORKER && defined(TH08_MASK_DRAW_BATCH) && TH08_MASK_DRAW_BATCH
        if(collectMaskJobs)finishMaskRequests();
#endif
    }
#if defined(TH08_GPU_MASK_TRANSFORM) && TH08_GPU_MASK_TRANSFORM && defined(TH08_MASK_WORKER) && TH08_MASK_WORKER
    if(in.gpuMaskTransform&&maskWorker)finishGpuMaskCommands();
#endif
    stats.passes += u32(passes.size());
    if (drawFlags & FlagClamp) ++stats.clampApprox;
    return true;
}
}
