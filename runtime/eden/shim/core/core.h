// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <memory>
#include <mutex>
#include <optional>

#include "common/bit_util.h" // nvhost_as_gpu.cpp relies on getting this through core.h
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/sm/sm.h"
#include "core/memory.h"
#include "core/perf_stats.h"
#include "video_core/gpu.h"
#include "video_core/host.h"
#include "video_core/host1x/host1x.h"

namespace Core {
class System final : public VideoCore::Host {
public:
    bool IsPoweredOn() const override { return true; }
    Tegra::GPU& GPU() override { return *gpu; }
    Tegra::Host1x::Host1x& Host1x() override { return *host1x; }
    const u8* DeviceMemoryBase() override;
    Core::Memory::GuestMemoryAccess& ApplicationGuestMemory() override { return process.memory; }
    void RegisterHostThread() override {}
    void GatherGPUDirtyMemory(std::function<void(PAddr, size_t)>& callback) override;
    u64 GPUTicks() override;
    void EndGameFrame() override {}

    Memory::Memory& ApplicationMemory() { return process.memory; }
    Kernel::KernelCore& Kernel() { return kernel; }
    Timing::CoreTiming& CoreTiming() { return timing; }
    PerfStats& GetPerfStats() { return perf; }
    Core::SpeedLimiter& SpeedLimiter() { return limiter; }
    Service::SM::ServiceManager& ServiceManager() { return services; }
    // Eden pauses the guest CPU while the host waits for a syncpoint; here guest threads run on.
    std::unique_lock<std::mutex> StallApplication() { return std::unique_lock{stall}; }
    void UnstallApplication() {}
    void SetNVDECActive(bool) {}

    Kernel::KProcess process;
    std::unique_ptr<Tegra::Host1x::Host1x> host1x;
    std::optional<Tegra::GPU> gpu;
    Service::SM::ServiceManager services;

private:
    Kernel::KernelCore kernel;
    Timing::CoreTiming timing;
    PerfStats perf;
    Core::SpeedLimiter limiter;
    std::mutex stall;
};
} // namespace Core
