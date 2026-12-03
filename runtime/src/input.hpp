#pragma once
#include <cstdint>

namespace rt {

struct PadState {
    uint64_t buttons = 0;  // nn::hid::NpadButton bits
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;  // -32767..32767, up and right are positive
};
// Current state of the host gamepads (XInput, DualSense) and keyboard, merged.
PadState read_host_input();

}  // namespace rt
