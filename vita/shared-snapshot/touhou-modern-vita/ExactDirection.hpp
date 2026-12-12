#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
namespace touhou::exactdirection {
// Exact shortcuts, not a reciprocal approximation: finite positive x/x is
// exactly 1, and +/-0 divided by finite positive x keeps the zero's sign.
inline float divide(float value,float maximum){
    if(std::isfinite(maximum)&&maximum>0){
        if(value==maximum)return 1.0f;
        std::uint32_t bits;std::memcpy(&bits,&value,sizeof bits);
        if((bits&0x7fffffffu)==0)return value;
    }
    return value/maximum;
}
class Cache {
public:
    bool get(const float* rgb,float maximum,float* output){
        std::uint32_t key[4];std::memcpy(key,rgb,12);std::memcpy(key+3,&maximum,4);
        const bool hit=valid&&key[0]==last[0]&&key[1]==last[1]&&key[2]==last[2]&&key[3]==last[3];
        if(!hit){
            for(unsigned c=0;c<3;++c)direction[c]=divide(rgb[c],maximum);
            std::memcpy(last,key,sizeof key);valid=true;
        }
        std::memcpy(output,direction,sizeof direction);return hit;
    }
private:
    bool valid=false;
    std::uint32_t last[4]{};
    float direction[3]{};
};
}
