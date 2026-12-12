#pragma once
// Specialised fragment path (TH08; TH10 since 2026-12). Unsupported state must retain the old
// planner; never silently turn an unrecognised combiner into MODULATE.
// TH08: alpha rounded to 8 bits, then >= 4 (three programs). TH10: alpha*255 >= 1 unrounded, as its
// portable Shaders.hpp (the game configures reference 1 once), and a fourth program for
// texture * diffuse with fog.
#include "VitaDrawPlan.hpp"
#include <cstring>
#include <cmath>

namespace touhou::fragment {
// TextureDiffuseBlend (TH10): TextureDiffuseA4 without the discard, for blended draws that write no depth.
enum class Kind : unsigned char { Unsupported, DiffuseA4, TextureDiffuseA4, TextureFactorFogA4, TextureDiffuseFog, TextureDiffuseBlend, DiffuseBlend, TextureFactorFogBlend, TextureDiffuseFogBlend };
#if defined(TH10_VITA)
constexpr unsigned kinds=8,alphaReference=1;
#else
constexpr unsigned kinds=3,alphaReference=4;
#endif
struct State {
    Kind kind=Kind::Unsupported;
    float factor[4]={1,1,1,1};
};
inline bool plain(const vitaplan::Arg& a,unsigned source){
    return a.source==source&&!a.complement&&!a.alphaOnly;
}
inline bool select(const vitaplan::Combiner& c,unsigned source){
    return (c.op==1&&plain(c.first,source))||(c.op==2&&plain(c.second,source));
}
inline bool multiply(const vitaplan::Combiner& c,unsigned source){
    return c.op==3&&((plain(c.first,1)&&plain(c.second,source))||
                     (plain(c.first,source)&&plain(c.second,1)));
}
inline State describe(const vitaplan::Input& in){
    State out;
    // These are the three complete states in the saved 391 heavy-4A and 844
    // multi-scene draws. Compile the alpha predicate, not a branching generic
    // interpreter. TH08's 8-bit alpha rounding is in the fragment programs.
    if(!in.alphaTest||in.alphaCompare!=6||in.alphaRef!=alphaReference)return out;
    const bool diffuse=!in.texture||
        ((in.color.op==0||select(in.color,0))&&(in.alpha.op==0||select(in.alpha,0)));
    if(diffuse&&!in.fog){
        // Keep a genuinely constant alpha out of the interpolator. Varying
        // alpha still uses the actual per-fragment interpolated value.
        if(!in.vertices||!in.count||!std::isfinite(in.vertices[0].diffuse[3]))return out;
        out.kind=Kind::DiffuseA4;
    }
    else if(in.texture&&!in.fog&&multiply(in.color,0)&&multiply(in.alpha,0)){
        out.kind=Kind::TextureDiffuseA4;
        // A fragment the test drops has alpha below 1/255. Blended by source alpha into a target
        // (over or additive) without a depth write it changes nothing visible, so the test is left
        // out: on the tile renderer a fragment that may discard costs far more than a translucent one
        // (measured: the sprites of a boss fight held the GPU 13-27 ms a frame).
    }
    else if(in.texture&&in.fog&&multiply(in.color,2)&&multiply(in.alpha,2))
        out.kind=Kind::TextureFactorFogA4;
    else if(kinds>=4&&in.texture&&in.fog&&multiply(in.color,0)&&multiply(in.alpha,0))
        out.kind=Kind::TextureDiffuseFog;
    std::memcpy(out.factor,in.factor,sizeof out.factor);
    // A fragment the alpha test drops has alpha below 1/255. Blended by source alpha into the
    // target (over or additive) without a depth write it changes nothing visible, so such draws
    // take the same program without the discard: on the tile renderer a fragment that may discard
    // costs far more than a translucent one (measured 2026-12-11: the sprites of a boss fight held
    // the GPU 13-27 ms a frame; pictures differ by one level in a few hundred pixels).
    if(kinds>=8&&in.blend.enable&&!in.depthWrite&&in.blend.eq==vitaplan::Equation::Add&&in.blend.src==vitaplan::Factor::SrcAlpha&&
       (in.blend.dst==vitaplan::Factor::InvSrcAlpha||in.blend.dst==vitaplan::Factor::One)){
        if(out.kind==Kind::TextureDiffuseA4)out.kind=Kind::TextureDiffuseBlend;
        else if(out.kind==Kind::TextureFactorFogA4)out.kind=Kind::TextureFactorFogBlend;
        else if(out.kind==Kind::TextureDiffuseFog)out.kind=Kind::TextureDiffuseFogBlend;
        else if(out.kind==Kind::DiffuseA4&&in.vertices&&in.count&&std::isfinite(in.vertices[0].diffuse[3]))out.kind=Kind::DiffuseBlend;
    }
    if(out.kind==Kind::DiffuseA4){
        out.factor[0]=in.vertices[0].diffuse[3];out.factor[1]=1;
        for(unsigned i=1;i<in.count;++i)
            if(std::memcmp(in.vertices[0].diffuse+3,in.vertices[i].diffuse+3,4)){out.factor[1]=0;break;}
    }
    return out;
}
inline const char* filename(Kind k){
#if defined(TH10_VITA)
    switch(k){
    case Kind::DiffuseA4:return "th10_diffuse_a1_f.gxp";
    case Kind::TextureDiffuseA4:return "th10_texture_a1_f.gxp";
    case Kind::TextureFactorFogA4:return "th10_fog_a1_f.gxp";
    case Kind::TextureDiffuseFog:return "th10_texfog_a1_f.gxp";
    case Kind::TextureDiffuseBlend:return "th10_texture_blend_f.gxp";
    case Kind::DiffuseBlend:return "th10_diffuse_blend_f.gxp";
    case Kind::TextureFactorFogBlend:return "th10_fog_blend_f.gxp";
    case Kind::TextureDiffuseFogBlend:return "th10_texfog_blend_f.gxp";
    default:return nullptr;
    }
#endif
    switch(k){
    case Kind::DiffuseA4:return "th08_diffuse_a4_f.gxp";
    case Kind::TextureDiffuseA4:return "th08_texture_a4_f.gxp";
    case Kind::TextureFactorFogA4:return "th08_fog_a4_f.gxp";
    default:return nullptr;
    }
}
}
