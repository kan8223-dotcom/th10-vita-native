#pragma once
#include <cstdint>
namespace touhou::vitacore {
struct DisplayTiming {
    uint32_t vblankCalls,vblankUs,queueCalls,queueUs,sceneCalls,sceneUs;
};
DisplayTiming displayTiming();
}
