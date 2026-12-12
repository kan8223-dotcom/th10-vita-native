#pragma once
// Reuse of TH07 Vita vita/ColourBits.hpp: exact bits, not float equality.
#include <cstdint>
#include <cstring>
namespace touhou::colourbits {
template<unsigned Words>inline bool equal(const void* a,const void* b){
    static_assert(Words==3||Words==4,"RGB or RGBA only");
    if(a==b)return true;
    std::uint32_t left[Words],right[Words],difference=0;
    std::memcpy(left,a,sizeof left);std::memcpy(right,b,sizeof right);
    for(unsigned i=0;i<Words;++i)difference|=left[i]^right[i];
    return difference==0;
}
inline bool rgbaEqual(const void* a,const void* b){
#if defined(TH08_COLOUR_WORD_COMPARE) && TH08_COLOUR_WORD_COMPARE
    return equal<4>(a,b);
#else
    return std::memcmp(a,b,16)==0;
#endif
}
inline bool selftest(){
    std::uint32_t random=0x78675601u;unsigned char a[20],b[20];
    for(unsigned test=0;test<20000;++test){
        for(unsigned i=0;i<20;++i){random=random*1664525u+1013904223u;a[i]=random>>24;b[i]=a[i];}
        const unsigned offset=test%4;if(test%3==0)b[offset+(random%16)]^=1;
        if(equal<4>(a+offset,b+offset)!=(std::memcmp(a+offset,b+offset,16)==0))return false;
    }
    return true;
}
}
