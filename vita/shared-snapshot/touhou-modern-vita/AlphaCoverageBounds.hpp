#pragma once
#include "VitaDrawPlan.hpp"
#include <algorithm>
#include <cmath>
namespace touhou::vitaplan {
// The original AlphaCoverage::opaque scan, collected while converted vertices
// are already hot. This is metadata only; it never changes any vertex byte.
struct AlphaCoverageBounds {
    float lo[2]={1e30f,1e30f},hi[2]={-1e30f,-1e30f};
    u32 count=0;bool valid=true;
    void reset(u32 n){*this=AlphaCoverageBounds{};count=n;}
    void add(const Vertex& v){
        if(!valid)return;
        if(!(v.position[3]>1e-6f)){valid=false;return;}
        for(unsigned k=0;k<2;++k){const float t=v.uv[k];
            if(!std::isfinite(t)){valid=false;return;}
            lo[k]=std::min(lo[k],t);hi[k]=std::max(hi[k],t);
        }
    }
};
}
