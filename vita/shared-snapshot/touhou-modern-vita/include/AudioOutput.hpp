#pragma once
#include <cstdint>
namespace touhou::vitaaudio {
// Dedicated native Vita BGM port; 256 interleaved stereo frames at 44100 Hz.
bool output_initialize();
bool output_write(const std::int16_t* samples);
void output_shutdown();
// Alternate transport for engines that already mix per-game-tick PCM. Do not
// use concurrently with AudioMixer's independent voice mixer.
bool queue_initialize();
bool queue_write(const std::int16_t* samples,unsigned frames);
void queue_pause(bool);
// Frames to hold before output starts/restarts (0 = none, the default). Set before the first write.
void queue_preroll(unsigned frames);
// Queued frames now, and blocks that went out short or empty so far.
void queue_stats(unsigned* level,unsigned* dry);
void queue_shutdown();
}
