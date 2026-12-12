#pragma once
namespace touhou::foregroundawake {
constexpr bool shouldTick(int query,bool overlay,bool stopping){return query>=0&&!overlay&&!stopping;}
#if defined(TH08_KEEP_AWAKE) && TH08_KEEP_AWAKE
void start();
#else
inline void start(){}
#endif
}
