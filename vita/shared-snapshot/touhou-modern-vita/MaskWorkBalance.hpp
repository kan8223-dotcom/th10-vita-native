#pragma once
#include <algorithm>
#include <cstdint>
namespace touhou::vitaplan {
struct MaskWorkBalance {
    unsigned units=32; // main's fraction / 64; affects scheduling ONLY
    void observe(std::uint64_t main,std::uint64_t helper){
        if(!main||!helper||std::max(main,helper)<500||std::max(main,helper)>500000)return;
        const auto margin=std::max<std::uint64_t>(100,std::min(main,helper)/8);
        if(main>helper&&main-helper>margin&&units>12)--units;
        else if(helper>main&&helper-main>margin&&units<52)++units;
    }
};
}
