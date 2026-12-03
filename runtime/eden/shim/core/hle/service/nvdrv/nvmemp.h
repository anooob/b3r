// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
namespace Service::Nvidia {
class NVMEMP {
public:
    explicit NVMEMP(Core::System&) {}
};
} // namespace Service::Nvidia
