// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <utility>

namespace Service::Set {
struct ShimFirmwareVersion {
    int major{};
};
inline std::pair<ShimFirmwareVersion, int> GetInstalledFirmwareVersion(Core::System&) { return {}; }
} // namespace Service::Set
