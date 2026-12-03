// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <memory>
#include <type_traits>

namespace Service::Nvidia {
class NVDRV; // complete in the files that use it; including it here would be circular
}

namespace Service::SM {
class ServiceManager {
public:
    template <class T>
    std::shared_ptr<T> GetService(const char*, bool) {
        static_assert(std::is_same_v<T, Nvidia::NVDRV>);
        return nvdrv;
    }
    std::shared_ptr<Nvidia::NVDRV> nvdrv;
};
} // namespace Service::SM
