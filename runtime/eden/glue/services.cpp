// SPDX-License-Identifier: GPL-3.0-or-later
// C entry points for Eden's nvdrv module and surface flinger. The layer bookkeeping follows
// Eden's core/hle/service/vi/container.cpp (SPDX-FileCopyrightText: yuzu Emulator Project,
// Eden Emulator Project).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "core/hle/kernel/k_event.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/nvnflinger/display.h"
#include "core/hle/service/nvnflinger/graphic_buffer_producer.h"
#include "core/hle/service/nvnflinger/hos_binder_driver_server.h"
#include "core/hle/service/nvnflinger/parcel.h"
#include "core/hle/service/nvnflinger/surface_flinger.h"
#include "glue.h"

using namespace Service;

namespace {
constexpr u64 kDisplay = 0;

struct LayerInfo {
    s32 consumer, producer;
    bool open;
};

std::shared_ptr<Nvidia::Module> g_nvdrv;
std::mutex g_nv_lock; // the device table; the devices lock themselves
Nvidia::NvCore::SessionId g_session;
bool g_session_open = false;

Nvnflinger::HosBinderDriverServer* g_binders;
Nvnflinger::SurfaceFlinger* g_flinger;
std::mutex g_vi_lock;
std::map<u64, LayerInfo> g_layers;
u64 g_next_layer = 1;
std::vector<void*> g_vsync_events;

// The swap interval of the last frame the game queued: how many 60 Hz vsyncs it is shown for.
std::atomic<int> g_swap_interval{1};
// A frame was queued (wakes the compositor when there is no frame-rate limit).
std::mutex g_queue_lock;
std::condition_variable g_queue_cv;
bool g_queued = false;

// Composes the display and signals the vsync events. The game shows a frame for its swap interval
// in compositions, and it may only queue more frames when a composition takes one, so the
// compositions set the frame rate:
//   - frames at swap interval 1 (the game's 60 fps mode, in which its speed follows the clock) are
//     composed at the frame-rate limit, or as soon as they are queued when there is none;
//   - at a longer swap interval (its 30 and 15 fps modes, some of which step the game a fixed
//     amount each frame) compositions stay at 60 Hz, so each frame is shown as long as on a Switch.
// The vsync events stay at 60 Hz, as on the Switch.
void VsyncThread() {
    using namespace std::chrono;
    const int limit = b3::g_host.frame_rate_limit;
    const nanoseconds vsync_period{1'000'000'000 / 60};
    auto next_vsync = steady_clock::now() + vsync_period, next_compose = next_vsync;
    for (;;) {
        const bool fast = g_swap_interval.load(std::memory_order::relaxed) <= 1;
        const nanoseconds period = !fast ? vsync_period : limit > 0 ? nanoseconds(1'000'000'000 / limit) : nanoseconds(0);
        if (period > nanoseconds(0)) {
            std::this_thread::sleep_until((std::min)(next_compose, next_vsync));
        } else {
            std::unique_lock lk{g_queue_lock};
            g_queue_cv.wait_until(lk, next_vsync, [] { return g_queued; });
        }
        auto now = steady_clock::now();
        bool compose = false;
        if (period == nanoseconds(0)) {
            std::scoped_lock lk{g_queue_lock};
            compose = g_queued || now >= next_vsync;
            g_queued = false;
        } else if (now >= next_compose) {
            compose = true;
            next_compose += period;
            if (next_compose < now - milliseconds(100)) {
                next_compose = now; // fell far behind (debugger, loading): do not try to catch up
            }
        }
        if (compose) {
            std::scoped_lock lk{g_vi_lock};
            s32 swap_interval = 1;
            f32 speed = 1.0f;
            g_flinger->ComposeDisplay(&swap_interval, &speed, kDisplay);
        }
        now = steady_clock::now();
        if (now >= next_vsync) {
            next_vsync += vsync_period;
            if (next_vsync < now - milliseconds(100)) {
                next_vsync = now;
            }
            std::scoped_lock lk{g_vi_lock};
            for (void* e : g_vsync_events) {
                b3::g_host.event_signal(e);
            }
        }
    }
}
} // namespace

void b3::StartServices() {
    auto& system = b3::System();
    g_nvdrv = std::make_shared<Nvidia::Module>(system);
    system.ServiceManager().nvdrv = std::make_shared<Nvidia::NVDRV>(system, g_nvdrv, "nvdrv:s");
    g_binders = new Nvnflinger::HosBinderDriverServer;
    g_flinger = new Nvnflinger::SurfaceFlinger(system, *g_binders);
    g_flinger->AddDisplay(kDisplay);
    std::thread(VsyncThread).detach();
}

// ------------------------------------------------------------------ nvdrv
extern "C" {

void b3gpu_nv_initialize(void) {
    std::scoped_lock lk{g_nv_lock};
    if (!g_session_open) {
        g_session = g_nvdrv->GetContainer().OpenSession(&b3::System().process);
        g_session_open = true;
    }
}

int32_t b3gpu_nv_open(const char* path) {
    std::scoped_lock lk{g_nv_lock};
    return g_nvdrv->Open(path, g_session);
}

uint32_t b3gpu_nv_close(int32_t fd) {
    std::scoped_lock lk{g_nv_lock};
    return static_cast<u32>(g_nvdrv->Close(fd));
}

uint32_t b3gpu_nv_ioctl(int kind, int32_t fd, uint32_t cmd, const uint8_t* in, size_t in_size, const uint8_t* in2,
                        size_t in2_size, uint8_t* out, size_t out_size, uint8_t* out2, size_t out2_size) {
    const Nvidia::Ioctl c{.raw = cmd};
    const std::span<const u8> i{in, in_size};
    const std::span<u8> o{out, out_size};
    switch (kind) {
    case 2:
        return static_cast<u32>(g_nvdrv->Ioctl2(fd, c, i, {in2, in2_size}, o));
    case 3:
        return static_cast<u32>(g_nvdrv->Ioctl3(fd, c, i, o, {out2, out2_size}));
    default:
        return static_cast<u32>(g_nvdrv->Ioctl1(fd, c, i, o));
    }
}

uint32_t b3gpu_nv_query_event(int32_t fd, uint32_t event_id, void** event) {
    std::scoped_lock lk{g_nv_lock};
    Kernel::KEvent* e = nullptr;
    const auto r = g_nvdrv->QueryEvent(fd, event_id, e);
    *event = e ? e->GetReadableEvent().host : nullptr;
    return static_cast<u32>(r);
}

// ------------------------------------------------------------------ vi
uint64_t b3gpu_vi_create_layer(void) {
    std::scoped_lock lk{g_vi_lock};
    LayerInfo l{};
    g_flinger->CreateBufferQueue(&l.consumer, &l.producer);
    g_flinger->CreateLayer(l.consumer);
    g_layers[g_next_layer] = l;
    return g_next_layer++;
}

int32_t b3gpu_vi_open_layer(uint64_t layer) {
    std::scoped_lock lk{g_vi_lock};
    const auto it = g_layers.find(layer);
    if (it == g_layers.end()) {
        return 0;
    }
    if (!it->second.open) {
        it->second.open = true;
        g_flinger->AddLayerToDisplayStack(kDisplay, it->second.consumer);
    }
    return it->second.producer;
}

int b3gpu_vi_close_layer(uint64_t layer) {
    std::scoped_lock lk{g_vi_lock};
    const auto it = g_layers.find(layer);
    if (it == g_layers.end() || !it->second.open) {
        return 0;
    }
    it->second.open = false;
    g_flinger->RemoveLayerFromDisplayStack(kDisplay, it->second.consumer);
    return 1;
}

int b3gpu_vi_destroy_layer(uint64_t layer) {
    b3gpu_vi_close_layer(layer);
    std::scoped_lock lk{g_vi_lock};
    const auto it = g_layers.find(layer);
    if (it == g_layers.end()) {
        return 0;
    }
    g_flinger->DestroyLayer(it->second.consumer);
    g_flinger->DestroyBufferQueue(it->second.consumer, it->second.producer);
    g_layers.erase(it);
    return 1;
}

int b3gpu_vi_set_layer_visible(uint64_t layer, int visible) {
    std::scoped_lock lk{g_vi_lock};
    const auto it = g_layers.find(layer);
    if (it == g_layers.end()) {
        return 0;
    }
    g_flinger->SetLayerVisibility(it->second.consumer, visible != 0);
    return 1;
}

int b3gpu_vi_set_layer_z(uint64_t layer, int32_t z) {
    std::scoped_lock lk{g_vi_lock};
    const auto it = g_layers.find(layer);
    if (it == g_layers.end()) {
        return 0;
    }
    if (const auto l = g_flinger->FindLayer(it->second.consumer)) {
        l->z_index = z;
    }
    return 1;
}

void b3gpu_vi_link_vsync(void* event) {
    std::scoped_lock lk{g_vi_lock};
    if (std::find(g_vsync_events.begin(), g_vsync_events.end(), event) == g_vsync_events.end()) {
        g_vsync_events.push_back(event);
    }
}

// ------------------------------------------------------------------ binder
void b3gpu_binder_transact(int32_t id, uint32_t code, const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size,
                           uint32_t flags) {
    if (const auto binder = g_binders->TryGetBinder(id)) {
        binder->Transact(code, {in, in_size}, {out, out_size}, flags);
    }
    if (code == 7) { // QueueBuffer: note the frame's swap interval (see VsyncThread)
        android::InputParcel parcel{std::span<const u8>(in, in_size)};
        parcel.Read<s32>(); // slot
        const android::QueueBufferInput input{parcel};
        const s32 interval = input.swap_interval;
        g_swap_interval.store(interval >= 1 && interval <= 4 ? interval : 1, std::memory_order::relaxed);
        {
            std::scoped_lock lk{g_queue_lock};
            g_queued = true;
        }
        g_queue_cv.notify_one();
    }
}

void b3gpu_binder_adjust_refcount(int32_t id, int32_t delta, int32_t type) {
    g_binders->AdjustRefcount(id, delta, type == 1);
}

void* b3gpu_binder_native_handle(int32_t id, uint32_t type) {
    const auto binder = g_binders->TryGetBinder(id);
    const auto handle = binder ? binder->GetNativeHandle(type) : nullptr;
    return handle ? handle->host : nullptr;
}

} // extern "C"
