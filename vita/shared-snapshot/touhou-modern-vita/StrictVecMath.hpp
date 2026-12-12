#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <array>
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
#include <arm_neon.h>
#endif
namespace touhou::strictvec {
// Bounds keep every nonzero product/difference and any rounded cancellation
// above FLT_MIN. Position/matrix operands may reach 2^-60, coefficients
// reach 2^-40: products >=2^-100 (quantum >=2^-123). Lerp differences
// >=2^-83 and products >=2^-123. Matrix operands use asymmetric bounds.
// Thus NEON's
// mandatory FZ cannot differ from scalar IEEE. No approximate arithmetic.
// NaNs, infinities, small operands and non-nearest FPSCR use the scalar path.
inline std::uint32_t magnitude(float x){std::uint32_t bits;std::memcpy(&bits,&x,4);return bits&0x7fffffffu;}
inline bool bounded(float x){const auto bits=magnitude(x);return bits==0||(bits-0x2b800000u)<=0x4c800000u-0x2b800000u;}
inline bool boundedCoefficient(float x){return bounded(x)&&magnitude(x)<=0x40000000u;}
inline bool bounded4(const float* p,std::uint32_t low=0x21800000u){ // 2^-60; scalar coefficient bound stays 2^-40
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
    const auto bits=vandq_u32(vreinterpretq_u32_f32(vld1q_f32(p)),vdupq_n_u32(0x7fffffffu));
    const auto ok=vorrq_u32(vceqq_u32(bits,vdupq_n_u32(0)),vcleq_u32(vsubq_u32(bits,vdupq_n_u32(low)),vdupq_n_u32(0x4c800000u-low)));
    const auto halves=vand_u32(vget_low_u32(ok),vget_high_u32(ok));
    return (vget_lane_u32(halves,0)&vget_lane_u32(halves,1))==0xffffffffu;
#else
    for(int k=0;k<4;++k){const auto bits=magnitude(p[k]);if(bits&&(bits-low)>0x4c800000u-low)return false;}return true;
#endif
}
inline bool nearest(){
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
    unsigned flags;asm volatile("vmrs %0, fpscr":"=r"(flags));return !(flags&(3u<<22));
#else
    return false;
#endif
}
inline void scalarLerp(float* out,const float* a,const float* b,float t){
    for(int i=0;i<4;++i)out[i]=a[i]+(b[i]-a[i])*t;
}
inline void lerp4(float* out,const float* a,const float* b,float t){
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
    if(nearest()&&bounded4(a)&&bounded4(b)&&boundedCoefficient(t)){
        const float32x4_t p=vld1q_f32(a),q=vld1q_f32(b);
        vst1q_f32(out,vaddq_f32(p,vmulq_n_f32(vsubq_f32(q,p),t)));return;
    }
#endif
    scalarLerp(out,a,b,t);
}
struct BaryKernel {
    const float *a,*b,*c;
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
    float32x4_t va,vb,vc;bool fast;
#endif
    BaryKernel(const float* x,const float* y,const float* z):a(x),b(y),c(z){
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
        fast=nearest()&&bounded4(a)&&bounded4(b)&&bounded4(c);
        if(fast){va=vld1q_f32(a);vb=vld1q_f32(b);vc=vld1q_f32(c);}
#endif
    }
    bool batchFast(bool allSafe)const{
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
        return fast&&allSafe;
#else
        return false;
#endif
    }
    void apply(float* out,const float* l)const{
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if(fast&&boundedCoefficient(l[0])&&boundedCoefficient(l[1])&&boundedCoefficient(l[2])){
            const auto p=vaddq_f32(vmulq_n_f32(va,l[0]),vmulq_n_f32(vb,l[1]));
            vst1q_f32(out,vaddq_f32(p,vmulq_n_f32(vc,l[2])));return;
        }
#endif
        for(int i=0;i<4;++i)out[i]=l[0]*a[i]+l[1]*b[i]+l[2]*c[i];
    }
    // Coefficient bounds proved once when constructing the immutable UV-mask
    // cache. Position bounds and rounding mode are still checked per triangle.
    void applyCached(float* out,const float* l,bool coefficientsSafe)const{
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if(fast&&coefficientsSafe){
            const auto p=vaddq_f32(vmulq_n_f32(va,l[0]),vmulq_n_f32(vb,l[1]));
            vst1q_f32(out,vaddq_f32(p,vmulq_n_f32(vc,l[2])));return;
        }
#endif
        for(int i=0;i<4;++i)out[i]=l[0]*a[i]+l[1]*b[i]+l[2]*c[i];
    }
    // Isolate the hot linear loop from the planner/map bookkeeping so its
    // three vector constants stay in registers. Output never aliases cached
    // UV weights or the input triangle's positions.
    template<bool Unroll,class Weight>
    __attribute__((noinline)) void applyManyVariant(std::array<float,4>* __restrict out,const Weight* __restrict weights,
                                           const std::uint8_t* safe,unsigned count,bool allSafe)const{
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if(fast&&allSafe){
            const auto p0=va,p1=vb,p2=vc;
            unsigned k=0;
            // Load the 12 coefficients once, as three vectors across four
            // independent vertices. VST4 transposes coordinates back into
            // position records. Each result keeps the original mul3/add2
            // order; no fusion or approximate operation is introduced.
            if constexpr(Unroll&&sizeof(Weight)==sizeof(float)*3){
                const auto a01=vget_low_f32(p0),a23=vget_high_f32(p0);
                const auto b01=vget_low_f32(p1),b23=vget_high_f32(p1);
                const auto c01=vget_low_f32(p2),c23=vget_high_f32(p2);
                for(;k+3<count;k+=4){
                    const auto l=vld3q_f32(weights[k].l);float32x4x4_t result;
                    const auto x=vaddq_f32(vmulq_lane_f32(l.val[0],a01,0),vmulq_lane_f32(l.val[1],b01,0));
                    const auto y=vaddq_f32(vmulq_lane_f32(l.val[0],a01,1),vmulq_lane_f32(l.val[1],b01,1));
                    const auto z=vaddq_f32(vmulq_lane_f32(l.val[0],a23,0),vmulq_lane_f32(l.val[1],b23,0));
                    const auto w=vaddq_f32(vmulq_lane_f32(l.val[0],a23,1),vmulq_lane_f32(l.val[1],b23,1));
                    result.val[0]=vaddq_f32(x,vmulq_lane_f32(l.val[2],c01,0));
                    result.val[1]=vaddq_f32(y,vmulq_lane_f32(l.val[2],c01,1));
                    result.val[2]=vaddq_f32(z,vmulq_lane_f32(l.val[2],c23,0));
                    result.val[3]=vaddq_f32(w,vmulq_lane_f32(l.val[2],c23,1));
                    vst4q_f32(out[k].data(),result);
                }
            }
            for(;k<count;++k){
                const float* l=weights[k].l;
                const auto ab=vaddq_f32(vmulq_n_f32(p0,l[0]),vmulq_n_f32(p1,l[1]));
                vst1q_f32(out[k].data(),vaddq_f32(ab,vmulq_n_f32(p2,l[2])));
            }
            return;
        }
#endif
        for(unsigned k=0;k<count;++k)applyCached(out[k].data(),weights[k].l,safe[k]);
    }
    // Four independent positions, ordinary MUL/ADD and ordinary AoS stores.
    // Load twelve consecutive coefficients as three vectors instead of twelve
    // individual lane loads; preserve each position's original rounding order.
    template<class Weight>
    __attribute__((noinline)) void applyManyAos4(std::array<float,4>* __restrict out,const Weight* __restrict weights,
                                               const std::uint8_t* safe,unsigned count,bool allSafe)const{
#if defined(__ARM_NEON) && defined(__arm__) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if constexpr(sizeof(Weight)==12)if(fast&&allSafe){
            const auto p0=va,p1=vb,p2=vc;unsigned k=0;
            for(;k+3<count;k+=4){
                const auto w0=vld1q_f32(weights[k].l),w1=vld1q_f32(weights[k+1].l+1),w2=vld1q_f32(weights[k+2].l+2);
                const auto d0=vget_low_f32(w0),d1=vget_high_f32(w0),d2=vget_low_f32(w1),d3=vget_high_f32(w1),d4=vget_low_f32(w2),d5=vget_high_f32(w2);
                auto a0=vmulq_lane_f32(p0,d0,0),a1=vmulq_lane_f32(p0,d1,1),a2=vmulq_lane_f32(p0,d3,0),a3=vmulq_lane_f32(p0,d4,1);
                a0=vaddq_f32(a0,vmulq_lane_f32(p1,d0,1));a1=vaddq_f32(a1,vmulq_lane_f32(p1,d2,0));
                a2=vaddq_f32(a2,vmulq_lane_f32(p1,d3,1));a3=vaddq_f32(a3,vmulq_lane_f32(p1,d5,0));
                a0=vaddq_f32(a0,vmulq_lane_f32(p2,d1,0));a1=vaddq_f32(a1,vmulq_lane_f32(p2,d2,1));
                a2=vaddq_f32(a2,vmulq_lane_f32(p2,d4,0));a3=vaddq_f32(a3,vmulq_lane_f32(p2,d5,1));
                vst1q_f32(out[k].data(),a0);vst1q_f32(out[k+1].data(),a1);vst1q_f32(out[k+2].data(),a2);vst1q_f32(out[k+3].data(),a3);
            }
            for(;k<count;++k){const auto* l=weights[k].l;
                const auto ab=vaddq_f32(vmulq_n_f32(p0,l[0]),vmulq_n_f32(p1,l[1]));
                vst1q_f32(out[k].data(),vaddq_f32(ab,vmulq_n_f32(p2,l[2])));
            }
            return;
        }
#endif
        applyManyVariant<false>(out,weights,safe,count,allSafe);
    }
    // Experimental ARMv7 non-fused MLA sequence. Never selected for rendering
    // until separate native equality/performance evidence has been accepted.
    template<bool Unroll=false,class Weight>
    __attribute__((noinline)) void applyManyMla(std::array<float,4>* __restrict out,const Weight* __restrict weights,
                                              const std::uint8_t* safe,unsigned count,bool allSafe)const{
#if defined(__ARM_NEON) && defined(__arm__) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if(fast&&allSafe){
            const auto p0=va,p1=vb,p2=vc;
            unsigned k=0;
            if constexpr(Unroll&&sizeof(Weight)==12){
                const auto a01=vget_low_f32(p0),a23=vget_high_f32(p0),b01=vget_low_f32(p1),b23=vget_high_f32(p1),c01=vget_low_f32(p2),c23=vget_high_f32(p2);
                for(;k+3<count;k+=4){
                    const auto l=vld3q_f32(weights[k].l);float32x4x4_t result;
                    auto x=vmulq_lane_f32(l.val[0],a01,0),y=vmulq_lane_f32(l.val[0],a01,1);
                    auto z=vmulq_lane_f32(l.val[0],a23,0),w=vmulq_lane_f32(l.val[0],a23,1);
                    x=vmlaq_lane_f32(x,l.val[1],b01,0);y=vmlaq_lane_f32(y,l.val[1],b01,1);
                    z=vmlaq_lane_f32(z,l.val[1],b23,0);w=vmlaq_lane_f32(w,l.val[1],b23,1);
                    result.val[0]=vmlaq_lane_f32(x,l.val[2],c01,0);result.val[1]=vmlaq_lane_f32(y,l.val[2],c01,1);
                    result.val[2]=vmlaq_lane_f32(z,l.val[2],c23,0);result.val[3]=vmlaq_lane_f32(w,l.val[2],c23,1);
                    vst4q_f32(out[k].data(),result);
                }
            }
            for(;k<count;++k){const float* l=weights[k].l;
                const auto ab=vmlaq_n_f32(vmulq_n_f32(p0,l[0]),p1,l[1]);
                vst1q_f32(out[k].data(),vmlaq_n_f32(ab,p2,l[2]));
            }
            return;
        }
#endif
        applyManyVariant<false>(out,weights,safe,count,allSafe);
    }
    template<class Weight>
    __attribute__((always_inline)) inline void applyMany(std::array<float,4>* __restrict out,const Weight* __restrict weights,
                                                       const std::uint8_t* safe,unsigned count,bool allSafe)const{
#if defined(TH08_BARY_AOS4) && TH08_BARY_AOS4
        applyManyAos4(out,weights,safe,count,allSafe);return;
#endif
#if defined(TH08_BARY_UNROLL) && TH08_BARY_UNROLL
        // Render-core A/B on the actual Vita: 96-vertex batches win ~12%,
        // but 8192/32768-vertex batches lose 10-14%. Keep large runs on the
        // original loop; do not extrapolate a small-batch microbenchmark.
        if(count<=96){applyManyVariant<true>(out,weights,safe,count,allSafe);return;}
#endif
        applyManyVariant<false>(out,weights,safe,count,allSafe);
    }
};
struct MatrixKernel {
    const float* m;
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
    float32x4_t a,b,c,d;bool fast;std::uint32_t inputLow;
#endif
    explicit MatrixKernel(const float* matrix,bool active=true):m(matrix){
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if(!active){fast=false;inputLow=0x21800000u;return;}
        const bool medium=bounded4(m,0x2b800000u)&&bounded4(m+4,0x2b800000u)&&bounded4(m+8,0x2b800000u)&&bounded4(m+12,0x2b800000u);
        inputLow=medium?0x21800000u:0x2b800000u;
        fast=nearest()&&(medium||(bounded4(m)&&bounded4(m+4)&&bounded4(m+8)&&bounded4(m+12)));
        if(fast){a=vld1q_f32(m);b=vld1q_f32(m+4);c=vld1q_f32(m+8);d=vld1q_f32(m+12);}
#endif
    }
    void apply(const float* v,float* out)const{
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if(fast&&bounded4(v,inputLow)){
            const auto ab=vaddq_f32(vmulq_n_f32(a,v[0]),vmulq_n_f32(b,v[1]));
            const auto abc=vaddq_f32(ab,vmulq_n_f32(c,v[2]));
            vst1q_f32(out,vaddq_f32(abc,vmulq_n_f32(d,v[3])));return;
        }
#endif
        for(unsigned j=0;j<4;++j)out[j]=v[0]*m[j]+v[1]*m[4+j]+v[2]*m[8+j]+v[3]*m[12+j];
    }
    static const float* pointData(const std::array<float,4>& p){return p.data();}
    static float* pointData(std::array<float,4>& p){return p.data();}
    template<class Point>static const float* pointData(const Point& p){return p.position;}
    template<class Point>static float* pointData(Point& p){return p.position;}
    // Separate each matrix stage so its four rows stay in registers across
    // the draw. World/view/projection still round as three distinct products.
    template<class InputPoint,class OutputPoint>
    __attribute__((noinline)) void applyManyBaseline(const InputPoint* __restrict input,OutputPoint* __restrict output,unsigned count)const{
#if defined(__ARM_NEON) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if(fast){
            const auto ma=a,mb=b,mc=c,md=d;
            for(unsigned i=0;i<count;++i){
                const float* v=pointData(input[i]);float* out=pointData(output[i]);
                if(bounded4(v,inputLow)){
                    const auto ab=vaddq_f32(vmulq_n_f32(ma,v[0]),vmulq_n_f32(mb,v[1]));
                    const auto abc=vaddq_f32(ab,vmulq_n_f32(mc,v[2]));
                    vst1q_f32(out,vaddq_f32(abc,vmulq_n_f32(md,v[3])));
                }else for(unsigned j=0;j<4;++j)out[j]=v[0]*m[j]+v[1]*m[4+j]+v[2]*m[8+j]+v[3]*m[12+j];
            }
            return;
        }
#endif
        for(unsigned i=0;i<count;++i)apply(pointData(input[i]),pointData(output[i]));
    }
    template<class InputPoint,class OutputPoint>
    __attribute__((always_inline)) inline void applyMany(const InputPoint* __restrict input,OutputPoint* __restrict output,unsigned count)const{
#if defined(TH08_MATRIX_MLA) && TH08_MATRIX_MLA
        applyManyMla<true>(input,output,count);
#else
        applyManyBaseline(input,output,count);
#endif
    }
    template<bool Unroll=false,class InputPoint,class OutputPoint>
    __attribute__((noinline)) void applyManyMla(const InputPoint* __restrict input,OutputPoint* __restrict output,unsigned count)const{
#if defined(__ARM_NEON) && defined(__arm__) && !defined(TOUHOU_STRICTVEC_SCALAR)
        if(fast){
            const auto ma=a,mb=b,mc=c,md=d;unsigned i=0;
            if constexpr(Unroll)for(;i+3<count;i+=4){
                const float* p0=pointData(input[i]);const float* p1=pointData(input[i+1]);
                const float* p2=pointData(input[i+2]);const float* p3=pointData(input[i+3]);
                if(!bounded4(p0,inputLow)||!bounded4(p1,inputLow)||!bounded4(p2,inputLow)||!bounded4(p3,inputLow)){
                    for(unsigned k=0;k<4;++k)apply(pointData(input[i+k]),pointData(output[i+k]));continue;
                }
                const auto v0=vld1q_f32(p0),v1=vld1q_f32(p1),v2=vld1q_f32(p2),v3=vld1q_f32(p3);
                auto r0=vmulq_lane_f32(ma,vget_low_f32(v0),0),r1=vmulq_lane_f32(ma,vget_low_f32(v1),0);
                auto r2=vmulq_lane_f32(ma,vget_low_f32(v2),0),r3=vmulq_lane_f32(ma,vget_low_f32(v3),0);
                r0=vmlaq_lane_f32(r0,mb,vget_low_f32(v0),1);r1=vmlaq_lane_f32(r1,mb,vget_low_f32(v1),1);
                r2=vmlaq_lane_f32(r2,mb,vget_low_f32(v2),1);r3=vmlaq_lane_f32(r3,mb,vget_low_f32(v3),1);
                r0=vmlaq_lane_f32(r0,mc,vget_high_f32(v0),0);r1=vmlaq_lane_f32(r1,mc,vget_high_f32(v1),0);
                r2=vmlaq_lane_f32(r2,mc,vget_high_f32(v2),0);r3=vmlaq_lane_f32(r3,mc,vget_high_f32(v3),0);
                r0=vmlaq_lane_f32(r0,md,vget_high_f32(v0),1);r1=vmlaq_lane_f32(r1,md,vget_high_f32(v1),1);
                r2=vmlaq_lane_f32(r2,md,vget_high_f32(v2),1);r3=vmlaq_lane_f32(r3,md,vget_high_f32(v3),1);
                vst1q_f32(pointData(output[i]),r0);vst1q_f32(pointData(output[i+1]),r1);
                vst1q_f32(pointData(output[i+2]),r2);vst1q_f32(pointData(output[i+3]),r3);
            }
            for(;i<count;++i){const float* p=pointData(input[i]);float* out=pointData(output[i]);
                if(!bounded4(p,inputLow)){apply(p,out);continue;}
                auto result=vmlaq_n_f32(vmulq_n_f32(ma,p[0]),mb,p[1]);
                result=vmlaq_n_f32(result,mc,p[2]);vst1q_f32(out,vmlaq_n_f32(result,md,p[3]));
            }
            return;
        }
#endif
        applyManyBaseline(input,output,count);
    }
};
inline bool selftest(){
    unsigned rng=0x71628345;
    for(unsigned test=0;test<20000;++test){
        float a[4],b[4],c[4],l[3],got[4],expected[4];
        for(int k=0;k<4;++k){rng=rng*1664525u+1013904223u;a[k]=(int(rng>>16)-32768)/16.f;
            rng=rng*1664525u+1013904223u;b[k]=(int(rng>>16)-32768)/16.f;
            rng=rng*1664525u+1013904223u;c[k]=(int(rng>>16)-32768)/16.f;}
        for(int k=0;k<3;++k){rng=rng*1664525u+1013904223u;l[k]=float(rng>>8)/16777216.f;}
        if(test%3==0)a[test%4]=0;
        if(test%7==0)l[test%3]=0x1p-40f; // lower fast-path bound
        if(test%13==0)a[test%4]=-0.f;
        if(test%17==0){a[0]=0x1.000002p-40f;b[0]=0x1p-40f;}
        if(test%23==0){a[0]=0x1.000002p-60f;b[0]=-0x1p-60f;c[0]=0;l[0]=l[1]=0x1p-40f;l[2]=0;}
        if(test%11==0)b[test%4]=0x1p-140f;
        BaryKernel(a,b,c).apply(got,l);
        for(int k=0;k<4;++k){volatile float x=l[0]*a[k],y=l[1]*b[k],z=l[2]*c[k];volatile float xy=x+y;expected[k]=xy+z;}
        if(std::memcmp(got,expected,sizeof got))return false;
        const bool safe=boundedCoefficient(l[0])&&boundedCoefficient(l[1])&&boundedCoefficient(l[2]);
        BaryKernel(a,b,c).applyCached(got,l,safe);
        if(std::memcmp(got,expected,sizeof got))return false;
        const std::uint8_t flag=safe;struct Weight { float l[3]; } weight{{l[0],l[1],l[2]}};
        std::array<float,4> batch;BaryKernel(a,b,c).applyMany(&batch,&weight,&flag,1,safe);
        if(std::memcmp(batch.data(),expected,sizeof got))return false;
        // Exercise multiple unrolled batches, every tail length and count=0
        // on the actual ARM at startup, including fallback/signed-zero cases.
        Weight weights[9];std::uint8_t safeFlags[9];std::array<float,4> many[10];
        std::memset(many,0x5a,sizeof many);const unsigned count=test%10;
        for(unsigned i=0;i<9;++i){for(unsigned c=0;c<3;++c)weights[i].l[c]=l[(c+i)%3];safeFlags[i]=safe;}
        BaryKernel(a,b,c).applyMany(many,weights,safeFlags,count,safe);
        for(unsigned i=0;i<count;++i){
            for(unsigned component=0;component<4;++component){volatile float x=weights[i].l[0]*a[component],y=weights[i].l[1]*b[component],z=weights[i].l[2]*c[component];volatile float xy=x+y;expected[component]=xy+z;}
            if(std::memcmp(many[i].data(),expected,sizeof got))return false;
        }
        for(unsigned i=count;i<10;++i)for(unsigned c=0;c<4;++c)if(magnitude(many[i][c])!=0x5a5a5a5au)return false;
        lerp4(got,a,b,l[0]);
        for(int k=0;k<4;++k){volatile float d=b[k]-a[k];volatile float m=d*l[0];expected[k]=a[k]+m;}
        if(std::memcmp(got,expected,sizeof got))return false;
        float matrix[16];for(int k=0;k<16;++k){rng=rng*1664525u+1013904223u;matrix[k]=(int(rng>>16)-32768)/32768.f;}
        if(test%19==0)matrix[test%16]=0x1p-140f;
        MatrixKernel(matrix).apply(a,got);
        for(int k=0;k<4;++k){volatile float x=a[0]*matrix[k],y=a[1]*matrix[4+k],z=a[2]*matrix[8+k],w=a[3]*matrix[12+k];volatile float xy=x+y,xyz=xy+z;expected[k]=xyz+w;}
        if(std::memcmp(got,expected,sizeof got))return false;
        std::array<float,4> matrixInput{{a[0],a[1],a[2],a[3]}},matrixOutput;
        MatrixKernel(matrix).applyMany(&matrixInput,&matrixOutput,1);
        if(std::memcmp(matrixOutput.data(),expected,sizeof got))return false;
        struct StridedPoint {float position[4];std::uint32_t padding[14];};
        std::array<float,4> inputBatch[9],outputBatch[10];
        for(unsigned i=0;i<9;++i)std::memcpy(inputBatch[i].data(),i%3==0?a:i%3==1?b:c,16);
        StridedPoint stridedBatch[10];std::memset(stridedBatch,0x5a,sizeof stridedBatch);std::memset(outputBatch,0x5a,sizeof outputBatch);
        const unsigned matrixCount=test%10;
        MatrixKernel(matrix).applyMany(inputBatch,stridedBatch,matrixCount);
        for(unsigned i=0;i<matrixCount;++i){
            MatrixKernel(matrix).apply(inputBatch[i].data(),expected);
            if(std::memcmp(stridedBatch[i].position,expected,sizeof expected))return false;
            for(auto word:stridedBatch[i].padding)if(word!=0x5a5a5a5au)return false;
        }
        MatrixKernel(matrix).applyMany(stridedBatch,outputBatch,matrixCount);
        for(unsigned i=0;i<matrixCount;++i){
            MatrixKernel(matrix).apply(stridedBatch[i].position,expected);
            if(std::memcmp(outputBatch[i].data(),expected,sizeof expected))return false;
        }
        for(unsigned i=matrixCount;i<10;++i){
            for(float v:stridedBatch[i].position)if(magnitude(v)!=0x5a5a5a5au)return false;
            for(unsigned word:stridedBatch[i].padding)if(word!=0x5a5a5a5au)return false;
            for(float v:outputBatch[i])if(magnitude(v)!=0x5a5a5a5au)return false;
        }
    }
    return true;
}
}
