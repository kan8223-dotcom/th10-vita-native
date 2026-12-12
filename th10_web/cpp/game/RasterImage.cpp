#include <vector>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include "RasterImage.hpp"
namespace th10 {
// 0x436ca0 always writes the atlas as A4R4G4B4, including its padding.
void RasterImage::fill_text_background(u32 color) noexcept {
    const u16 pixel=((color>>12)&0xf00)|((color>>8)&0xf0)|((color>>4)&0xf);
    for(i32 offset=0;offset<byte_size;offset+=2)__builtin_memcpy(pixels+offset,&pixel,2);
}
// 0x437160. Alpha inversion is used while loading animation textures, including
// the transparent-color convention that clears RGB when A1 becomes zero.
bool RasterImage::invert_alpha(i32 rows) noexcept {
    const i32 bytes=static_cast<i32>(static_cast<u32>(pitch)*static_cast<u32>(rows));
    switch(format){
    case 21:for(i32 index=3;index<bytes;index+=4)pixels[index]=~pixels[index];return true;
    case 25:for(i32 index=0;index<bytes;index+=2){u16 pixel;__builtin_memcpy(&pixel,pixels+index,2);pixel^=0x8000;if(!(pixel&0x8000))pixel=0;__builtin_memcpy(pixels+index,&pixel,2);}return true;
    case 26:for(i32 index=1;index<bytes;index+=2)pixels[index]^=0xf0;return true;
    default:return false;
    }
}
// 0x436da0. Only opaque direct neighbours contribute. The A4 format applies
// the original additional division by two. Traversal is tightly packed even
// when the vertical neighbour stride contains padding; preserve that quirk.
bool RasterImage::fill_transparent_edges(u32 rows) noexcept {
    if(format!=21&&format!=26)return true;
    const i32 size=format==21?4:2,stride=(pitch/size)*size;auto* pixel=pixels;
    for(u32 y=0;y<rows;++y)for(u32 x=0;x<static_cast<u32>(width);++x,pixel+=size){
        if(format==21?pixel[3]!=0:(pixel[1]&0xf0)!=0)continue;
        u32 red=0,green=0,blue=0,count=0;
        auto sample=[&](const u8* source){
            if(format==21){if(!source[3])return;red+=source[2];green+=source[1];blue+=source[0];}
            else {if(!(source[1]&0xf0))return;red+=source[1]&15;green+=source[0]>>4;blue+=source[0]&15;}
            ++count;
        };
        if(x)sample(pixel-size);if(x<static_cast<u32>(width)-1)sample(pixel+size);
        if(y)sample(pixel-stride);if(y<static_cast<u32>(height)-1)sample(pixel+stride);
        if(count>1){red/=count;green/=count;blue/=count;}
        if(format==21){pixel[2]=red;pixel[1]=green;pixel[0]=blue;}
        else {pixel[1]=(pixel[1]&0xf0)|(red>>1);pixel[0]=((green>>1)<<4)|(blue>>1);}
    }
    return true;
}
#if TH10_FAST_TEXT
// th10_port (TH10_FAST_TEXT): see the header. Same sums, divisions and
// stores as the loop above for format 26 with pitch == width*2; u16 reads of
// an even offset from the 4-byte aligned bitmap (no unaligned word loads).
// 2026-12 (Vita): the rows in bands on the lanes. A transparent pixel takes its colour from opaque
// neighbours only and stays transparent, an opaque pixel is never written: no pixel's result
// depends on another's, so any order gives the same image.
namespace {
struct EdgeJob {u16* base;i32 w,h,x0,x1,y0,y1;u32 bands,claim;};
void edge_rows(const EdgeJob& job,i32 from,i32 to){
    const i32 w=job.w,h=job.h;
    for(i32 y=from;y<to;++y){
        u16* line=job.base+y*w;
        for(i32 x=job.x0;x<job.x1;++x){
            const u32 p=line[x];if(p&0xf000)continue;
            u32 red=0,green=0,blue=0,count=0;
            auto sample=[&](u32 s){if(s&0xf000){red+=(s>>8)&15;green+=(s>>4)&15;blue+=s&15;++count;}};
            if(x)sample(line[x-1]);if(x<w-1)sample(line[x+1]);
            if(y)sample(line[x-w]);if(y<h-1)sample(line[x+w]);
            if(!count){if(p)line[x]=0;continue;}   // no opaque neighbour: 0, as the sums below give
            // count is 2, 3 or 4 and each sum at most 60: the same quotients without a division (none in the Vita's CPU)
            if(count==2){red>>=1;green>>=1;blue>>=1;}else if(count==4){red>>=2;green>>=2;blue>>=2;}else if(count==3){red=(red*171)>>9;green=(green*171)>>9;blue=(blue*171)>>9;}
            line[x]=static_cast<u16>(((red>>1)<<8)|((green>>1)<<4)|(blue>>1));
        }
    }
}
}
// The rows [from,to) of fill_transparent_edges_box's walk on an image of w x h pixels at base (columns x0..x1).
void raster_edge_rows(u16* base,i32 w,i32 h,i32 x0,i32 x1,i32 from,i32 to) noexcept {const EdgeJob job{base,w,h,x0,x1,from,to,1,0};edge_rows(job,from,to);}
// The fill as it was before the bands (self-checks).
void raster_edge_rows_reference(u16* base,i32 w,i32 h,i32 x0,i32 x1,i32 y0,i32 y1) noexcept {
    for(i32 y=y0;y<y1;++y){
        u16* line=base+y*w;
        for(i32 x=x0;x<x1;++x){
            const u32 p=line[x];if(p&0xf000)continue;
            u32 red=0,green=0,blue=0,count=0;
            auto sample=[&](u32 s){if(s&0xf000){red+=(s>>8)&15;green+=(s>>4)&15;blue+=s&15;++count;}};
            if(x)sample(line[x-1]);if(x<w-1)sample(line[x+1]);
            if(y)sample(line[x-w]);if(y<h-1)sample(line[x+w]);
            if(count>1){red/=count;green/=count;blue/=count;}
            line[x]=static_cast<u16>(((red>>1)<<8)|((green>>1)<<4)|(blue>>1));
        }
    }
}
namespace {
void edge_lane(void* context,unsigned){auto& job=*static_cast<EdgeJob*>(context);
    for(;;){const u32 band=__atomic_fetch_add(&job.claim,1u,__ATOMIC_SEQ_CST);if(band>=job.bands)return;
        const i32 rows=job.y1-job.y0;edge_rows(job,job.y0+static_cast<i32>(rows*band/job.bands),job.y0+static_cast<i32>(rows*(band+1)/job.bands));}}
}
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR && defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR
void lane_work_run3(void(*fn)(void*,unsigned),void* context);   // BulletFrame.cpp
#else
inline void lane_work_run3(void(*fn)(void*,unsigned),void* context){fn(context,0);}
#endif
void RasterImage::fill_transparent_edges_box(u32 rows,i32 left,i32 top,i32 right,i32 bottom) noexcept {
    if(right<=left||bottom<=top)return;
    const i32 w=width,h=height,y0=top>0?top-1:0,x0=left>0?left-1:0;
    const i32 y1=bottom+1<static_cast<i32>(rows)?bottom+1:static_cast<i32>(rows),x1=right+1<w?right+1:w;
    EdgeJob job{reinterpret_cast<u16*>(pixels),w,h,x0,x1,y0,y1,6,0};
#if !defined(__vita__)&&!defined(__PSP__)
    static const bool selfcheck=std::getenv("TH10_TEXT_SELFCHECK")!=nullptr;
    std::vector<u16> reference;
    if(selfcheck){reference.assign(job.base,job.base+static_cast<size_t>(w)*h);auto* base=reference.data();
        for(i32 y=y0;y<y1;++y){
            u16* line=base+y*w;
            for(i32 x=x0;x<x1;++x){
                const u32 p=line[x];if(p&0xf000)continue;
                u32 red=0,green=0,blue=0,count=0;
                auto sample=[&](u32 s){if(s&0xf000){red+=(s>>8)&15;green+=(s>>4)&15;blue+=s&15;++count;}};
                if(x)sample(line[x-1]);if(x<w-1)sample(line[x+1]);
                if(y)sample(line[x-w]);if(y<h-1)sample(line[x+w]);
                if(count>1){red/=count;green/=count;blue/=count;}
                line[x]=static_cast<u16>(((red>>1)<<8)|((green>>1)<<4)|(blue>>1));
            }
        }}
#endif
    if(y1-y0>=12&&(x1-x0)*(y1-y0)>=4096)lane_work_run3(edge_lane,&job);else edge_rows(job,y0,y1);
#if !defined(__vita__)&&!defined(__PSP__)
    if(selfcheck){static unsigned long long checked=0;
        if(std::memcmp(reference.data(),job.base,static_cast<size_t>(w)*h*2)){std::fprintf(stderr,"EDGE SELFCHECK MISMATCH\n");std::abort();}
        if(++checked%100==0)std::fprintf(stderr,"edge selfcheck: %llu fills equal\n",checked);}
#endif
}
#endif
}
