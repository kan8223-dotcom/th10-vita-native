#pragma once
// Conservative version of TH07's cellAlpha / opaqueTexels check. A summed
// area table makes a used atlas rectangle's "every texel alpha is 255" O(1).
// This is a proof of opacity, never an approximation or an alpha-test bypass.
#include "VitaDrawPlan.hpp"
#include "AlphaCoverageBounds.hpp"
#include <algorithm>
#include <cmath>
#include <vector>

namespace touhou::vitaplan {
class AlphaCoverage {
    u32 width=0,height=0,cols=0,rows=0;
    static constexpr u32 cell=4;
    std::vector<u32> prefix;
public:
    void build(const u8* rgba,u32 pitch,u32 w,u32 h){
        width=w;height=h;cols=(w+cell-1)/cell;rows=(h+cell-1)/cell;
        prefix.assign(size_t(cols+1)*(rows+1),0);
        for(u32 y=0;y<rows;++y)for(u32 x=0;x<cols;++x){
            bool mixed=false;
            for(u32 py=y*cell;py<std::min(h,(y+1)*cell)&&!mixed;++py)
                for(u32 px=x*cell;px<std::min(w,(x+1)*cell);++px)
                    if(rgba[size_t(py)*pitch+px*4+3]!=255){mixed=true;break;}
            const size_t at=size_t(y+1)*(cols+1)+x+1;
            prefix[at]=u32(mixed)+prefix[at-1]+prefix[at-(cols+1)]-prefix[at-(cols+2)];
        }
    }
    // build() from one alpha byte a texel (the same cells and sums).
    void buildAlpha(const u8* alpha,u32 pitch,u32 w,u32 h){
        width=w;height=h;cols=(w+cell-1)/cell;rows=(h+cell-1)/cell;
        prefix.assign(size_t(cols+1)*(rows+1),0);
        for(u32 y=0;y<rows;++y)for(u32 x=0;x<cols;++x){
            bool mixed=false;
            for(u32 py=y*cell;py<std::min(h,(y+1)*cell)&&!mixed;++py)
                for(u32 px=x*cell;px<std::min(w,(x+1)*cell);++px)
                    if(alpha[size_t(py)*pitch+px]!=255){mixed=true;break;}
            const size_t at=size_t(y+1)*(cols+1)+x+1;
            prefix[at]=u32(mixed)+prefix[at-1]+prefix[at-(cols+1)]-prefix[at-(cols+2)];
        }
    }
    bool allOpaque()const{return width&&height&&!prefix.empty()&&prefix.back()==0;}
    bool opaque(const Vertex* v,u32 count,int addressU,int addressV)const{
        if(!width||!height||!count)return false;
        if(allOpaque())return true;
        float lo[2]={1e30f,1e30f},hi[2]={-1e30f,-1e30f};
        for(u32 i=0;i<count;++i){
            if(!(v[i].position[3]>1e-6f))return false;
            for(int k=0;k<2;++k){const float t=v[i].uv[k];if(!std::isfinite(t))return false;
                lo[k]=std::min(lo[k],t);hi[k]=std::max(hi[k],t);}
        }
        return opaqueUVBounds(lo,hi,addressU,addressV);
    }
    bool opaque(const AlphaCoverageBounds& bounds,int addressU,int addressV)const{
        if(!width||!height||!bounds.count)return false;
        if(allOpaque())return true;
        return bounds.valid&&opaqueUVBounds(bounds.lo,bounds.hi,addressU,addressV);
    }
private:
    bool opaqueUVBounds(const float* lo,const float* hi,int addressU,int addressV)const{
        u32 first[2],last[2];const u32 extent[2]={width,height};const int address[2]={addressU,addressV};
        for(int k=0;k<2;++k){
            // Include both taps of bilinear filtering, regardless of the current
            // min/mag filter. For repeat/mirror across an edge, conservatively decline.
            float a=lo[k]*extent[k]-.5f,b=hi[k]*extent[k]-.5f+1.f;
            if(address[k]!=2&&(a<0||b>=extent[k]))return false;
            a=std::max(0.f,std::min(float(extent[k]-1),a));
            b=std::max(0.f,std::min(float(extent[k]-1),b));
            first[k]=u32(std::floor(a))/cell;last[k]=u32(std::floor(b))/cell+1;
        }
        const u32 stride=cols+1;
        const u32 sum=prefix[size_t(last[1])*stride+last[0]]+prefix[size_t(first[1])*stride+first[0]]-
                      prefix[size_t(first[1])*stride+last[0]]-prefix[size_t(last[1])*stride+first[0]];
        return sum==0;
    }
};
inline bool alphaCoverageBoundsSelftest(){
    AlphaCoverage coverage;std::vector<u8> rgba(16*16*4,255);
    for(unsigned i=3;i<rgba.size();i+=28)rgba[i]=0;
    coverage.build(rgba.data(),64,16,16);
    unsigned random=0x95ab273u;
    for(unsigned test=0;test<2000;++test){
        Vertex vertices[6]{};const unsigned count=test%7;
        AlphaCoverageBounds bounds;bounds.reset(count);
        for(unsigned i=0;i<count;++i){auto& v=vertices[i];v.position[3]=test%11?1.f:0.f;
            for(float& t:v.uv){random=random*1664525u+1013904223u;t=float(int(random%2001)-500)/1000;}
            bounds.add(v);
        }
        for(int u=0;u<3;++u)for(int v=0;v<3;++v)
            if(coverage.opaque(vertices,count,u,v)!=coverage.opaque(bounds,u,v))return false;
    }
    return true;
}
}
