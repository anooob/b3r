// nvdrv - NVIDIA driver interface (device files + ioctls). The devices themselves are Eden's,
// in the GPU library (gpu/b3gpu.h); this file does the IPC part.
#include <cstdio>

#include "../gpu/gpu.hpp"
#include "../ipc.hpp"
#include "../profile.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

enum NvResult : uint32_t { kNvSuccess = 0, kNvNotSupported = 2, kNvFileOperationFailed = 0x3000F };

class NvDrv : public ServiceObject {
public:
    explicit NvDrv(const char* n) : ServiceObject(n) {
        on(0, "Open", [](IpcCtx& c) {
            auto b = c.read_in(0);
            std::string path((const char*)b.data(), strnlen((const char*)b.data(), b.size()));
            int32_t fd = -1;
            if (path != "/dev/nvhost-prof-gpu") kernel().unlocked([&] { fd = b3gpu_nv_open(path.c_str()); });
            log("[nvdrv] open %s -> fd %d", path.c_str(), fd);
            c.push<int32_t>(fd < 0 ? 0 : fd);
            c.push<uint32_t>(fd >= 0 ? kNvSuccess : path == "/dev/nvhost-prof-gpu" ? kNvNotSupported : kNvFileOperationFailed);
        });
        on(1, "Ioctl", [](IpcCtx& c) { ioctl(c, 1); });
        on(11, "Ioctl2", [](IpcCtx& c) { ioctl(c, 2); });
        on(12, "Ioctl3", [](IpcCtx& c) { ioctl(c, 3); });
        on(2, "Close", [](IpcCtx& c) {
            int32_t fd = c.pop<int32_t>();
            uint32_t r = 0;
            kernel().unlocked([&] { r = b3gpu_nv_close(fd); });
            c.push<uint32_t>(r);
        });
        on(3, "Initialize", [](IpcCtx& c) {
            kernel().unlocked([] {
                gpu_start();
                b3gpu_nv_initialize();
            });
            c.push<uint32_t>(kNvSuccess);
        });
        on(4, "QueryEvent", [](IpcCtx& c) {
            int32_t fd = c.pop<int32_t>();
            uint32_t id = c.pop<uint32_t>(), r = 0;
            void* ev = nullptr;
            kernel().unlocked([&] { r = b3gpu_nv_query_event(fd, id, &ev); });
            if (ev) c.copy_out.push_back(kernel().new_handle(gpu_event(ev)));
            else log("[nvdrv] QueryEvent(fd %d, event 0x%x) failed", fd, id);
            c.push<uint32_t>(r);
        });
        on(6, "GetStatus", [](IpcCtx& c) { c.push<uint32_t>(kNvSuccess); });
        on(8, "SetAruid", [](IpcCtx& c) { c.push<uint32_t>(kNvSuccess); });
        stub(9, "DumpGraphicsMemoryInfo");
        stub(13, "SetGraphicsFirmwareMemoryMarginEnabled");
    }

private:
    static void ioctl(IpcCtx& c, int kind) {
        int32_t fd = c.pop<int32_t>();
        uint32_t cmd = c.pop<uint32_t>(), r = 0;
        auto in = c.read_in(0), in2 = kind == 2 ? c.read_in(1) : std::vector<uint8_t>{};
        std::vector<uint8_t> out(c.out_buf(0).size), out2(kind == 3 ? c.out_buf(1).size : 0);
        if (prof::g_on) {  // which device and command, for the slow-frame log
            char what[48];
            std::snprintf(what, sizeof what, "Ioctl fd %d cmd 0x%08x", fd, cmd);
            prof::hold_begin("nvdrv", what);
        }
        kernel().unlocked([&] {  // submissions and syncpoint waits may block
            r = b3gpu_nv_ioctl(kind, fd, cmd, in.data(), in.size(), in2.data(), in2.size(), out.data(), out.size(),
                               out2.data(), out2.size());
        });
        if (g_trace) log("[nvdrv] ioctl%d fd %d cmd 0x%08x -> 0x%x", kind, fd, cmd, r);
        if (cmd >> 31) {  // direction: driver to client
            if (!out.empty()) c.write_out(0, out.data(), out.size());
            if (!out2.empty()) c.write_out(1, out2.data(), out2.size());
        }
        c.push<uint32_t>(r);
    }
};

const bool registered = [] {
    for (const char* n : {"nvdrv", "nvdrv:a", "nvdrv:s", "nvdrv:t"})
        register_service(n, [n] { return std::make_shared<NvDrv>(n); });
    return true;
}();

}  // namespace
}  // namespace rt
