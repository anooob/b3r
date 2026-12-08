// SPDX-License-Identifier: GPL-3.0-or-later
// Implements what Eden's video_core needs from "the system" on top of the runtime:
// guest memory, CPU write tracking, clocks, and start-up.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include "b3gpu_interface.h"  // B3GPU_INTERFACE_ID, B3_EDEN_COMMIT (written by runtime/eden/CMakeLists.txt)

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scratch_buffer.h"
#include "common/settings.h"
#include "common/cpu_features.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/service/kernel_helpers.h"
#include "glue.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "video_core/video_core.h"

namespace b3 {
B3GpuHost g_host{};

namespace {
Core::Frontend::EmuWindow* g_window; // never destroyed, like the system
bool g_ready = false;
} // namespace

Core::System& System() {
    static auto* s = new Core::System; // never destroyed: GPU threads run until the process exits
    return *s;
}
} // namespace b3

using b3::g_host;

// ------------------------------------------------------------------ slow-frame profiler
// Timed GPU-side work (patched into Eden, see CMakeLists.txt) goes to b3port's profiler as a log
// line it recognises: "[prof] <start ns> <end ns> <what>", on the steady clock both sides read.
extern "C" unsigned long long b3_prof_now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

extern "C" void b3_prof_note(const char* what, unsigned long long start, unsigned long long end) {
    static const bool on = [] {
        const char* v = std::getenv("B3_PROFILE");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    if (!on || end - start < 1000000 || !g_host.log) {
        return;
    }
    char msg[128];
    std::snprintf(msg, sizeof(msg), "[prof] %llu %llu %s", start, end, what);
    g_host.log(msg);
}

// ------------------------------------------------------------------ guest memory
namespace Core::Memory {
namespace {
u64 A(Common::ProcessAddress a) {
    return GetInteger(a);
}
} // namespace

// The GPU must use the always-writable view. Pages outside its window are reported as unmapped.
u8* Memory::GetPointerSilent(Common::ProcessAddress vaddr) {
    return g_host.phys_ptr(A(vaddr));
}
u8* Memory::GetSpan(VAddr addr, std::size_t) {
    return g_host.phys_ptr(addr);
}
bool Memory::ReadBlock(Common::ProcessAddress src, void* dst, std::size_t size) {
    std::memcpy(dst, g_host.guest_base + A(src), size);
    return true;
}
bool Memory::ReadBlockUnsafe(Common::ProcessAddress src, void* dst, std::size_t size) {
    return ReadBlock(src, dst, size);
}
bool Memory::WriteBlock(Common::ProcessAddress dst, const void* src, std::size_t size) {
    std::memcpy(g_host.guest_base + A(dst), src, size);
    return true;
}
bool Memory::WriteBlockUnsafe(Common::ProcessAddress dst, const void* src, std::size_t size) {
    return WriteBlock(dst, src, size);
}
bool Memory::ZeroBlock(Common::ProcessAddress dst, std::size_t size) {
    std::memset(g_host.guest_base + A(dst), 0, size);
    return true;
}
void Memory::Write32(Common::ProcessAddress addr, u32 data) {
    std::memcpy(g_host.guest_base + A(addr), &data, sizeof data);
}
void Memory::RasterizerMarkRegionCached(Common::ProcessAddress vaddr, u64 size, bool cached) {
    if (A(vaddr) != 0) {
        g_host.mark_cached(A(vaddr), size, cached);
    }
}
} // namespace Core::Memory

// ------------------------------------------------------------------ system
namespace Core {
const u8* System::DeviceMemoryBase() {
    return g_host.phys_base;
}

u64 System::GPUTicks() {
    return Common::g_wall_clock.GetGPUTick();
}

void System::GatherGPUDirtyMemory(std::function<void(PAddr, size_t)>& callback) {
    struct Ctx {
        std::function<void(PAddr, size_t)>& cb;
        Common::ScratchBuffer<u32> scratch;
        Tegra::MaxwellDeviceMemoryManager& mm;
    } ctx{callback, {}, host1x->MemoryManager()};
    g_host.collect_lifted(
        [](void* user, uint64_t addr, uint64_t size) { // never crosses a page
            auto& c = *static_cast<Ctx*>(user);
            const u64 offset = addr & Core::DEVICE_PAGEMASK;
            c.mm.ApplyOpOnPAddr(addr - offset, c.scratch, [&](DAddr d) {
                if (d >= Core::DEVICE_PAGESIZE) { // 0: not mapped on the device any more
                    c.cb(d + offset, size);
                }
            });
        },
        &ctx);
}
} // namespace Core

// ------------------------------------------------------------------ events
namespace Kernel {
KEvent::KEvent() {
    readable.host = g_host.event_create();
}
KEvent::~KEvent() {
    g_host.event_destroy(readable.host);
}
void KEvent::Signal(KernelCore&) {
    g_host.event_signal(readable.host);
}
void KEvent::Clear(KernelCore&) {
    g_host.event_clear(readable.host);
}
} // namespace Kernel

namespace Service::KernelHelpers {
ServiceContext::ServiceContext(Core::System& system, std::string) : kernel{system.Kernel()} {}
ServiceContext::~ServiceContext() = default;
Kernel::KEvent* ServiceContext::CreateEvent(std::string&&) {
    return new Kernel::KEvent;
}
void ServiceContext::CloseEvent(Kernel::KEvent* event) {
    delete event;
}
} // namespace Service::KernelHelpers

// ------------------------------------------------------------------ entry points
extern "C" const char* b3gpu_interface_id(void) { return B3GPU_INTERFACE_ID; }
extern "C" const char* b3gpu_eden_commit(void) { return B3_EDEN_COMMIT; }

extern "C" int b3gpu_init(const B3GpuHost* host) {
    using namespace Common::FS;
    g_host = *host;
    const std::filesystem::path root{std::u8string(reinterpret_cast<const char8_t*>(host->data_dir))};
    const auto set = [&](EdenPath which, const char* name) {
        const auto dir = root / "gpu" / name;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        SetEdenPath(which, dir);
    };
    set(EdenPath::EdenDir, "");
    set(EdenPath::LogDir, "log");
    set(EdenPath::ShaderDir, "shader");
    set(EdenPath::DumpDir, "dump");
    set(EdenPath::CacheDir, "cache");

    auto& v = Settings::values;
    v.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
    if (const char* r = std::getenv("B3_RENDERER"); r && std::strcmp(r, "null") == 0) {
        v.renderer_backend.SetValue(Settings::RendererBackend::Null);
    }
    // Not worth it: the file is rewritten in place, so a killed process can leave a torn one for the driver to load.
    v.use_vulkan_driver_pipeline_cache.SetValue(false);
    v.memory_layout_mode.SetValue(Settings::MemoryLayout::Memory_8Gb); // 33-bit physical window
    v.nvdec_emulation.SetValue(Settings::NvdecEmulation::Cpu); // video on the CPU, never a GPU decoder
    {
        // Render resolution from settings.ini; applied by VideoCore::CreateGPU (UpdateRescalingInfo).
        using R = Settings::ResolutionSetup;
        static constexpr std::pair<float, R> scales[] = {{0.5f, R::Res1_2X}, {0.75f, R::Res3_4X}, {1.0f, R::Res1X},
                                                         {1.5f, R::Res3_2X}, {2.0f, R::Res2X},  {3.0f, R::Res3X},
                                                         {4.0f, R::Res4X}};
        R setup = R::Res1X;
        for (const auto& [scale, r] : scales) {
            if (host->resolution_scale == scale) {
                setup = r;
            }
        }
        v.resolution_setup.SetValue(setup);
    }
    switch (host->anti_aliasing) { // the present pass reads it every frame
    case B3GPU_AA_FXAA: v.anti_aliasing.SetValue(Settings::AntiAliasing::Fxaa); break;
    case B3GPU_AA_SMAA: v.anti_aliasing.SetValue(Settings::AntiAliasing::Smaa); break;
    default: v.anti_aliasing.SetValue(Settings::AntiAliasing::None); break;
    }
    {
        // Eden's own default is nearest neighbour, which drops pixels when shrinking a supersampled frame.
        using F = Settings::ScalingFilter;
        F f = F::Area;
        switch (host->scaling_filter) {
        case B3GPU_FILTER_BILINEAR: f = F::Bilinear; break;
        case B3GPU_FILTER_BICUBIC: f = F::Bicubic; break;
        case B3GPU_FILTER_LANCZOS: f = F::Lanczos; break;
        case B3GPU_FILTER_FSR: f = F::Fsr; break;
        case B3GPU_FILTER_NEAREST: f = F::NearestNeighbor; break;
        default: break;
        }
        v.scaling_filter.SetValue(f);
    }
    // Pipelines are compiled by worker threads; with this on, a draw whose pipeline is not ready
    // is skipped (Eden still waits where skipping would lose data: small targets, memory writes).
    v.use_asynchronous_shaders.SetValue(host->async_shaders != 0);
    if (const char* d = std::getenv("B3_GPU_DEBUG"); d && *d == '1') {
        v.renderer_debug.SetValue(true); // Vulkan validation layer, if installed
    }
    const char* gpu_log = std::getenv("B3_GPU_LOG");
    if (gpu_log) {
        v.log_filter.SetValue(gpu_log); // for example "*:Info Service.NVDRV:Debug"
        v.log_flush_line.SetValue(true); // every line reaches the file, even if the process is killed
    }
    // Eden writes each log line on the thread that logs it (GPU thread, shader compilers), to the
    // console and the file. Never initialised, its log calls do nothing.
    if (host->logging || gpu_log) {
        Common::Log::Initialize();
        Common::Log::SetColorConsoleBackendEnabled(true);
        Common::Log::Start();
    }

    b3::g_window = b3::CreateGameWindow(host->window);
    if (!b3::g_window) {
        g_host.log("[gpu] no game window to render into");
        return 0;
    }
    auto& system = b3::System();
    system.process.program_id = host->program_id;
    system.host1x = std::make_unique<Tegra::Host1x::Host1x>(system);
    VideoCore::CreateGPU(system.gpu, *b3::g_window, system);
    if (!system.gpu) {
        g_host.log("[gpu] cannot create the renderer (see the log above)");
        return 0;
    }
    system.gpu->Start();
    if (v.use_disk_shader_cache.GetValue()) {
        // Builds every pipeline in gpu/shader/<title>/vulkan.bin before the game starts, so pipelines
        // seen in earlier runs do not compile (and stutter) in play.
        const auto t0 = std::chrono::steady_clock::now();
        std::atomic<size_t> total{0};
        system.gpu->Renderer().ReadRasterizer()->LoadDiskResources(
            host->program_id, {}, [&total](VideoCore::LoadCallbackStage, size_t, size_t count) { total = count; });
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        char msg[160];
        std::snprintf(msg, sizeof(msg), "[gpu] shader cache: %zu pipelines built in %.1f s", total.load(), s);
        g_host.log(msg);
    }
    b3::StartServices();
    b3::g_ready = true;
    return 1;
}

extern "C" void b3gpu_guest_write(uint64_t page) {
    if (!b3::g_ready) {
        return;
    }
    auto& system = b3::System();
    auto& gpu = system.GPU();
    thread_local Common::ScratchBuffer<u32> scratch;
    system.Host1x().MemoryManager().ApplyOpOnPAddr(page, scratch, [&](DAddr d) {
        if (d < Core::DEVICE_PAGESIZE) {
            return; // not mapped on the device any more
        }
        // As Eden's own memory does on a write to a cached page. Buffers that hold data the GPU
        // wrote are left alone here: the written bytes reach them through GatherGPUDirtyMemory.
        // Invalidating the whole page would replace the GPU's results in the rest of it with the
        // stale guest copy (OnCPURead does not download buffers first), which showed as an unlit
        // band for one frame.
        (void)gpu.OnCPUWrite(d, Core::DEVICE_PAGESIZE);
    });
}
