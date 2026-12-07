// vi:m / vi:s / vi:u - display services.
//
// The application opens a display, creates or opens a layer (receiving a parcel that
// names a binder object for the layer's buffer queue) and talks to that queue with
// binder transactions through IHOSBinderDriver. Layers, buffer queues and composition
// are Eden's, in the GPU library (gpu/b3gpu.h).
#include "../gpu/gpu.hpp"
#include "../ipc.hpp"
#include "../platform.hpp"
#include "../profile.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

constexpr uint32_t R_VI_NOT_FOUND = 0xE72;  // module 114 (vi), description 7

std::shared_ptr<KEvent> vsync_event() {
    static void* box = [] {
        void* b = new std::shared_ptr<KEvent>(std::make_shared<KEvent>());
        kernel().unlocked([&] {
            gpu_start();
            b3gpu_vi_link_vsync(b);
        });
        return b;
    }();
    return gpu_event(box);
}

// Parcel describing the layer's native window: header + flattened binder reference.
std::vector<uint8_t> native_window_parcel(int32_t binder_id) {
    std::vector<uint8_t> p(0x10 + 0x28 + 4, 0);  // the trailing word is the object table: one object at data offset 0
    auto w32 = [&](size_t off, uint32_t v) { std::memcpy(p.data() + off, &v, 4); };
    w32(0x00, 0x28);         // data size
    w32(0x04, 0x10);         // data offset
    w32(0x08, 4);            // objects size
    w32(0x0C, 0x10 + 0x28);  // objects offset
    w32(0x10, 2);            // binder object type
    w32(0x14, 1);            // process id
    w32(0x18, (uint32_t)binder_id);
    std::memcpy(p.data() + 0x28, "dispdrv", 8);
    return p;
}

class HOSBinderDriver : public ServiceObject {
public:
    HOSBinderDriver() : ServiceObject("vi:IHOSBinderDriver") {
        auto transact = [](IpcCtx& c) {
            int32_t id = c.pop<int32_t>();
            uint32_t code = c.pop<uint32_t>(), flags = c.pop<uint32_t>();
            auto in = c.read_in(0);
            if (code == 7) {  // QueueBuffer
                platform_frame_queued();
                if (prof::g_on) prof::frame();
            }
            std::vector<uint8_t> out(c.out_buf(0).size);
            kernel().unlocked([&] {  // DequeueBuffer can wait for the compositor
                b3gpu_binder_transact(id, code, in.data(), in.size(), out.data(), out.size(), flags);
            });
            if (!out.empty()) c.write_out(0, out.data(), out.size());
        };
        on(0, "TransactParcel", transact);
        on(3, "TransactParcelAuto", transact);
        on(1, "AdjustRefcount", [](IpcCtx& c) {
            int32_t id = c.pop<int32_t>(), delta = c.pop<int32_t>(), type = c.pop<int32_t>();
            b3gpu_binder_adjust_refcount(id, delta, type);
        });
        on(2, "GetNativeHandle", [](IpcCtx& c) {
            int32_t id = c.pop<int32_t>();
            void* ev = b3gpu_binder_native_handle(id, c.pop<uint32_t>());
            if (ev) c.copy_out.push_back(kernel().new_handle(gpu_event(ev)));
            else c.result = R_VI_NOT_FOUND;
        });
    }
};

void set_visibility(IpcCtx& c) {
    bool visible = c.pop<uint8_t>() & 1;
    uint64_t layer = c.pop<uint64_t>();
    kernel().unlocked([&] { b3gpu_vi_set_layer_visible(layer, visible); });
}

class SystemDisplayService : public ServiceObject {
public:
    SystemDisplayService() : ServiceObject("vi:ISystemDisplayService") {
        on(1200, "GetZOrderCountMin", [](IpcCtx& c) { c.push<uint64_t>(0); });
        on(1202, "GetZOrderCountMax", [](IpcCtx& c) { c.push<uint64_t>(255); });
        on(2205, "SetLayerZ", [](IpcCtx& c) {
            uint64_t layer = c.pop<uint64_t>();
            int64_t z = c.pop<int64_t>();
            kernel().unlocked([&] { b3gpu_vi_set_layer_z(layer, (int32_t)z); });
        });
        on(2207, "SetLayerVisibility", set_visibility);
        stub(3200, "GetDisplayMode");
    }
};

class ManagerDisplayService : public ServiceObject {
public:
    ManagerDisplayService() : ServiceObject("vi:IManagerDisplayService") {
        on(2010, "CreateManagedLayer", [](IpcCtx& c) {
            uint64_t layer = 0;
            kernel().unlocked([&] {
                gpu_start();
                layer = b3gpu_vi_create_layer();
            });
            c.push<uint64_t>(layer);
        });
        on(2011, "DestroyManagedLayer", [](IpcCtx& c) {
            uint64_t layer = c.pop<uint64_t>();
            kernel().unlocked([&] { b3gpu_vi_destroy_layer(layer); });
        });
        stub(6000, "AddToLayerStack");
        on(6002, "SetLayerVisibility", set_visibility);
    }
};

class ApplicationDisplayService : public ServiceObject {
public:
    ApplicationDisplayService() : ServiceObject("vi:IApplicationDisplayService") {
        on(100, "GetRelayService", [](IpcCtx& c) { c.push_object(std::make_shared<HOSBinderDriver>()); });
        on(101, "GetSystemDisplayService", [](IpcCtx& c) { c.push_object(std::make_shared<SystemDisplayService>()); });
        on(102, "GetManagerDisplayService", [](IpcCtx& c) { c.push_object(std::make_shared<ManagerDisplayService>()); });
        on(103, "GetIndirectDisplayTransactionService", [](IpcCtx& c) { c.push_object(std::make_shared<HOSBinderDriver>()); });
        on(1000, "ListDisplays", [](IpcCtx& c) {
            uint8_t info[0x60] = {};
            std::memcpy(info, "Default", 7);
            info[0x40] = 1;  // has layer limit
            uint64_t max_layers = 1, w = 1920, h = 1080;
            std::memcpy(info + 0x48, &max_layers, 8);
            std::memcpy(info + 0x50, &w, 8);
            std::memcpy(info + 0x58, &h, 8);
            c.write_out(0, info, sizeof info);
            c.push<uint64_t>(1);
        });
        on(1010, "OpenDisplay", [](IpcCtx& c) {
            char name[0x41] = {};
            for (int i = 0; i < 0x40; i++) name[i] = c.pop<char>();
            log("[vi] OpenDisplay(\"%s\")", name);
            c.push<uint64_t>(0);
        });
        on(1011, "OpenDefaultDisplay", [](IpcCtx& c) { c.push<uint64_t>(0); });
        stub(1020, "CloseDisplay");
        stub(1101, "SetDisplayEnabled");
        on(1102, "GetDisplayResolution", [](IpcCtx& c) {
            c.push<int64_t>(1920);
            c.push<int64_t>(1080);
        });
        auto open = [](IpcCtx& c, uint64_t layer) {  // returns the parcel size
            int32_t binder = 0;
            kernel().unlocked([&] { binder = b3gpu_vi_open_layer(layer); });
            log("[vi] layer %llu -> binder %d", (unsigned long long)layer, binder);
            if (!binder) c.result = R_VI_NOT_FOUND;
            auto p = native_window_parcel(binder);
            c.write_out(0, p.data(), p.size());
            return (uint64_t)p.size();
        };
        on(2020, "OpenLayer", [open](IpcCtx& c) {
            c.in_pos += 0x40;  // display name
            uint64_t layer = c.pop<uint64_t>();
            log("[vi] OpenLayer(%llu)", (unsigned long long)layer);
            c.push<uint64_t>(open(c, layer));
        });
        on(2021, "CloseLayer", [](IpcCtx& c) {
            uint64_t layer = c.pop<uint64_t>();
            kernel().unlocked([&] { b3gpu_vi_close_layer(layer); });
        });
        on(2030, "CreateStrayLayer", [open](IpcCtx& c) {
            uint64_t layer = 0;
            kernel().unlocked([&] {
                gpu_start();
                layer = b3gpu_vi_create_layer();
            });
            log("[vi] CreateStrayLayer -> %llu", (unsigned long long)layer);
            uint64_t size = open(c, layer);
            c.push<uint64_t>(layer);
            c.push<uint64_t>(size);
        });
        on(2031, "DestroyStrayLayer", [](IpcCtx& c) {
            uint64_t layer = c.pop<uint64_t>();
            kernel().unlocked([&] { b3gpu_vi_destroy_layer(layer); });
        });
        stub(2101, "SetLayerScalingMode");
        on(2102, "ConvertScalingMode", [](IpcCtx& c) { c.push<uint64_t>(c.pop<uint32_t>()); });
        on(5202, "GetDisplayVsyncEvent", [](IpcCtx& c) { c.copy_out.push_back(kernel().new_handle(vsync_event())); });
        on(5203, "GetDisplayVsyncEventForDebug", [](IpcCtx& c) { c.copy_out.push_back(kernel().new_handle(vsync_event())); });
    }
};

class RootService : public ServiceObject {
public:
    RootService(const char* n, uint32_t cmd) : ServiceObject(n) {
        on(cmd, "GetDisplayService", [](IpcCtx& c) { c.push_object(std::make_shared<ApplicationDisplayService>()); });
    }
};

const bool registered = [] {
    register_service("vi:u", [] { return std::make_shared<RootService>("vi:u", 0); });
    register_service("vi:s", [] { return std::make_shared<RootService>("vi:s", 1); });
    register_service("vi:m", [] { return std::make_shared<RootService>("vi:m", 2); });
    return true;
}();

}  // namespace
}  // namespace rt
