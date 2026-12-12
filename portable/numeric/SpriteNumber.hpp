#pragma once
#include <cstdint>
#include <cmath>
#include <initializer_list>
namespace touhou::numeric {
// Only selected for 24-bit nearest-even geometry, with bounded operands.
// Separate f32 operations retain original rounding order (-ffp-contract=off).
// Other arithmetic modes and unusual scales use the original Extended path.
struct SpriteNumber {
    float value;
    SpriteNumber():value(0){}
    explicit SpriteNumber(float v):value(v){}
    static SpriteNumber from_double(double v){return SpriteNumber(float(v));}
    float to_float()const{return value;}
    double to_double()const{return value;}
    SpriteNumber operator-()const{return SpriteNumber(-value);}
    friend SpriteNumber operator+(SpriteNumber a,SpriteNumber b){return SpriteNumber(a.value+b.value);}
    friend SpriteNumber operator-(SpriteNumber a,SpriteNumber b){return SpriteNumber(a.value-b.value);}
    friend SpriteNumber operator*(SpriteNumber a,SpriteNumber b){return SpriteNumber(a.value*b.value);}
    friend SpriteNumber operator/(SpriteNumber a,SpriteNumber b){return SpriteNumber(a.value/b.value);}
#if TH10_FAST_EASING
    friend bool operator<(SpriteNumber a,SpriteNumber b){return a.value<b.value;}
#endif
};
// |v| is 0 or in [lo,hi], on the bits: for non-negative floats the bit patterns order as the values
// do, an infinity or NaN is above every finite bound, and one unsigned compare covers both ends.
// (The float form, a!=0&&!(a>=lo&&a<=hi), took three float compares a value; a float compare is
// far dearer than integer work on the ARM cores these ports run on.)
inline bool sprite_magnitude_in(float v,std::uint32_t lo_bits,std::uint32_t hi_bits){
    std::uint32_t b;__builtin_memcpy(&b,&v,4);b&=0x7fffffffu;
    return b==0||b-lo_bits<=hi_bits-lo_bits;
}
inline bool sprite_range(std::initializer_list<float> values){
    for(float v:values)if(!sprite_magnitude_in(v,0x35800000u,0x49800000u))return false;   // 2^-20, 2^20
    return true;
}
#if TH10_SPRITE_ROT_RANGE
// th10_port: the rotation's cos/sin need only |v| >= 2^-40 (not 2^-20; the upper
// bound stays 2^20, so this passes whenever sprite_range did). With the
// other operands in {0}u[2^-20,2^20]: half extents >= 2^-41, products with c/s
// >= 2^-81, so every nonzero result is a multiple of 2^-104 (>= 2^-125, the
// Extended fast path's floor) and zeros stay exact cancellations or zero
// factors. Cardinal angles (|cos(pi/2)| = 4.4e-8) no longer fall back.
inline bool sprite_rotation_range(float c,float s){
    return sprite_magnitude_in(c,0x2b800000u,0x49800000u)&&sprite_magnitude_in(s,0x2b800000u,0x49800000u);   // 2^-40, 2^20
}
#endif
}
