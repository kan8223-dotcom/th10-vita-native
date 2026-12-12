#pragma once
// The dialogue text's work on the helper threads (2026-12, Vita): the builds that have the lanes
// (BulletFrame.cpp) and the rectangle write.
#if !defined(TH10_TEXT_LANES)
#if defined(TH10_DRAW_PAIR) && TH10_DRAW_PAIR && defined(TH10_UPDATE_PAIR) && TH10_UPDATE_PAIR && defined(TH10_FAST_TEXT) && TH10_FAST_TEXT
#define TH10_TEXT_LANES 1
#else
#define TH10_TEXT_LANES 0
#endif
#endif
#if !defined(TH10_TEXT_ASYNC)
#if TH10_TEXT_LANES && defined(TH10_FAST_TEXT_UPLOAD) && TH10_FAST_TEXT_UPLOAD
#define TH10_TEXT_ASYNC 1
#else
#define TH10_TEXT_ASYNC 0
#endif
#endif
