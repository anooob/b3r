// Platform layer (SDL3): the game window, its events, keyboard and gamepads. One thread owns SDL;
// everything else reads snapshots from it.
#pragma once
#include <cstdint>

#include "gpu/b3gpu.h"

namespace rt {

// Starts SDL and opens the game window on the platform thread; returns once it exists. Safe to
// call more than once. The display mode, window size and monitor come from config().settings
// (B3_FULLSCREEN=1 forces fullscreen). F11 or Alt+Enter switch between a window and fullscreen:
// exclusive if the settings say so, borderless otherwise.
void platform_start();

// The window's native handles for the GPU library (system B3GPU_WINDOW_NONE if there is none).
B3GpuWindow platform_window();

// The GPU library is running: forward resizes to it from now on.
void platform_gpu_ready();

// The game queued a frame (shown as frames per second in the title; B3_FPS=1 also logs it).
void platform_frame_queued();

}  // namespace rt
