// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <chrono>

namespace Core {
class PerfStats {
public:
    void EndSystemFrame() {}
    void BeginSystemFrame() {}
};
class SpeedLimiter {
public:
    void DoSpeedLimiting(std::chrono::microseconds) {} // the vsync thread sets the pace
};
} // namespace Core
