#pragma once
// Vita lane (2026-12): the bullets' deferred sprite updates may still be running on the second
// thread after the manager's update (BulletFrame.cpp, the stream). They read the animation rate,
// so a write that changes it first lets them finish, as the serial loop had by then.
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR
namespace th10 { void bullet_rate_write(const float* rate,float value) noexcept; }
#define TH10_RATE_SET(pointer,value) do{const float rate_value_=(value);::th10::bullet_rate_write((pointer),rate_value_);*(pointer)=rate_value_;}while(0)
#else
#define TH10_RATE_SET(pointer,value) do{*(pointer)=(value);}while(0)
#endif
