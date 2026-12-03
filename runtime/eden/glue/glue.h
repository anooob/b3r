// SPDX-License-Identifier: GPL-3.0-or-later
// Shared state of the b3gpu library (see runtime/src/gpu/b3gpu.h for the public interface).
#pragma once
#include <atomic>

#include "common/frontend/emu_window.h"
#include "core/core.h"
#include "gpu/b3gpu.h"

namespace b3 {

extern B3GpuHost g_host;
Core::System& System();

// Opens the game window on its own thread and returns once it exists (null on failure).
Core::Frontend::EmuWindow* CreateGameWindow(int width, int height);

extern std::atomic<u32> g_game_frames; // frames queued by the game since the last reading

void StartServices(); // nvdrv module, surface flinger, vsync thread (services.cpp)

} // namespace b3
