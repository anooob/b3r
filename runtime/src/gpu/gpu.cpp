// Connects the GPU library (b3gpu) to guest memory, events and logging.
#include "gpu.hpp"

#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "../memory.hpp"
#include "../platform.hpp"
#include "../runtime.hpp"

namespace rt {

void gpu_start() {
    static std::once_flag once;
    std::call_once(once, [] {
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
        h.log = [](const char* m) { log("%s", m); };
        h.window = platform_window();
        h.resolution_scale = config().settings.resolution_scale;
        h.anti_aliasing = int(config().settings.anti_aliasing);  // same order as B3GPU_AA_*
        h.scaling_filter = int(config().settings.scaling_filter);  // same order as B3GPU_FILTER_*
        memory().set_write_handler([](uint64_t page) { b3gpu_guest_write(page); });
        if (!b3gpu_init(&h)) fatal(current_cpu(), "GPU start-up failed");
        platform_gpu_ready();
        log("[gpu] started");
    });
}

}  // namespace rt
