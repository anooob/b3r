// Game speed independent of the frame rate: see frame_timing.cpp.
#pragma once
#include <cstdint>

namespace rt {

// Replaces the game's frame timer in main (loaded at main_base). frame_rate_limit: the most frames a
// second the game may show (0 = no limit); the game's normal speed is kept up to it.
void install_frame_timing(uint64_t main_base, int frame_rate_limit);

}  // namespace rt
