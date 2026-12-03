// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <chrono>

namespace Core::Timing {
class CoreTiming {
public:
    std::chrono::nanoseconds GetGlobalTimeNs() const {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch());
    }
    std::chrono::microseconds GetGlobalTimeUs() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(GetGlobalTimeNs());
    }
};
} // namespace Core::Timing
