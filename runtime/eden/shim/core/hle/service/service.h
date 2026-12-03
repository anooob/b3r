// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <memory>
#include <string>

namespace Core {
class System;
}
namespace Service {
// nvdrv.cpp declares IPC services with this framework. The runtime does IPC itself, so these
// classes only have to compile.
template <class Self>
class ServiceFramework {
public:
    ServiceFramework(Core::System&, const char*) {}

protected:
    struct FunctionInfo {
        int id;
        void* handler;
        const char* name;
    };
    template <size_t N>
    void RegisterHandlers(const FunctionInfo (&)[N]) {}
};
} // namespace Service
