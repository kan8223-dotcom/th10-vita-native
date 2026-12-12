#pragma once
#include "GraphicsState.hpp"
#include <cstdint>
namespace touhou::sdl::vita_pixel {
using u8=std::uint8_t;using u16=std::uint16_t;using u32=std::uint32_t;
using touhou::graphics::PixelFormat;
inline u32 bpp(PixelFormat f){
#if defined(TH15_VITA)
    if(f==PixelFormat::Argb8332)return 2;
#endif
    switch(f){case PixelFormat::Bgr8:return 3;case PixelFormat::Alpha8:case PixelFormat::Luminance8:return 1;
    case PixelFormat::Rgb565:case PixelFormat::Xrgb1555:case PixelFormat::Argb1555:case PixelFormat::Argb4444:case PixelFormat::LuminanceAlpha8:case PixelFormat::Depth16:return 2;default:return 4;}
}
inline u32 decode(const u8* p,PixelFormat f){
    if(f==PixelFormat::Bgra8||f==PixelFormat::Bgrx8||f==PixelFormat::Bgr8)return ((f==PixelFormat::Bgra8?u32(p[3]):255u)<<24)|(u32(p[2])<<16)|(u32(p[1])<<8)|p[0];
    if(f==PixelFormat::Alpha8)return (u32(p[0])<<24)|0xffffff;
    if(f==PixelFormat::Luminance8||f==PixelFormat::LuminanceAlpha8)return ((f==PixelFormat::LuminanceAlpha8?u32(p[1]):255u)<<24)|(u32(p[0])*0x010101);
    const u32 n=p[0]|(u32(p[1])<<8);u32 r,g,b,a=255;
    if(f==PixelFormat::Argb4444){a=(n>>12)*17;r=((n>>8)&15)*17;g=((n>>4)&15)*17;b=(n&15)*17;}
#if defined(TH15_VITA)
    else if(f==PixelFormat::Argb8332){a=n>>8;r=(((n>>5)&7)*255+3)/7;g=(((n>>2)&7)*255+3)/7;b=(n&3)*85;}
#endif
    else {b=((n&31)*255+15)/31;if(f==PixelFormat::Rgb565){g=(((n>>5)&63)*255+31)/63;r=((n>>11)*255+15)/31;}else{g=(((n>>5)&31)*255+15)/31;r=(((n>>10)&31)*255+15)/31;if(f==PixelFormat::Argb1555)a=n&0x8000?255:0;}}
    return (a<<24)|(r<<16)|(g<<8)|b;
}
inline void encode(u8* p,PixelFormat f,u32 c){const u32 a=c>>24,r=(c>>16)&255,g=(c>>8)&255,b=c&255;
    if(f==PixelFormat::Bgra8||f==PixelFormat::Bgrx8||f==PixelFormat::Bgr8){p[0]=b;p[1]=g;p[2]=r;if(f!=PixelFormat::Bgr8)p[3]=f==PixelFormat::Bgrx8?255:a;}
    else if(f==PixelFormat::Alpha8)p[0]=a;
    else if(f==PixelFormat::Luminance8||f==PixelFormat::LuminanceAlpha8){p[0]=r;if(f==PixelFormat::LuminanceAlpha8)p[1]=a;}
    else {const u16 n=
#if defined(TH15_VITA)
        f==PixelFormat::Argb8332?(a<<8)|(((r*7+127)/255)<<5)|(((g*7+127)/255)<<2)|((b*3+127)/255):
#endif
        f==PixelFormat::Argb4444?(a>>4)<<12|(r>>4)<<8|(g>>4)<<4|(b>>4):f==PixelFormat::Rgb565?(r>>3)<<11|(g>>2)<<5|(b>>3):(f==PixelFormat::Argb1555&&a>=128?0x8000:0)|(r>>3)<<10|(g>>3)<<5|(b>>3);p[0]=n;p[1]=n>>8;}
}
}

