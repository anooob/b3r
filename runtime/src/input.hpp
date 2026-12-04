#pragma once
#include <cstdint>

union SDL_Event;

namespace rt {

struct PadState {
    uint64_t buttons = 0;  // nn::hid::NpadButton bits
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;  // -32767..32767, up and right are positive
};
// Current state of the host gamepads and keyboard, merged. Any thread.
PadState read_host_input();

// Called on the platform thread only (platform.cpp): gamepad hot-plug events, and a new snapshot
// after each round of events.
void input_event(const SDL_Event& e);
void input_update(bool focused);

}  // namespace rt
