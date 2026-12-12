#pragma once
// Game draw -> vitaplan::Input (header only; used by ModernRenderer.cpp on the
// Vita and by hostref/RefRenderer.cpp on the PC, so both see the same vertices).
// The vertex conversion is the previous ModernRenderer::draw one: clip space with
// the D3D half-pixel offset, 0 <= z <= w, unclamped fog factor in fog[3].
#include "VitaDrawPlan.hpp"
#include "GraphicsState.hpp"
#include "PipelineBlend.hpp"
#include "StrictVecMath.hpp"
#include "AlphaCoverageBounds.hpp"
#include <array>
#include <cmath>
#include <cstring>
#include <vector>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace touhou::vitaplan {
inline void unpackColor(std::uint32_t c, float *v) {
    static const std::array<float,256> normalized=[] {
        std::array<float,256> values{};
        for(unsigned i=0;i<values.size();++i)values[i]=float(i)/255;
        return values;
    }();
    v[0] = normalized[(c >> 16) & 255]; v[1] = normalized[(c >> 8) & 255]; v[2] = normalized[c & 255]; v[3] = normalized[c >> 24];
}
inline void rowTransform(const float *v, const float *m, float *out) {
    for (unsigned j = 0; j < 4; ++j) out[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
}
// Texture formats whose texel alpha is always 1 (also render targets of these formats on the Vita).
inline bool formatOpaque(touhou::graphics::PixelFormat f) {
    using touhou::graphics::PixelFormat;
    return f == PixelFormat::Bgr8 || f == PixelFormat::Bgrx8 || f == PixelFormat::Rgb565 || f == PixelFormat::Xrgb1555 || f == PixelFormat::Luminance8;
}
// State: touhou::sdl::State (pipeline, matrix[4], viewport, layout).
struct VertexInputWorkspace {
    std::vector<std::array<float,4>> world,eye;
    bool collectCoverage=false;
    AlphaCoverageBounds coverage;
    bool collectGeometry=false;
    GeometryFactsCollector geometry;
};
template<bool WordAligned,class State,class Output>
bool convertVerticesImpl(const State &s, touhou::graphics::Topology topology, std::uint32_t primitives, const void *data, std::uint32_t stride,
                     const void *indices, bool index16, Output &out, Topology &outTopology,std::uint32_t* activeCount=nullptr,VertexInputWorkspace* workspace=nullptr) {
    using touhou::graphics::Topology;
    using touhou::graphics::VertexAttributes;
    using touhou::graphics::FogMode;
    const auto &p = s.pipeline; const auto &l = s.layout;
    if (stride < (l.screen ? 16u : 12u) || (l.diffuse != VertexAttributes::absent && l.diffuse + 4 > stride) ||
        (l.specular != VertexAttributes::absent && l.specular + 4 > stride) || (l.uv != VertexAttributes::absent && l.uv + 8 > stride)) return false;
    const std::uint32_t sourceCount = touhou::graphics::vertex_count(topology, primitives);
    const std::uint32_t count = topology == Topology::LineStrip ? primitives * 2 : sourceCount;
    // Every attribute is overwritten below. Native callers can keep a high-
    // water pool and use its active prefix; PC callers keep size()==count.
    if(activeCount){*activeCount=count;if(out.size()<count)out.resize(count);}else out.resize(count);
#if defined(TH08_COVERAGE_BOUNDS) && TH08_COVERAGE_BOUNDS
    const bool collectCoverage=workspace&&workspace->collectCoverage;
    if(collectCoverage)workspace->coverage.reset(count);
#endif
#if defined(TH08_VERTEX_FACTS) && TH08_VERTEX_FACTS
    const bool collectGeometry=workspace&&workspace->collectGeometry;
    if(collectGeometry)workspace->geometry.reset(count);
#endif
    const float width = float(s.viewport.width ? s.viewport.width : 1u), height = float(s.viewport.height ? s.viewport.height : 1u);
    float fogColor[4];unpackColor(p.fogColor,fogColor);
#if defined(TOUHOU_PLAN_LAZY_MATRICES) && TOUHOU_PLAN_LAZY_MATRICES
    const touhou::strictvec::MatrixKernel worldKernel(s.matrix[0].data(),!l.screen),viewKernel(s.matrix[1].data(),!l.screen),
        projectionKernel(s.matrix[2].data(),!l.screen),textureKernel(s.matrix[3].data(),!l.screen&&p.textureTransform);
#else
    const touhou::strictvec::MatrixKernel worldKernel(s.matrix[0].data()),viewKernel(s.matrix[1].data()),projectionKernel(s.matrix[2].data()),textureKernel(s.matrix[3].data());
#endif
    auto setFog=[&](Vertex& o,const float* eye){
        if(p.fog){
            const float distance=p.rangeFog?std::sqrt(eye[0]*eye[0]+eye[1]*eye[1]+eye[2]*eye[2]):std::fabs(eye[2]);
            if(p.fogMode==FogMode::Exponential)o.fog[3]=std::exp(-p.fogDensity*distance);
            else if(p.fogMode==FogMode::ExponentialSquared){const float d=p.fogDensity*distance;o.fog[3]=std::exp(-d*d);}
            else o.fog[3]=(p.fogFar-distance)/(p.fogFar-p.fogNear);
        }
    };
    // Sprites repeat one colour over a quad (and often over a batch): the last unpacked colour is kept.
    // An absent specular is opaque white for every vertex.
    std::uint32_t keptDiffuse=0;float keptColor[4];bool kept=false;
    const float white[4]={1,1,1,1};const bool hasSpecular=l.specular!=VertexAttributes::absent;
    // The modelview and projection products are applied as the shader does: world, view, projection.
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t index = topology == Topology::LineStrip ? (i + 1) / 2 : i;
        if (indices) {
            if (index16) { std::uint16_t n; std::memcpy(&n, static_cast<const std::uint8_t *>(indices) + index * 2, 2); index = n; }
            else { std::uint32_t n; std::memcpy(&n, static_cast<const std::uint8_t *>(indices) + index * 4, 4); index = n; }
        }
        const auto *source = static_cast<const std::uint8_t *>(data) + std::size_t(index) * stride;
        if constexpr(WordAligned)source=static_cast<const std::uint8_t*>(__builtin_assume_aligned(source,4));
        Vertex &o = out[i];
        float point[4] = {0, 0, 0, 1};
        std::memcpy(point, source, 12);
        std::uint32_t diffuse = 0xffffffffu, specular = 0xffffffffu;
        if (l.diffuse != VertexAttributes::absent) {
            const void* p=source+l.diffuse;if constexpr(WordAligned)p=__builtin_assume_aligned(p,4);std::memcpy(&diffuse,p,4);
        }
        if (l.specular != VertexAttributes::absent) {
            const void* p=source+l.specular;if constexpr(WordAligned)p=__builtin_assume_aligned(p,4);std::memcpy(&specular,p,4);
        }
        if(!kept||diffuse!=keptDiffuse){unpackColor(diffuse,keptColor);keptDiffuse=diffuse;kept=true;}
        std::memcpy(o.diffuse,keptColor,sizeof keptColor);
        if(hasSpecular)unpackColor(specular,o.specular);else std::memcpy(o.specular,white,sizeof white);
        std::memcpy(o.fog,fogColor,3*sizeof(float)); o.fog[3] = 1;
        if (l.screen) {
            float rhw; std::memcpy(&rhw, source + 12, 4);
            const float w = (rhw == 1.0f || rhw == 0) ? 1.0f : 1 / rhw;   // 1/1 is 1: no divide for the usual sprite vertex
            o.position[0] = (2 * (point[0] - float(s.viewport.x) + .5f) / width - 1) * w;
            o.position[1] = (1 - 2 * (point[1] - float(s.viewport.y) + .5f) / height) * w;
            o.position[2] = point[2] * w; o.position[3] = w;
            if (p.fog) o.fog[3] = o.specular[3];
        } else if(workspace){
            std::memcpy(o.position,point,sizeof point);
        } else {
            float world[4], eye[4];
            worldKernel.apply(point,world);viewKernel.apply(world,eye);projectionKernel.apply(eye,o.position);
            o.position[0] += o.position[3] / width; o.position[1] -= o.position[3] / height;
            setFog(o,eye);
        }
        o.uv[0] = o.uv[1] = 0;
        if (l.uv != VertexAttributes::absent) {
            const void* p=source+l.uv;if constexpr(WordAligned)p=__builtin_assume_aligned(p,4);std::memcpy(o.uv,p,8);
        }
        if (!l.screen && p.textureTransform) {
            const float uv[] = {o.uv[0], o.uv[1], 1, 0}; float mapped[4];
            textureKernel.apply(uv,mapped); o.uv[0] = mapped[0]; o.uv[1] = mapped[1];
        }
#if defined(TH08_COVERAGE_BOUNDS) && TH08_COVERAGE_BOUNDS
        if(collectCoverage&&l.screen)workspace->coverage.add(o);
#endif
#if defined(TH08_VERTEX_FACTS) && TH08_VERTEX_FACTS
        if(collectGeometry&&l.screen)workspace->geometry.add(o);
#endif
    }
    if(workspace&&!l.screen){
        if(workspace->world.size()<count)workspace->world.resize(count);
        if(workspace->eye.size()<count)workspace->eye.resize(count);
        worldKernel.applyMany(out.data(),workspace->world.data(),count);
        viewKernel.applyMany(workspace->world.data(),workspace->eye.data(),count);
        projectionKernel.applyMany(workspace->eye.data(),out.data(),count);
        for(std::uint32_t i=0;i<count;++i){
            auto& o=out[i];o.position[0]+=o.position[3]/width;o.position[1]-=o.position[3]/height;
            setFog(o,workspace->eye[i].data());
#if defined(TH08_COVERAGE_BOUNDS) && TH08_COVERAGE_BOUNDS
            if(collectCoverage)workspace->coverage.add(o);
#endif
#if defined(TH08_VERTEX_FACTS) && TH08_VERTEX_FACTS
            if(collectGeometry)workspace->geometry.add(o);
#endif
        }
    }
    static const vitaplan::Topology map[] = {vitaplan::Topology::Points, vitaplan::Topology::Lines, vitaplan::Topology::Lines,
                                             vitaplan::Topology::Triangles, vitaplan::Topology::Strip, vitaplan::Topology::Fan};
    outTopology = map[unsigned(topology) < 6 ? unsigned(topology) : 3];
    return true;
}
// ---- Sprites: screen-space triangle lists without indices, straight to GPU staging ----
// The record of ModernGxmRenderer's Layout::ColourUV (position, colour, uv: 40 bytes). The values are
// the ones convertVerticesImpl gives for these attributes; specular and fog are not written (the
// caller uses this path only for fragment programs that read neither).
struct SpriteVertex {float position[4],colour[4],uv[2];};
struct SpriteFacts {
    AlphaCoverageBounds coverage;   // AlphaCoverageBounds::add over the written vertices
    bool outside=false;             // Planner::buildFragmentGeometry's test: some vertex is outside the viewport
    float firstAlpha=1;bool alphaConstant=true;   // fragment::describe's reading of the diffuse alphas
};
// A list made of sprite quads: every six vertices are q0 q1 q2 q1 q2 q3 (words equal). data and stride are word aligned.
inline bool spriteListIsQuads(const void* data,std::uint32_t stride,std::uint32_t count){
    if(!count||count%6u)return false;
    const std::uint32_t words=stride/4u;
    const auto* q=static_cast<const std::uint32_t*>(__builtin_assume_aligned(data,4));
    for(std::uint32_t i=0;i<count;i+=6,q+=words*6u)
        for(std::uint32_t w=0;w<words;++w)if(q[words+w]!=q[words*3u+w]||q[words*2u+w]!=q[words*4u+w])return false;
    return true;
}
// Writes count vertices (quads: q0 q1 q2 q3 of each six) and returns how many. `out` may be write-only
// staging memory: nothing is read back from it. data, stride and the attribute offsets are word aligned.
template<class State>
std::uint32_t convertSprites(const State& s,const void* data,std::uint32_t stride,std::uint32_t count,bool quads,SpriteVertex* out,SpriteFacts& facts){
    using touhou::graphics::VertexAttributes;
    const auto& l=s.layout;
    const float width=float(s.viewport.width?s.viewport.width:1u),height=float(s.viewport.height?s.viewport.height:1u),left=float(s.viewport.x),top=float(s.viewport.y);
    const bool hasDiffuse=l.diffuse!=VertexAttributes::absent,hasUv=l.uv!=VertexAttributes::absent;
    const std::uint32_t diffuseAt=hasDiffuse?l.diffuse/4u:0,uvAt=hasUv?l.uv/4u:0,words=stride/4u;
    std::uint32_t keptDiffuse=0xffffffffu,firstDiffuse=0xffffffffu;float colour[4]={1,1,1,1};
    float lo0=1e30f,lo1=1e30f,hi0=-1e30f,hi1=-1e30f;bool valid=true,outside=false,alphaConstant=true;
    const auto finite=[](float v){std::uint32_t b;std::memcpy(&b,&v,4);return (b&0x7f800000u)!=0x7f800000u;};
    const auto* source=static_cast<const std::uint32_t*>(__builtin_assume_aligned(data,4));
    // Staging memory is uncached: single stores into it cost about 45 ns each (measured), a block
    // copy about 1.3 ns a byte. The vertices are built in a small cached block and copied out.
    constexpr std::uint32_t blockSize=96;SpriteVertex block[blockSize];std::uint32_t held=0;
#if defined(__ARM_NEON)
    float32x2_t uvLow=vdup_n_f32(1e30f),uvHigh=vdup_n_f32(-1e30f),reach=vdup_n_f32(0);   // of the rhw-1 vertices: uv bounds, largest |x| and |y|
#endif
    std::uint32_t written=0;
    for(std::uint32_t i=0;i<count;++i,source+=words){
        // The source was written by the game thread on another core: ask for it ahead.
        __builtin_prefetch(reinterpret_cast<const char*>(source)+320);
        if(quads){const std::uint32_t k=i%6u;if(k==3||k==4)continue;}
        float xyzw[4];std::memcpy(xyzw,source,16);
        if(hasDiffuse){const std::uint32_t c=source[diffuseAt];if(c!=keptDiffuse){unpackColor(c,colour);keptDiffuse=c;}
            if(!written)firstDiffuse=c;else if((c^firstDiffuse)>>24)alphaConstant=false;}
        float uv[2]={0,0};if(hasUv)std::memcpy(uv,source+uvAt,8);
        if(held==blockSize){std::memcpy(out+(written-held),block,sizeof block);held=0;}
        auto& o=block[held++];++written;
        o.colour[0]=colour[0];o.colour[1]=colour[1];o.colour[2]=colour[2];o.colour[3]=colour[3];o.uv[0]=uv[0];o.uv[1]=uv[1];
#if defined(__ARM_NEON)
        // The usual sprite vertex has rhw 1 (so w is 1) and finite uv. A float compare costs far more
        // than the arithmetic on this core, so for those the bounds and the viewport test are kept
        // as NEON minima and maxima (no flags) and read once after the loop.
        {std::uint32_t rhwBits,u0,u1;std::memcpy(&rhwBits,xyzw+3,4);std::memcpy(&u0,uv,4);std::memcpy(&u1,uv+1,4);
            if(rhwBits==0x3f800000u&&(u0&0x7f800000u)!=0x7f800000u&&(u1&0x7f800000u)!=0x7f800000u){
                const float px=2*(xyzw[0]-left+.5f)/width-1,py=1-2*(xyzw[1]-top+.5f)/height;
                o.position[0]=px;o.position[1]=py;o.position[2]=xyzw[2];o.position[3]=1.0f;
                const float32x2_t t=vld1_f32(uv);uvLow=vmin_f32(uvLow,t);uvHigh=vmax_f32(uvHigh,t);
                reach=vmax_f32(reach,vabs_f32(vld1_f32(o.position)));
                continue;
            }
        }
#endif
        const float rhw=xyzw[3],w=(rhw==1.0f||rhw==0)?1.0f:1/rhw;
        const float px=(2*(xyzw[0]-left+.5f)/width-1)*w,py=(1-2*(xyzw[1]-top+.5f)/height)*w,pz=xyzw[2]*w;
        o.position[0]=px;o.position[1]=py;o.position[2]=pz;o.position[3]=w;
        if(valid){
            if(!(w>1e-6f)||!finite(uv[0])||!finite(uv[1]))valid=false;   // bounds of an invalid set are never read
            else{lo0=std::min(lo0,uv[0]);hi0=std::max(hi0,uv[0]);lo1=std::min(lo1,uv[1]);hi1=std::max(hi1,uv[1]);}
        }
        outside=outside||!(w>0)||std::fabs(px)>w||std::fabs(py)>w;
    }
    if(held)std::memcpy(out+(written-held),block,std::size_t(held)*sizeof(SpriteVertex));
#if defined(__ARM_NEON)
    // Fold in the rhw-1 vertices: they are valid for the bounds (w is 1, uv finite), and outside when |x| or |y| is over w.
    {float a[2],b[2],r[2];vst1_f32(a,uvLow);vst1_f32(b,uvHigh);vst1_f32(r,reach);
        lo0=std::min(lo0,a[0]);lo1=std::min(lo1,a[1]);hi0=std::max(hi0,b[0]);hi1=std::max(hi1,b[1]);
        outside=outside||r[0]>1.0f||r[1]>1.0f;}
#endif
    facts.coverage.reset(written);facts.coverage.lo[0]=lo0;facts.coverage.lo[1]=lo1;facts.coverage.hi[0]=hi0;facts.coverage.hi[1]=hi1;facts.coverage.valid=valid;
    facts.outside=outside;facts.alphaConstant=alphaConstant;
    {float first[4]={1,1,1,1};if(hasDiffuse&&written)unpackColor(firstDiffuse,first);facts.firstAlpha=first[3];}
    return written;
}
template<class State,class Output>
bool convertVertices(const State& s,touhou::graphics::Topology topology,std::uint32_t primitives,const void* data,std::uint32_t stride,
                     const void* indices,bool index16,Output& out,Topology& outTopology,std::uint32_t* activeCount=nullptr,VertexInputWorkspace* workspace=nullptr){
    const auto alignedOffset=[](std::uint32_t offset){return offset==touhou::graphics::VertexAttributes::absent||!(offset&3);};
    const bool aligned=!(reinterpret_cast<std::uintptr_t>(data)&3)&&!(stride&3)&&alignedOffset(s.layout.diffuse)&&alignedOffset(s.layout.specular)&&alignedOffset(s.layout.uv);
    return aligned?convertVerticesImpl<true>(s,topology,primitives,data,stride,indices,index16,out,outTopology,activeCount,workspace):
                   convertVerticesImpl<false>(s,topology,primitives,data,stride,indices,index16,out,outTopology,activeCount,workspace);
}
template<class State>
void describeDraw(const State &s, bool texture, bool textureOpaque, bool depthAttached, bool targetOpaque, Input &in) {
    const auto &p = s.pipeline;
    auto arg = [](const touhou::graphics::Argument &a) { Arg r; r.source = std::uint8_t(a.source); r.complement = a.complement; r.alphaOnly = a.alphaOnly; return r; };
    in.texture = texture; in.textureOpaque = texture && textureOpaque;
    in.color.op = std::uint8_t(p.color.operation); in.color.first = arg(p.color.first); in.color.second = arg(p.color.second);
    in.alpha.op = std::uint8_t(p.alpha.operation); in.alpha.first = arg(p.alpha.first); in.alpha.second = arg(p.alpha.second);
    unpackColor(p.textureFactor, in.factor);
    in.fog = p.fog;
    float fog[4]; unpackColor(p.fogColor, fog); in.fogColor[0] = fog[0]; in.fogColor[1] = fog[1]; in.fogColor[2] = fog[2];
    const auto b = touhou::sdl::blend_selection(p);
    in.blend.enable = p.blend;
    in.blend.src = Factor(b.source); in.blend.dst = Factor(b.destination); in.blend.eq = Equation(b.equation);
    in.blend.srcA = Factor(b.alphaSource); in.blend.dstA = Factor(b.alphaDestination); in.blend.eqA = Equation(b.alphaEquation);
    in.mask = std::uint8_t(p.colorMask & 15);
    in.alphaTest = p.alphaTest; in.alphaCompare = std::uint8_t(p.alphaCompare); in.alphaRef = p.alphaReference;
    // D3D and GL write depth only while the depth test is enabled.
    in.depthTest = p.depthTest && depthAttached;
    in.depthCompare = in.depthTest ? std::uint8_t(p.depthCompare) : std::uint8_t(7);
    in.depthWrite = p.depthTest && p.depthWrite && depthAttached;
    in.targetOpaque = targetOpaque;
}
}
