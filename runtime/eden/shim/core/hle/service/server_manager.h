// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <functional>
#include <memory>

namespace Service {
class ServerManager {
public:
    explicit ServerManager(Core::System&) {}
    template <class T>
    void RegisterNamedService(const char*, T&&) {}
    static void RunServer(std::unique_ptr<ServerManager>) {}
};
} // namespace Service
