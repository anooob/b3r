// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <memory>

#include "core/hle/service/nvdrv/nvdrv.h"

namespace Service::Nvidia {
class NVDRV {
public:
    NVDRV(Core::System&, std::shared_ptr<Module> m, const char*) : module{std::move(m)} {}
    std::shared_ptr<Module> GetModule() const { return module; }

private:
    std::shared_ptr<Module> module;
};
} // namespace Service::Nvidia
