// Connects the GPU library (b3gpu) to guest memory, events and logging.
#include "gpu.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "../memory.hpp"
#include "b3gpu_interface.h"  // B3GPU_INTERFACE_ID (written by runtime/CMakeLists.txt)
#include "../platform.hpp"
#include "../profile.hpp"
#include "../runtime.hpp"

namespace rt {

// b3gpu.dll must be built for this runtime's b3gpu.h (runtime/cmake/b3gpu_interface.cmake).
static void check_gpu_library() {
    const char* theirs = b3gpu_interface_id();
    if (std::strcmp(theirs, B3GPU_INTERFACE_ID) != 0)
        fatal(current_cpu(),
              "b3gpu.dll was built for another version of the port (interface %s, this b3port needs %s). Use the b3gpu.dll "
              "that came with this b3port, or rebuild it: python tools/build_eden.py",
              theirs, B3GPU_INTERFACE_ID);
    log("[gpu] b3gpu interface %s, Eden %.12s", theirs, b3gpu_eden_commit());
}

void gpu_start() {
    static std::once_flag once;
    std::call_once(once, [] {
        check_gpu_library();
        static B3GpuHost h{};
        h.guest_base = memory().base();
        h.phys_base = memory().phys_base();
        h.data_dir = config().data_dir.c_str();
        h.program_id = config().program_id;
        h.phys_ptr = [](uint64_t a) -> uint8_t* {
            uint8_t* p = memory().phys_ptr(a);
            if (!p) log("[gpu] guest page 0x%llx is not mapped in the GPU-visible window", (unsigned long long)a);
            return p;
        };
        h.mark_cached = [](uint64_t a, uint64_t n, int cached) { memory().mark_cached(a, n, cached != 0); };
        h.collect_lifted = [](void (*f)(void*, uint64_t, uint64_t), void* user) {
            memory().collect_lifted([&](uint64_t addr, uint64_t size) { f(user, addr, size); });
        };
        h.event_create = []() -> void* { return new std::shared_ptr<KEvent>(std::make_shared<KEvent>()); };
        h.event_destroy = [](void* e) { delete static_cast<std::shared_ptr<KEvent>*>(e); };
        h.event_signal = [](void* e) { kernel().signal_async(*gpu_event(e)); };
        h.event_clear = [](void* e) { gpu_event(e)->sig = false; };
        h.log = [](const char* m) {
            unsigned long long t0, t1;
            int n = 0;
            if (std::sscanf(m, "[prof] %llu %llu %n", &t0, &t1, &n) == 2 && n)  // see profile.hpp
                prof::event(m + n, nullptr, prof::from_steady(t0), prof::from_steady(t1));
            else
                log("%s", m);
        };
        h.window = platform_window();
        h.resolution_scale = config().settings.resolution_scale;
        h.anti_aliasing = int(config().settings.anti_aliasing);  // same order as B3GPU_AA_*
        h.scaling_filter = int(config().settings.scaling_filter);  // same order as B3GPU_FILTER_*
        h.async_shaders = config().settings.async_shaders ? 1 : 0;
        h.frame_rate_limit = config().settings.frame_rate_limit;
        h.logging = log_enabled() ? 1 : 0;
        memory().set_write_handler([](uint64_t page) { b3gpu_guest_write(page); });
        if (!b3gpu_init(&h)) fatal(current_cpu(), "GPU start-up failed");
        platform_gpu_ready();
        log("[gpu] started");
    });
}

}  // namespace rt
