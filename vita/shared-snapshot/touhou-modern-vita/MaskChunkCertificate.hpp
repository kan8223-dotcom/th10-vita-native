#pragma once
#include "CertifiedDepthPlanes.hpp"
namespace touhou::maskchunk {
struct Bounds {float minimum[3]{},maximum[3]{};double absoluteSum=0,minimumSum=0,maximumSum=0;};
struct Proof {bool outside=false;unsigned insidePlanes=0;};
struct Prepared {double distance[5][3]{};double errorFactor=0;unsigned anchor[5]{};bool valid=false;
#if defined(TH08_MASK_FLOAT_PROOF) && TH08_MASK_FLOAT_PROOF
    float floatDistance[5][3]{},floatErrorFactor=0;
#if defined(TH08_MASK_PREPARED_INTERVALS) && TH08_MASK_PREPARED_INTERVALS
    float floatDifference[5][2]{};unsigned coefficient[5][2]{};bool negative[5][2]{};
#endif
#endif
};
// Bounds enclose all cached barycentric coefficients in a TRIANGLE-aligned
// chunk. Conservative double intervals plus the existing clipping-rounding
// margin prove empty chunks before projecting thousands of mask vertices.
inline Prepared prepare(const float* const p[3]){
    if(!touhou::depthcertificate::nearest())return {};
    double magnitude=0;
    for(unsigned k=0;k<3;++k){
        if(!touhou::strictvec::bounded4(p[k]))return {};
        for(unsigned c=0;c<4;++c)magnitude=std::max(magnitude,std::fabs(double(p[k][c])));
    }
    Prepared prepared;prepared.valid=true;
    prepared.errorFactor=512*double(std::numeric_limits<float>::epsilon())*magnitude;
    for(unsigned plane=0;plane<5;++plane)for(unsigned k=0;k<3;++k)
        prepared.distance[plane][k]=plane==0?double(p[k][3]):plane==1?double(p[k][3])+p[k][0]:plane==2?double(p[k][3])-p[k][0]:plane==3?double(p[k][3])+p[k][1]:double(p[k][3])-p[k][1];
    for(unsigned plane=0;plane<5;++plane){
        const double* d=prepared.distance[plane];
        prepared.anchor[plane]=d[0]>=d[1]?(d[1]>=d[2]?1:d[0]>=d[2]?2:0):(d[0]>=d[2]?0:d[1]>=d[2]?2:1);
    }
#if defined(TH08_MASK_FLOAT_PROOF) && TH08_MASK_FLOAT_PROOF
    for(unsigned plane=0;plane<5;++plane)for(unsigned k=0;k<3;++k)
        prepared.floatDistance[plane][k]=float(prepared.distance[plane][k]);
    prepared.floatErrorFactor=2048*std::numeric_limits<float>::epsilon()*float(magnitude);
#if defined(TH08_MASK_PREPARED_INTERVALS) && TH08_MASK_PREPARED_INTERVALS
    for(unsigned plane=0;plane<5;++plane){
        const unsigned anchor=prepared.anchor[plane];const float d=prepared.floatDistance[plane][anchor];unsigned at=0;
        for(unsigned k=0;k<3;++k)if(k!=anchor){
            const float difference=prepared.floatDistance[plane][k]-d;
            prepared.floatDifference[plane][at]=difference;prepared.coefficient[plane][at]=k;
            prepared.negative[plane][at]=difference<0;++at;
        }
    }
#endif
#endif
    return prepared;
}
inline Proof certifyReference(const Prepared& prepared,const Bounds& b,unsigned knownInside=0){
    if(!prepared.valid||!(b.absoluteSum>0&&b.absoluteSum<=8))return {};
    const double error=prepared.errorFactor*b.absoluteSum+128*double(std::numeric_limits<float>::min());
    // The original triangle's certificate already covers ALL cached weights
    // and subsequent clip rounding. Do not re-prove those planes per chunk.
    Proof result;result.insidePlanes=knownInside&31;
    for(unsigned plane=0;plane<5;++plane){
        if(result.insidePlanes&(1u<<plane))continue;
        double lower=0,upper=0;
        // Preserve the correlation l0+l1+l2~=1. An independent 3-axis box is
        // needlessly wide for rectangles near an edge. The median distance
        // is a stable anchor; the two remaining coefficient intervals plus
        // an explicitly padded sum bound enclose the SAME weighted positions.
        if(b.minimumSum>0&&b.maximumSum>=b.minimumSum){
            const unsigned anchor=prepared.anchor[plane];const double d=prepared.distance[plane][anchor];
            const double s0=d*b.minimumSum,s1=d*b.maximumSum;lower=std::min(s0,s1);upper=std::max(s0,s1);
            for(unsigned k=0;k<3;++k)if(k!=anchor){
                const double difference=prepared.distance[plane][k]-d;
                if(difference==0)continue;
                const double a=difference*b.minimum[k],z=difference*b.maximum[k];lower+=std::min(a,z);upper+=std::max(a,z);
            }
        }else for(unsigned k=0;k<3;++k){
            const double d=prepared.distance[plane][k];
            const double a=d*b.minimum[k],z=d*b.maximum[k];lower+=std::min(a,z);upper+=std::max(a,z);
        }
        const double boundary=plane==0?double(1e-6f):0;
        // Legacy inside-run clipping accepts any positive w, even below its
        // crossing-plane epsilon. Reject plane 0 only behind w=0; otherwise
        // keep that exact legacy path instead of changing its tiny-w output.
        if(upper<-error){result.outside=true;return result;}
        if(lower>boundary+error)result.insidePlanes|=1u<<plane;
    }
    return result;
}
#if defined(TH08_MASK_FLOAT_PROOF) && TH08_MASK_FLOAT_PROOF
template<bool Precomputed>inline Proof certifyFloatVariant(const Prepared& prepared,const Bounds& b,unsigned knownInside=0){
    if(!prepared.valid||!(b.absoluteSum>0&&b.absoluteSum<=8))return {};
    // Only the PROOF uses float. Projected positions and legacy clipping keep
    // every original operation. Rounded plane distances, differences, converted
    // sum bounds and <=3 interval terms add <128 eps*M*A error (partial sums
    // have magnitude <=10*M*A). The existing clip budget is 512 eps*M*A.
    // Use 2048 eps*M*A +256 FLT_MIN: deliberately wider, so uncertainty takes
    // the old clipping path rather than changing even one output vertex.
    const float error=prepared.floatErrorFactor*float(b.absoluteSum)+256*std::numeric_limits<float>::min();
    Proof result;result.insidePlanes=knownInside&31;
    for(unsigned plane=0;plane<5;++plane){
        if(result.insidePlanes&(1u<<plane))continue;
        float lower=0,upper=0;
        if(b.minimumSum>0&&b.maximumSum>=b.minimumSum){
            const unsigned anchor=prepared.anchor[plane];const float d=prepared.floatDistance[plane][anchor];
            const float a=d*float(b.minimumSum),z=d*float(b.maximumSum);lower=std::min(a,z);upper=std::max(a,z);
#if defined(TH08_MASK_PREPARED_INTERVALS) && TH08_MASK_PREPARED_INTERVALS
            if constexpr(Precomputed){
                // Original k order and two MUL/ADD rounds, with geometry-only
                // subtraction/sign selection prepared once, not every chunk.
                // Valid cached bounds have minimum[k] <= maximum[k].
                for(unsigned i=0;i<2;++i){const float difference=prepared.floatDifference[plane][i];if(difference==0)continue;
                    const unsigned k=prepared.coefficient[plane][i];const bool negative=prepared.negative[plane][i];
                    lower+=difference*(negative?b.maximum[k]:b.minimum[k]);
                    upper+=difference*(negative?b.minimum[k]:b.maximum[k]);
                }
            }else
#endif
            for(unsigned k=0;k<3;++k)if(k!=anchor){
                const float difference=prepared.floatDistance[plane][k]-d;if(difference==0)continue;
                const float a=difference*b.minimum[k],z=difference*b.maximum[k];lower+=std::min(a,z);upper+=std::max(a,z);
            }
        }else for(unsigned k=0;k<3;++k){
            const float d=prepared.floatDistance[plane][k];const float a=d*b.minimum[k],z=d*b.maximum[k];lower+=std::min(a,z);upper+=std::max(a,z);
        }
        if(upper<-error){result.outside=true;return result;}
        if(lower>(plane==0?1e-6f:0)+error)result.insidePlanes|=1u<<plane;
    }
    return result;
}
#endif
inline Proof certify(const Prepared& prepared,const Bounds& b,unsigned knownInside=0){
#if defined(TH08_MASK_FLOAT_PROOF) && TH08_MASK_FLOAT_PROOF
#if defined(TH08_MASK_PREPARED_INTERVALS) && TH08_MASK_PREPARED_INTERVALS
    return certifyFloatVariant<true>(prepared,b,knownInside);
#else
    return certifyFloatVariant<false>(prepared,b,knownInside);
#endif
#else
    return certifyReference(prepared,b,knownInside);
#endif
}
inline Proof certify(const float* const p[3],const Bounds& b){return certify(prepare(p),b);}
}
