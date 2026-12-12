#pragma once
#include "VitaDrawPlan.hpp"
#include <cstring>
namespace touhou::vitaplan {
// maskDepth consumes ONLY evaluate().m[3]. Retain exactly that scalar expression
// and its negative-weight clamp; never approximate the colour pass itself.
inline bool maskAlphaWeight(const Input& in,const Vertex& v,float& result){
    for(float f:{v.diffuse[3],v.specular[3],in.factor[3]}){
        u32 bits;std::memcpy(&bits,&f,4);const u32 mag=bits&0x7fffffffu;
        if(mag>0x3f800000u||((bits>>31)&&mag))return false;
    }
    if(!in.texture||in.textureOpaque){result=0;return true;}
    const auto arg=[&](const Arg& a,float& m,float& b){
        m=a.source==1?1.f:0.f;
        b=a.source==1?0.f:a.source==2?in.factor[3]:a.source==3?v.specular[3]:v.diffuse[3];
        if(a.complement){m=-m;b=1-b;}
    };
    const auto& cb=in.alpha;float am,ab,bm,bb;arg(cb.first,am,ab);arg(cb.second,bm,bb);
    float m=0;
    switch(cb.op){
    case 1:m=am;break;case 2:m=bm;break;
    case 3:case 4:case 5:{const float scale=cb.op==3?1.f:cb.op==4?2.f:4.f;m=(am*bb+bm*ab)*scale;break;}
    case 6:case 7:case 8:case 9:{const float sign=cb.op==9?-1.f:1.f,scale=cb.op==8?2.f:1.f;m=(am+sign*bm)*scale;break;}
    case 10:m=am*(1-bb)+bm*(1-ab);break;
    case 11:case 13:case 15:{const float t=cb.op==13?in.factor[3]:v.diffuse[3];m=am*t+bm*(1-t);break;}
    case 12:m=ab-bb;break;case 14:m=am-bb;break;
    default:break;
    }
    result=m < -1e-6f?0:m;return true;
}
}
