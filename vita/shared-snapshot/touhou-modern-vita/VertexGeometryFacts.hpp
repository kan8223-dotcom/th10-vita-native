#pragma once
#include <cstdint>
#include <cmath>
#include <cstring>
#include "ExactColourBits.hpp"
namespace touhou::vitaplan {
enum GeometryFact : std::uint32_t {
    GeometryValid=1,GeometryFogActive=2,GeometryOutside=4,GeometryFront=8,
    GeometryUniformDiffuse=16,GeometryUniformTriangles=32
};
struct GeometryFacts {
    std::uint32_t count=0,bits=0;
    bool validFor(std::uint32_t n)const{return count==n&&(bits&GeometryValid);}
    bool has(GeometryFact f)const{return (bits&f)!=0;}
};
// Collected in the existing final conversion loop. All predicates and raw
// colour comparisons are the old planner's ones; no vertex is modified.
struct GeometryFactsCollector {
    GeometryFacts facts;std::uint32_t index=0;float first[4]{},triangle[4]{};
    void reset(std::uint32_t n){facts={n,GeometryValid|GeometryFront|GeometryUniformDiffuse|GeometryUniformTriangles};index=0;}
    template<class Vertex>void add(const Vertex& v){
        auto& bits=facts.bits;const float* p=v.position;
        if(!(bits&GeometryFogActive)&&v.fog[3]<1)bits|=GeometryFogActive;
        if(!(bits&GeometryOutside)&&(!(p[3]>0)||std::fabs(p[0])>p[3]||std::fabs(p[1])>p[3]))bits|=GeometryOutside;
        if((bits&GeometryFront)&&!(p[3]>1e-6f&&std::isfinite(p[0])&&std::isfinite(p[1])&&std::isfinite(p[2])&&std::isfinite(p[3])))bits&=~GeometryFront;
        if(!index)std::memcpy(first,v.diffuse,16);
        else if((bits&GeometryUniformDiffuse)&&!touhou::colourbits::rgbaEqual(first,v.diffuse))bits&=~GeometryUniformDiffuse;
        if(bits&GeometryUniformTriangles){
            if(index%3==0)std::memcpy(triangle,v.diffuse,16);
            else if(!touhou::colourbits::rgbaEqual(triangle,v.diffuse))bits&=~GeometryUniformTriangles;
        }
        ++index;
    }
    GeometryFacts result()const{auto r=facts;if(index!=r.count)r.bits&=~GeometryValid;if(r.count%3)r.bits&=~GeometryUniformTriangles;return r;}
};
// Independent, old multi-scan reference for startup/host verification only.
template<class Vertex>GeometryFacts geometryFactsReference(const Vertex* v,std::uint32_t n){
    GeometryFacts r{n,GeometryValid};bool fog=false,outside=false,front=true,same=true,triangles=true;
    for(std::uint32_t i=0;i<n&&!fog;++i)fog=v[i].fog[3]<1;
    for(std::uint32_t i=0;i<n&&!outside;++i){const auto* p=v[i].position;outside=!(p[3]>0)||std::fabs(p[0])>p[3]||std::fabs(p[1])>p[3];}
    for(std::uint32_t i=0;i<n&&front;++i){const auto* p=v[i].position;front=p[3]>1e-6f&&std::isfinite(p[0])&&std::isfinite(p[1])&&std::isfinite(p[2])&&std::isfinite(p[3]);}
    for(std::uint32_t i=1;i<n&&same;++i)same=std::memcmp(v[i].diffuse,v[0].diffuse,16)==0;
    for(std::uint32_t i=0;i+2<n&&triangles;i+=3)triangles=std::memcmp(v[i].diffuse,v[i+1].diffuse,16)==0&&std::memcmp(v[i].diffuse,v[i+2].diffuse,16)==0;
    // Incomplete triangle tails never use the prepared triangle-uniform flag.
    if(n%3)triangles=false;
    if(fog)r.bits|=GeometryFogActive;if(outside)r.bits|=GeometryOutside;if(front)r.bits|=GeometryFront;
    if(same)r.bits|=GeometryUniformDiffuse;if(triangles)r.bits|=GeometryUniformTriangles;return r;
}
}
