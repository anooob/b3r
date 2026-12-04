// SPDX-License-Identifier: GPL-3.0-or-later
// Shared state of the b3gpu library (see runtime/src/gpu/b3gpu.h for the public interface).
#pragma once
#include "common/frontend/emu_window.h"
#include "core/core.h"
#include "gpu/b3gpu.h"

namespace b3 {

extern B3GpuHost g_host;
Core::System& System();

// Wraps the window the runtime made (null if it has no surface).
Core::Frontend::EmuWindow* CreateGameWindow(const B3GpuWindow& w);

void StartServices(); // nvdrv module, surface flinger, vsync thread (services.cpp)

} // namespace b3
