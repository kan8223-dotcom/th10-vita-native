#pragma once
// Immutable input for libvita2d's existing color_v; also checked on the host.
#include <array>
#include <cstdint>
#include <memory>
#include <vector>
namespace touhou::vitaplan {
struct GpuMaskVertex {float weights[3];std::uint32_t colour=0xffffffffu;};
static_assert(sizeof(GpuMaskVertex)==16);
struct GpuMaskCommand {
    std::shared_ptr<const std::vector<GpuMaskVertex>> weights;
    std::array<float,16> matrix{};
    std::uint32_t first=0,count=0;
    std::uint8_t cpuDepth=0; // 0 GPU XYZ/W; 1 exact CPU Z/W=1; 2 normalize CPU Z/W
    // Null weights: original CPU position range. Preserve CPU/GPU order.
};
inline void depthAssistedMatrix(const float* source,float* output){
    for(unsigned c=0;c<16;++c)output[c]=0;
    for(unsigned c=0;c<2;++c){output[c]=source[c]-source[8+c];output[4+c]=source[4+c]-source[8+c];output[12+c]=source[8+c];}
    output[10]=output[15]=1;
}
inline bool depthAssistedVertex(const GpuMaskVertex& source,const float* matrix,GpuMaskVertex& output,std::uint8_t mode){
    if(mode!=1&&mode!=2)return false;
    output.weights[0]=source.weights[0];output.weights[1]=source.weights[1];
    output.weights[2]=source.weights[0]*matrix[2]+source.weights[1]*matrix[6]+source.weights[2]*matrix[10];
    const float w=(source.weights[0]+source.weights[1])+source.weights[2];
    if(!(w>0)||(mode==1&&w!=1))return false;
    if(mode==2&&w!=1){output.weights[0]/=w;output.weights[1]/=w;output.weights[2]/=w;}
    output.colour=0xffffffffu;return true;
}
}
