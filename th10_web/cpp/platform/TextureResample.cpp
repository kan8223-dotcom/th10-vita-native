#include "TextureResample.hpp"
#include "TextLanes.hpp"
#include "../game/TriangleCoefficients.hpp"
#include "../game/Argb4444.hpp"
#include <array>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <vector>
#include <new>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__vita__)
extern "C" { unsigned long long touhou_vita_time_us(void);void touhou_vita_log(const char*,...); }
#endif
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
#define RESAMPLE_T(n) const unsigned long long n=touhou_vita_time_us()
#else
#define RESAMPLE_T(n)
#endif
namespace th10::browser {
#if TH10_TEXT_AUDIT
u64 text_audit_counts[8];
#define TEXT_AUDIT_COUNT(i,n) (text_audit_counts[i]+=(n))
#else
#define TEXT_AUDIT_COUNT(i,n) ((void)0)
#endif
namespace {
struct PixelFormat {u32 bytes,masks[4],shifts[4];};
PixelFormat layout(u32 format){switch(format){
    case 20:return {3,{255,255,255,0},{16,8,0,0}};
    case 21:return {4,{255,255,255,255},{16,8,0,24}};
    case 22:return {4,{255,255,255,0},{16,8,0,0}};
    case 23:return {2,{31,63,31,0},{11,5,0,0}};
    case 24:return {2,{31,31,31,0},{10,5,0,0}};
    case 25:return {2,{31,31,31,1},{10,5,0,15}};
    case 26:return {2,{15,15,15,15},{8,4,0,12}};
    default:return {};
}}
u32 word(const u8* bytes){u32 value;std::memcpy(&value,bytes,4);return value;}
bool rectangle(const PixelSurface& image,const TextureRect& r,const PixelFormat& format){return format.bytes&&image.pixels&&image.pitch>0&&r.left>=0&&r.top>=0&&r.right>r.left&&r.bottom>r.top&&static_cast<u32>(r.right)<=image.width&&static_cast<u32>(r.bottom)<=image.height&&static_cast<u64>(r.right)*format.bytes<=static_cast<u32>(image.pitch);}
struct CachedFilter {
    u32 source=0,destination=0;bool wrap=false;u64 used=0;u8* bytes=nullptr;
    ~CachedFilter(){std::free(bytes);}
};
const u8* filter(u32 source,u32 destination,bool wrap,bool native_float,u8*& owned){
    // Text repeatedly uses the same small dimensions. Cache coefficients only
    // in single/nearest mode; directed and extended rounding remain isolated.
    // 32 tables with dimensions <=1024 bound this cache to about 2.2 MiB.
    if(!native_float||source>1024||destination>1024)return owned=TriangleCoefficients::create(source,destination,wrap);
    static std::array<CachedFilter,32> cache;static u64 clock=0;
    auto* oldest=&cache[0];
    for(auto& entry:cache){
        if(entry.bytes&&entry.source==source&&entry.destination==destination&&entry.wrap==wrap){entry.used=++clock;return entry.bytes;}
        if(entry.used<oldest->used)oldest=&entry;
    }
    auto* bytes=TriangleCoefficients::create(source,destination,wrap);if(!bytes)return nullptr;
    std::free(oldest->bytes);oldest->bytes=bytes;oldest->source=source;oldest->destination=destination;oldest->wrap=wrap;oldest->used=++clock;return bytes;
}
}
i32 TextureResample::point(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source) noexcept {
    constexpr i32 invalid=static_cast<i32>(0x8876086cu);const auto in=layout(input.format),out=layout(output.format);
    if(!rectangle(input,source,in)||!rectangle(output,destination,out))return invalid;
    const u32 width=destination.right-destination.left,height=destination.bottom-destination.top,source_width=source.right-source.left,source_height=source.bottom-source.top;
    for(u32 y=0;y<height;++y){const i32 sy=source.top+static_cast<u64>(y)*source_height/height;
        for(u32 x=0;x<width;++x){const i32 sx=source.left+static_cast<u64>(x)*source_width/width;const TextureRect from{sx,sy,sx+1,sy+1},to{destination.left+static_cast<i32>(x),destination.top+static_cast<i32>(y),destination.left+static_cast<i32>(x)+1,destination.top+static_cast<i32>(y)+1};const i32 result=PixelCopy::copy(output,to,input.pixels,input.format,input.pitch,from);if(result)return result;
            if(width!=source_width||height!=source_height){u32 mask=0,value=0;for(u32 c=0;c<4;++c)mask|=out.masks[c]<<out.shifts[c];auto* pixel=output.pixels+to.top*output.pitch+to.left*out.bytes;std::memcpy(&value,pixel,out.bytes);value&=mask;std::memcpy(pixel,&value,out.bytes);}
        }
    }return 0;
}
i32 TextureResample::triangle(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source,bool wrap_x,bool wrap_y,bool dither) noexcept {
    constexpr i32 invalid=static_cast<i32>(0x8876086cu),no_memory=static_cast<i32>(0x8007000eu);
    const auto in=layout(input.format),out=layout(output.format);if(!rectangle(input,source,in)||!rectangle(output,destination,out))return invalid;
    const u32 width=destination.right-destination.left,height=destination.bottom-destination.top,source_width=source.right-source.left,source_height=source.bottom-source.top;
    if(width==source_width&&height==source_height&&(!dither||input.format==output.format))return PixelCopy::copy(output,destination,input.pixels,input.format,input.pitch,source);
    if(static_cast<u64>(width)*height>0x1000000u)return no_memory;
    const bool native_float=single_precision_nearest();
    u8* owned_horizontal=nullptr;u8* owned_vertical=nullptr;
    const u8* horizontal=filter(source_width,width,wrap_x,native_float,owned_horizontal),*vertical=filter(source_height,height,wrap_y,native_float,owned_vertical);
    auto* pixels=static_cast<float*>(std::calloc(static_cast<size_t>(width)*height*4,sizeof(float)));auto* row=static_cast<float*>(std::malloc(source_width*4*sizeof(float)));
    const auto release=[&](){std::free(owned_horizontal);std::free(owned_vertical);std::free(pixels);std::free(row);};
    if(!horizontal||!vertical||!pixels||!row){release();return no_memory;}
    float levels[4][256];for(u32 c=0;c<4;++c){const auto mask=in.masks[c];if(!mask){levels[c][0]=1;continue;}const float unit=1.0f/mask;for(u32 n=0;n<=mask;++n)levels[c][n]=(Extended::from_int(n)*number(unit)).to_float();}
    // These coefficients are positive (create discards weights <= 1e-5), and
    // decoded channels are in [0,1]. Their products and sums cannot approach
    // float32's exponent limits. In the game's single/nearest mode each x87
    // operation therefore matches an ordinary float operation exactly. Keep
    // the original multiply/add order and -ffp-contract=off; other modes still
    // use Extended, including the higher precision D3DX compatibility tests.
    const auto* y_block=vertical+4;
    for(u32 sy=0;sy<source_height;++sy){
        const auto* source_row=input.pixels+(source.top+sy)*input.pitch+source.left*in.bytes;
        TEXT_AUDIT_COUNT(0,source_width);
        if(input.format==26)Argb4444::unpack(source_row,row,source_width);
        else for(u32 sx=0;sx<source_width;++sx){u32 packed=0;std::memcpy(&packed,source_row+sx*in.bytes,in.bytes);for(u32 c=0;c<4;++c)row[sx*4+c]=levels[c][(packed>>in.shifts[c])&in.masks[c]];}
        const auto* y_end=y_block+word(y_block);const auto* x_block=horizontal+4;
        for(u32 sx=0;sx<source_width;++sx){const auto* x_end=x_block+word(x_block);
            if(width==source_width&&height==source_height){std::memcpy(pixels+(sy*width+sx)*4,row+sx*4,16);x_block=x_end;continue;}
            // Empty atlas padding contributes only +0 to nonnegative sums.
            if(native_float&&row[sx*4]==0&&row[sx*4+1]==0&&row[sx*4+2]==0&&row[sx*4+3]==0){x_block=x_end;continue;}
            TEXT_AUDIT_COUNT(1,1);TEXT_AUDIT_COUNT(2,((y_end-y_block-4)/sizeof(FilterWeight))*((x_end-x_block-4)/sizeof(FilterWeight)));
            for(const auto* y=reinterpret_cast<const FilterWeight*>(y_block+4);reinterpret_cast<const u8*>(y)<y_end;++y)
                for(const auto* x=reinterpret_cast<const FilterWeight*>(x_block+4);reinterpret_cast<const u8*>(x)<x_end;++x){
                    auto* pixel=pixels+(y->index*width+x->index)*4;
                    if(native_float){
                        const float weight=x->weight*y->weight;
                        for(u32 c=0;c<4;++c){const float scaled=weight*row[sx*4+c];pixel[c]=scaled+pixel[c];}
                    }else{
                        const auto weight=number(x->weight)*number(y->weight);
                        for(u32 c=0;c<4;++c)pixel[c]=(weight*number(row[sx*4+c])+number(pixel[c])).to_float();
                    }
                }
            x_block=x_end;
        }
        y_block=y_end;
    }
    for(u32 y=0;y<height;++y){auto* values=pixels+y*width*4;for(u32 i=0;i<width*4;++i)values[i]=values[i]<0?0:values[i]<1?values[i]:1;
        auto* destination_row=output.pixels+(destination.top+y)*output.pitch+destination.left*out.bytes;
        if(output.format==26&&!dither){Argb4444::pack(values,destination_row,width);TEXT_AUDIT_COUNT(3,width);}
        else for(u32 x=0;x<width;++x){
            // Original D3DX ordered thresholds, indexed within the destination
            // rectangle (not the containing surface). Alpha uses the same cell.
            static constexpr u8 thresholds[4][4]={{31,15,27,11},{7,23,3,19},{25,9,29,13},{1,17,5,21}};
            const u32 scan_x=(y&1)?width-1-x:x;
            const double bias=dither?thresholds[y&3][scan_x&3]/32.0:.5;u32 packed=0;
            for(u32 c=0;c<4;++c){const auto max=out.masks[c];const i32 quantized=static_cast<i32>(static_cast<double>(values[x*4+c])*max+bias);packed|=static_cast<u32>(quantized<0?0:quantized>static_cast<i32>(max)?max:quantized)<<out.shifts[c];}std::memcpy(destination_row+x*out.bytes,&packed,out.bytes);
        }
    }
    release();return 0;
}
#if TH10_FAST_TEXT
// th10_port (TH10_FAST_TEXT): the text atlas upload. Pixels outside
// `content` are zero, so in single/nearest mode (where triangle() skips zero
// pixels) the same multiply-adds happen in the same order when the loops are
// limited to content x source. The coefficient walk, the 16-entry level table
// (hoisted out of the row loop), the clamp and Argb4444::pack are unchanged;
// all-zero sums pack to 0x0000 and are stored directly. Empty content: every
// sum stays +0, so the destination is cleared without filtering.
#if !defined(__vita__)&&!defined(__PSP__)||TH10_TEXT_AUDIT||(defined(TH10_TEXT_SELFCHECK_BUILD)&&TH10_TEXT_SELFCHECK_BUILD)
static i32 triangle_content_reference(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source,const TextureRect& content) noexcept {
    constexpr i32 invalid=static_cast<i32>(0x8876086cu),no_memory=static_cast<i32>(0x8007000eu);
    const auto in=layout(input.format),out=layout(output.format);if(!rectangle(input,source,in)||!rectangle(output,destination,out))return invalid;
    const u32 width=destination.right-destination.left,height=destination.bottom-destination.top,source_width=source.right-source.left,source_height=source.bottom-source.top;
    if(input.format!=26||output.format!=26||(width==source_width&&height==source_height)||!single_precision_nearest())return TextureResample::triangle(output,destination,input,source);
    if(static_cast<u64>(width)*height>0x1000000u)return no_memory;
    const i32 cl=(content.left>source.left?content.left:source.left)-source.left,cr=(content.right<source.right?content.right:source.right)-source.left;
    const i32 ct=(content.top>source.top?content.top:source.top)-source.top,cb=(content.bottom<source.bottom?content.bottom:source.bottom)-source.top;
    if(cl>=cr||ct>=cb){
        for(u32 y=0;y<height;++y)std::memset(output.pixels+(destination.top+y)*output.pitch+destination.left*2,0,width*2);
        TEXT_AUDIT_COUNT(4,u64(width)*height);return 0;
    }
    
    u8* owned_horizontal=nullptr;u8* owned_vertical=nullptr;
    const u8* horizontal=filter(source_width,width,true,true,owned_horizontal),*vertical=filter(source_height,height,true,true,owned_vertical);
    auto* pixels=static_cast<float*>(std::calloc(static_cast<size_t>(width)*height*4,sizeof(float)));auto* row=static_cast<float*>(std::malloc(source_width*4*sizeof(float)));
    const auto release=[&](){std::free(owned_horizontal);std::free(owned_vertical);std::free(pixels);std::free(row);};
    if(!horizontal||!vertical||!pixels||!row){release();return no_memory;}
    float levels[16];Argb4444::unpack_levels(levels);
    const u8* x_first=horizontal+4;for(i32 sx=0;sx<cl;++sx)x_first+=word(x_first);
    const u8* y_block=vertical+4;
    for(u32 sy=0;sy<source_height;++sy){
        const u8* y_end=y_block+word(y_block);
        if(static_cast<i32>(sy)>=ct&&static_cast<i32>(sy)<cb){
            Argb4444::unpack(levels,input.pixels+(source.top+sy)*input.pitch+(source.left+cl)*2,row+cl*4,static_cast<u32>(cr-cl));TEXT_AUDIT_COUNT(0,cr-cl);
            const u8* x_block=x_first;
            for(i32 sx=cl;sx<cr;++sx){const u8* x_end=x_block+word(x_block);const float* value=row+sx*4;
                if(value[0]==0&&value[1]==0&&value[2]==0&&value[3]==0){x_block=x_end;continue;}
                TEXT_AUDIT_COUNT(1,1);TEXT_AUDIT_COUNT(2,((y_end-y_block-4)/sizeof(FilterWeight))*((x_end-x_block-4)/sizeof(FilterWeight)));
                for(const auto* y=reinterpret_cast<const FilterWeight*>(y_block+4);reinterpret_cast<const u8*>(y)<y_end;++y)
                    for(const auto* x=reinterpret_cast<const FilterWeight*>(x_block+4);reinterpret_cast<const u8*>(x)<x_end;++x){
                        auto* pixel=pixels+(y->index*width+x->index)*4;const float weight=x->weight*y->weight;
                        for(u32 c=0;c<4;++c){const float scaled=weight*value[c];pixel[c]=scaled+pixel[c];}
                    }
                x_block=x_end;
            }
        }
        y_block=y_end;
    }
    
    for(u32 y=0;y<height;++y){auto* values=pixels+y*width*4;auto* destination_row=output.pixels+(destination.top+y)*output.pitch+destination.left*2;
        for(u32 x=0;x<width;++x){float* v=values+x*4;
            if(v[0]==0&&v[1]==0&&v[2]==0&&v[3]==0){destination_row[x*2]=0;destination_row[x*2+1]=0;TEXT_AUDIT_COUNT(4,1);continue;}
            for(u32 c=0;c<4;++c)v[c]=v[c]<0?0:v[c]<1?v[c]:1;
            Argb4444::pack(v,destination_row+x*2,1);TEXT_AUDIT_COUNT(3,1);
        }
    }
    release();return 0;
}
#endif
// Column bands (2026-12, Vita): every destination pixel takes its multiply-adds in the same order
// (source rows, then source columns) whichever band its column is in, so the bands can run on
// several threads with the same bits. Integer tests stand in for float compares (about 11 cycles
// each on the Vita's Cortex-A9): a source pixel is all zero exactly when its 16 bits are; a sum is
// +-0 exactly when its bits without the sign are 0; sums are clamped and quantized on their bits
// (same thresholds as Argb4444::pack's TH10_FAST_PACK table, pack_check.cpp).
namespace {
struct ContentJob {
    const PixelSurface* output;const PixelSurface* input;TextureRect destination,source;
    const u8* x_first;const u8* vertical;float* pixels;const float* levels;
    u32 width,height,source_height;i32 cl,cr,ct,cb;u32 bands,claim;u32 thresholds[15];
    const u8* const* blocks;   // the coefficient block of each source column from cl, and one past the last
    i32 band_from[8],band_to[8];   // the source columns with a weight in the band
};
inline u32 float_bits(float v){u32 n;std::memcpy(&n,&v,4);return n;}
constexpr float pack_thresholds[15]={0x1.111112p-5f,0x1.99999ap-4f,0x1.555556p-3f,0x1.dddddep-3f,0x1.333334p-2f,0x1.777778p-2f,0x1.bbbbbcp-2f,0x1p-1f,
    0x1.222224p-1f,0x1.444446p-1f,0x1.666668p-1f,0x1.88888ap-1f,0x1.aaaaacp-1f,0x1.cccccep-1f,0x1.eeeefp-1f};
inline u32 quantize_bits(const u32* table,u32 bits){   // Argb4444::pack's quantize after the clamp to [0,1], for the bits of the unclamped sum
    if(bits&0x80000000u)return (bits&0x7fffffffu)>0x7f800000u?15u:0u;   // negative: 0 (a NaN is not < 0 and not < 1: 1)
    u32 n=0;for(u32 step=8;step;step>>=1)if(n+step<=15&&bits>=table[n+step-1])n+=step;return n;   // positive floats order as their bits; above 1 (and NaN): 15, as the clamp to 1
}
void content_band(ContentJob& job,u32 band){
    const u32 width=job.width,x0=width*band/job.bands,x1=width*(band+1)/job.bands;if(x0>=x1)return;
    float* const pixels=job.pixels;const float* const levels=job.levels;const auto& input=*job.input;const auto& source=job.source;
    for(u32 y=0;y<job.height;++y)std::memset(pixels+(static_cast<size_t>(y)*width+x0)*4,0,static_cast<size_t>(x1-x0)*16);
    const u8* y_block=job.vertical+4;
    for(u32 sy=0;sy<job.source_height;++sy){
        const u8* y_end=y_block+word(y_block);
        if(static_cast<i32>(sy)>=job.ct&&static_cast<i32>(sy)<job.cb){
            const u8* source_row=input.pixels+(source.top+sy)*input.pitch+source.left*2;
            for(i32 sx=job.band_from[band];sx<job.band_to[band];++sx){
                u16 packed;std::memcpy(&packed,source_row+sx*2,2);
                if(!packed)continue;
                const u8* x_block=job.blocks[sx-job.cl];const u8* x_end=job.blocks[sx-job.cl+1];
                const float value[4]{levels[(packed>>8)&15],levels[(packed>>4)&15],levels[packed&15],levels[packed>>12]};
#if defined(__ARM_NEON)
                // weight*value then +pixel, a channel a lane: the scalar operations, four at once (no value here is near the subnormals NEON flushes)
                const float32x4_t lanes=vld1q_f32(value);
#endif
                for(const auto* y=reinterpret_cast<const FilterWeight*>(y_block+4);reinterpret_cast<const u8*>(y)<y_end;++y)
                    for(const auto* x=reinterpret_cast<const FilterWeight*>(x_block+4);reinterpret_cast<const u8*>(x)<x_end;++x){
                        if(x->index<x0||x->index>=x1)continue;
                        auto* pixel=pixels+(y->index*width+x->index)*4;const float weight=x->weight*y->weight;
#if defined(__ARM_NEON)
                        vst1q_f32(pixel,vaddq_f32(vmulq_n_f32(lanes,weight),vld1q_f32(pixel)));
#else
                        for(u32 c=0;c<4;++c){const float scaled=weight*value[c];pixel[c]=scaled+pixel[c];}
#endif
                    }
            }
        }
        y_block=y_end;
    }
    const auto& output=*job.output;
    for(u32 y=0;y<job.height;++y){const float* values=pixels+y*width*4;u8* destination_row=output.pixels+(job.destination.top+y)*output.pitch+job.destination.left*2;
        for(u32 x=x0;x<x1;++x){u32 b[4];std::memcpy(b,values+x*4,16);
            u16 n=0;if((b[0]|b[1]|b[2]|b[3])<<1)n=static_cast<u16>((quantize_bits(job.thresholds,b[3])<<12)|(quantize_bits(job.thresholds,b[0])<<8)|(quantize_bits(job.thresholds,b[1])<<4)|quantize_bits(job.thresholds,b[2]));
            std::memcpy(destination_row+x*2,&n,2);
        }
    }
}
void content_lane(void* context,unsigned){auto& job=*static_cast<ContentJob*>(context);
    for(;;){const u32 band=__atomic_fetch_add(&job.claim,1u,__ATOMIC_SEQ_CST);if(band>=job.bands)return;content_band(job,band);}}
}
}
#if TH10_TEXT_LANES
namespace th10 { void lane_work_run3(void(*fn)(void*,unsigned),void* context); }   // BulletFrame.cpp
#else
namespace th10 { inline void lane_work_run3(void(*fn)(void*,unsigned),void* context){fn(context,0);} }
#endif
namespace th10::browser {
#if !TH10_TEXT_AUDIT
namespace {
void content_selfcheck(const PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source,const TextureRect& content){
    const u32 width=destination.right-destination.left,height=destination.bottom-destination.top;(void)width;(void)height;(void)output;(void)input;(void)source;(void)content;
#if !defined(__vita__)&&!defined(__PSP__)||(defined(TH10_TEXT_SELFCHECK_BUILD)&&TH10_TEXT_SELFCHECK_BUILD)
    {
#if defined(__vita__)
        static const bool check=true;
#else
        static const bool check=std::getenv("TH10_TEXT_SELFCHECK")!=nullptr;
#endif
        if(check){static unsigned long long checked=0;
            std::vector<u8> copy(static_cast<size_t>(output.pitch)*output.height);PixelSurface other=output;other.pixels=copy.data();
            triangle_content_reference(other,destination,input,source,content);
            for(u32 y=0;y<height;++y)if(std::memcmp(copy.data()+(destination.top+y)*output.pitch+destination.left*2,output.pixels+(destination.top+y)*output.pitch+destination.left*2,width*2)){
#if defined(__vita__)
                touhou_vita_log("TEXT SELFCHECK MISMATCH row %u of %ux%u\n",y,width,height);break;
#else
                std::fprintf(stderr,"TEXT SELFCHECK MISMATCH row %u of %ux%u\n",y,width,height);std::abort();
#endif
            }
            ++checked;
#if defined(__vita__)
            if(checked%10==0)touhou_vita_log("text selfcheck: %llu resamples compared\n",checked);
#else
            if(checked%50==0)std::fprintf(stderr,"text selfcheck: %llu resamples equal\n",checked);
#endif
        }}
#endif
}
}
#endif
// What one resample needs until its bands are done.
struct TextureResample::ContentTask {
    PixelSurface output,input;std::vector<u8> input_copy;std::vector<const u8*> blocks;float levels[16];
    u8* owned_horizontal=nullptr;u8* owned_vertical=nullptr;std::vector<float> pixel_store;ContentJob job{};bool started=false;
    TextureRect destination{},source{},content{},box{};u32 rows=0;
    i32 edge_x0=0,edge_x1=0,edge_y0=0,edge_y1=0;u32 edge_bands=0,edge_claim=0,edge_done=0;
    std::vector<u8> pristine;   // PC self-check: the bitmap as it came
    unsigned long long added_us=0,done_us=0;u32 by_lane[3]{};
    void release_filters(){std::free(owned_horizontal);std::free(owned_vertical);owned_horizontal=owned_vertical=nullptr;}
    ~ContentTask(){release_filters();}
};
namespace {
// Fills the task (filters, sums, band limits). 0: ready; 1: empty content, output cleared, nothing to run; <0: error.
i32 content_prepare(TextureResample::ContentTask& task,const TextureRect& destination,const TextureRect& source,const TextureRect& content,bool may_split){
    constexpr i32 no_memory=static_cast<i32>(0x8007000eu);
    const auto& output=task.output;const auto& input=task.input;
    const u32 width=destination.right-destination.left,height=destination.bottom-destination.top,source_width=source.right-source.left,source_height=source.bottom-source.top;
    if(static_cast<u64>(width)*height>0x1000000u)return no_memory;
    const i32 cl=(content.left>source.left?content.left:source.left)-source.left,cr=(content.right<source.right?content.right:source.right)-source.left;
    const i32 ct=(content.top>source.top?content.top:source.top)-source.top,cb=(content.bottom<source.bottom?content.bottom:source.bottom)-source.top;
    if(cl>=cr||ct>=cb){
        for(u32 y=0;y<height;++y)std::memset(output.pixels+(destination.top+y)*output.pitch+destination.left*2,0,width*2);
        return 1;
    }
    const u8* horizontal=filter(source_width,width,true,true,task.owned_horizontal),*vertical=filter(source_height,height,true,true,task.owned_vertical);
    // The sums: each band clears its own columns before it adds (a task's store is used again and again).
    if(task.pixel_store.size()<static_cast<size_t>(width)*height*4)task.pixel_store.resize(static_cast<size_t>(width)*height*4);
    if(!horizontal||!vertical)return no_memory;
    Argb4444::unpack_levels(task.levels);
    const u8* x_first=horizontal+4;for(i32 sx=0;sx<cl;++sx)x_first+=word(x_first);
    auto& job=task.job;
    job=ContentJob{&task.output,&task.input,destination,source,x_first,vertical,task.pixel_store.data(),task.levels,width,height,source_height,cl,cr,ct,cb,1,0,{},nullptr,{},{}};
    for(u32 i=0;i<15;++i)job.thresholds[i]=float_bits(pack_thresholds[i]);
    // Enough work for the other threads: about the nonzero box times the output height.
    if(may_split&&width>=96&&static_cast<u32>(cr-cl)*static_cast<u32>(cb-ct)>=4096u)job.bands=6;
    // Each source column's block, and for each band the columns with a weight inside it (the rest add nothing there).
    task.blocks.resize(static_cast<size_t>(cr-cl)+1);
    for(u32 b=0;b<job.bands;++b){job.band_from[b]=cr;job.band_to[b]=cl;}
    u32 limit[9];for(u32 b=0;b<=job.bands;++b)limit[b]=width*b/job.bands;   // the bands' first columns, once (no divide instruction in the Vita's CPU)
    {const u8* block=x_first;
        for(i32 sx=cl;sx<cr;++sx){task.blocks[sx-cl]=block;const u8* end=block+word(block);
            for(const auto* x=reinterpret_cast<const FilterWeight*>(block+4);reinterpret_cast<const u8*>(x)<end;++x)
                for(u32 b=0;b<job.bands;++b)if(x->index>=limit[b]&&x->index<limit[b+1]){if(sx<job.band_from[b])job.band_from[b]=sx;if(sx+1>job.band_to[b])job.band_to[b]=sx+1;}
            block=end;}
        task.blocks[cr-cl]=block;}
    job.blocks=task.blocks.data();
    return 0;
}
bool content_eligible(const PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source){
    const auto in=layout(input.format),out=layout(output.format);if(!rectangle(input,source,in)||!rectangle(output,destination,out))return false;
    const u32 width=destination.right-destination.left,height=destination.bottom-destination.top,source_width=source.right-source.left,source_height=source.bottom-source.top;
    return input.format==26&&output.format==26&&!(width==source_width&&height==source_height)&&single_precision_nearest();
}
}
}
#if TH10_TEXT_ASYNC
namespace th10 { bool lane_async_ready();void lane_async_start(void(*fn)(void*,unsigned),void* context);void lane_async_wait(); }   // BulletFrame.cpp
extern "C" void th10_pair_idle(unsigned lane);
#else
namespace th10 { inline bool lane_async_ready(){return false;} inline void lane_async_start(void(*)(void*,unsigned),void*){} inline void lane_async_wait(){} }
inline void th10_pair_idle(unsigned){}
#endif
namespace th10 { void raster_edge_rows(u16* base,i32 w,i32 h,i32 x0,i32 x1,i32 from,i32 to) noexcept;void raster_edge_rows_reference(u16* base,i32 w,i32 h,i32 x0,i32 x1,i32 y0,i32 y1) noexcept; }   // RasterImage.cpp
namespace th10::browser {
namespace {
// The queue: tasks in the order they were added; the lanes take edge rows and resample bands of
// each task by atomic claims. A task's resample starts when all its edge rows are done.
struct ContentQueue {TextureResample::ContentTask* tasks[8];u32 count,closed,started;} content_queue{};
TextureResample::ContentTask* queue_slot(u32 i){static TextureResample::ContentTask* slots[8];if(!slots[i])slots[i]=new(std::nothrow) TextureResample::ContentTask;return slots[i];}   // kept: their buffers are used again
inline u32 q_load(const u32& v){return __atomic_load_n(&v,__ATOMIC_SEQ_CST);}
void queue_task(TextureResample::ContentTask& task,unsigned lane){
    if(task.edge_bands){
        for(;;){const u32 band=__atomic_fetch_add(&task.edge_claim,1u,__ATOMIC_SEQ_CST);if(band>=task.edge_bands)break;
            const i32 rows=task.edge_y1-task.edge_y0;
            raster_edge_rows(reinterpret_cast<u16*>(task.input_copy.data()),static_cast<i32>(task.input.width),static_cast<i32>(task.input.height),task.edge_x0,task.edge_x1,
                task.edge_y0+static_cast<i32>(rows*band/task.edge_bands),task.edge_y0+static_cast<i32>(rows*(band+1)/task.edge_bands));
            __atomic_fetch_add(&task.edge_done,1u,__ATOMIC_SEQ_CST);
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
            __atomic_fetch_add(&task.by_lane[lane<3?lane:0],1u,__ATOMIC_SEQ_CST);
#endif
        }
        while(q_load(task.edge_done)<task.edge_bands){
#if defined(__arm__)
            __asm__ volatile("yield");
#endif
        }
    }
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
    for(;;){const u32 band=__atomic_fetch_add(&task.job.claim,1u,__ATOMIC_SEQ_CST);if(band>=task.job.bands)break;content_band(task.job,band);__atomic_fetch_add(&task.by_lane[lane<3?lane:0],0x100u,__ATOMIC_SEQ_CST);task.done_us=touhou_vita_time_us();}
#else
    (void)lane;content_lane(&task.job,0);
#endif
}
void queue_lane(void*,unsigned lane){
    for(;;){
        const u32 n=q_load(content_queue.count);
        for(u32 i=0;i<n;++i)queue_task(*content_queue.tasks[i],lane);
        if(q_load(content_queue.count)!=n)continue;
        if(!lane||q_load(content_queue.closed))return;   // the calling thread returns when nothing is left to take; a helper when the queue is closed
        th10_pair_idle(lane);
    }
}
}
bool TextureResample::content_queue_add(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source,const TextureRect& content,u32 rows,const TextureRect& box) noexcept {
#if TH10_TEXT_AUDIT || !TH10_TEXT_ASYNC
    (void)output;(void)destination;(void)input;(void)source;(void)content;(void)rows;(void)box;return false;
#else
    if(q_load(content_queue.count)>=8||!content_eligible(output,destination,input,source))return false;
    if(!content_queue.started&&!lane_async_ready())return false;
    // The rows the fill and the resample read: the fill's rows and one more below.
    const i32 w=static_cast<i32>(input.width),h=static_cast<i32>(input.height);
    if(input.pitch!=w*2||static_cast<i32>(rows)>h)return false;
    const u32 width=destination.right-destination.left;
    const i32 cl=content.left>source.left?content.left:source.left,cr=content.right<source.right?content.right:source.right,ct=content.top>source.top?content.top:source.top,cb=content.bottom<source.bottom?content.bottom:source.bottom;
    if(cl>=cr||ct>=cb||width<96||static_cast<u32>(cr-cl)*static_cast<u32>(cb-ct)<4096u)return false;   // empty or small: the caller's one-step calls
    auto* task=queue_slot(q_load(content_queue.count));if(!task)return false;
    task->output=output;task->input=input;task->edge_bands=task->edge_claim=task->edge_done=0;task->pristine.clear();
    i32 ex0=0,ex1=0,ey0=0,ey1=0;const bool edges=box.right>box.left&&box.bottom>box.top;
    if(edges){   // fill_transparent_edges_box's limits
        ey0=box.top>0?box.top-1:0;ex0=box.left>0?box.left-1:0;
        ey1=box.bottom+1<static_cast<i32>(rows)?box.bottom+1:static_cast<i32>(rows);ex1=box.right+1<w?box.right+1:w;
    }
    // The pixels the fill and the resample read: the content and the fill's box, one more on each side.
    {i32 x0=cl,x1=cr,y0=ct,y1=cb;
        if(edges){if(ex0<x0)x0=ex0;if(ex1>x1)x1=ex1;if(ey0<y0)y0=ey0;if(ey1>y1)y1=ey1;}
        x0=x0>0?x0-1:0;y0=y0>0?y0-1:0;x1=x1<w?x1+1:w;y1=y1<h?y1+1:h;
        if(task->input_copy.size()<static_cast<size_t>(input.pitch)*h)task->input_copy.resize(static_cast<size_t>(input.pitch)*h);
        for(i32 y=y0;y<y1;++y)std::memcpy(task->input_copy.data()+static_cast<size_t>(y)*input.pitch+static_cast<size_t>(x0)*2,input.pixels+static_cast<size_t>(y)*input.pitch+static_cast<size_t>(x0)*2,static_cast<size_t>(x1-x0)*2);
        task->input.pixels=task->input_copy.data();}
    if(content_prepare(*task,destination,source,content,true)!=0||task->job.bands<2){task->release_filters();return false;}
    task->destination=destination;task->source=source;task->content=content;task->rows=rows;task->box=box;
    if(edges){task->edge_x0=ex0;task->edge_x1=ex1;task->edge_y0=ey0;task->edge_y1=ey1;task->edge_bands=ey1-ey0>=12?6u:1u;}
#if !defined(__vita__)&&!defined(__PSP__)
    {static const bool check=std::getenv("TH10_TEXT_SELFCHECK")!=nullptr;if(check)task->pristine.assign(input.pixels,input.pixels+static_cast<size_t>(input.pitch)*h);}
#endif
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
    task->added_us=touhou_vita_time_us();
#endif
    const u32 at=q_load(content_queue.count);content_queue.tasks[at]=task;__atomic_store_n(&content_queue.count,at+1,__ATOMIC_SEQ_CST);
    if(!content_queue.started){content_queue.started=1;__atomic_store_n(&content_queue.closed,0u,__ATOMIC_SEQ_CST);lane_async_start(queue_lane,&content_queue);}
    return true;
#endif
}
void TextureResample::prewarm_text_filters() noexcept {
    if(!single_precision_nearest())return;
    // The message window's lines (354 and 320 pixels wide, size 17: bitmap width*2+22 by 36 rows).
    static constexpr u32 sizes[][2]{{730,354},{662,320},{36,17}};
    for(const auto& size:sizes){u8* owned=nullptr;filter(size[0],size[1],true,true,owned);std::free(owned);}
}
void TextureResample::content_queue_finish() noexcept {
    if(!content_queue.started)return;
    RESAMPLE_T(f0);
    queue_lane(&content_queue,0);
    __atomic_store_n(&content_queue.closed,1u,__ATOMIC_SEQ_CST);
    lane_async_wait();
    const u32 n=q_load(content_queue.count);
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
    {const unsigned long long f1=touhou_vita_time_us();
        for(u32 i=0;i<n;++i){const auto& t=*content_queue.tasks[i];touhou_vita_log("TH10 text queue task=%u added_before_flush_ms=%.2f last_band_after_add_ms=%.2f edge/bands by lane: main=%x lane1=%x lane2=%x flush_ms=%.2f\n",i,(f0-t.added_us)/1000.,(t.done_us-t.added_us)/1000.,t.by_lane[0],t.by_lane[1],t.by_lane[2],(f1-f0)/1000.);}}
#endif
    for(u32 i=0;i<n;++i){auto* task=content_queue.tasks[i];
#if !defined(__vita__)&&!defined(__PSP__)&&!TH10_TEXT_AUDIT
        if(!task->pristine.empty()){   // the one-thread fill and reference resample on the bitmap as it was
            static unsigned long long checked=0;
            const i32 w=static_cast<i32>(task->input.width),h=static_cast<i32>(task->input.height);
            if(task->edge_bands)raster_edge_rows_reference(reinterpret_cast<u16*>(task->pristine.data()),w,h,task->edge_x0,task->edge_x1,task->edge_y0,task->edge_y1);
            PixelSurface in=task->input;in.pixels=task->pristine.data();
            std::vector<u8> copy(static_cast<size_t>(task->output.pitch)*task->output.height);PixelSurface other=task->output;other.pixels=copy.data();
            triangle_content_reference(other,task->destination,in,task->source,task->content);
            if(std::memcmp(copy.data(),task->output.pixels,copy.size())){std::fprintf(stderr,"TEXT QUEUE SELFCHECK MISMATCH\n");std::abort();}
            if(++checked%50==0)std::fprintf(stderr,"text queue selfcheck: %llu uploads equal\n",checked);
        }
#endif
        task->release_filters();}
    __atomic_store_n(&content_queue.count,0u,__ATOMIC_SEQ_CST);content_queue.started=0;
}
i32 TextureResample::triangle_content(PixelSurface& output,const TextureRect& destination,const PixelSurface& input,const TextureRect& source,const TextureRect& content) noexcept {
    constexpr i32 invalid=static_cast<i32>(0x8876086cu);
    const auto in=layout(input.format),out=layout(output.format);if(!rectangle(input,source,in)||!rectangle(output,destination,out))return invalid;
    const u32 width=destination.right-destination.left,height=destination.bottom-destination.top,source_width=source.right-source.left,source_height=source.bottom-source.top;
    if(input.format!=26||output.format!=26||(width==source_width&&height==source_height)||!single_precision_nearest())return triangle(output,destination,input,source);
#if TH10_TEXT_AUDIT
    return triangle_content_reference(output,destination,input,source,content);   // the audit counts stay those of the one-thread walk
#else
    RESAMPLE_T(r0);
    ContentTask task;task.output=output;task.input=input;
    const i32 state=content_prepare(task,destination,source,content,true);
    if(state)return state<0?state:0;
    RESAMPLE_T(r2);
    if(task.job.bands>1)lane_work_run3(content_lane,&task.job);else content_band(task.job,0);
#if defined(__vita__)&&defined(TH10_CHAIN_TIMING)
    {const unsigned long long r4=touhou_vita_time_us();touhou_vita_log("TH10 resample %ux%u from %ux%u prepare_ms=%.2f bands_ms=%.2f bands=%u\n",width,height,source_width,source_height,(r2-r0)/1000.,(r4-r2)/1000.,task.job.bands);}
#endif
    content_selfcheck(output,destination,input,source,content);
    return 0;
#endif
}
#endif
}
