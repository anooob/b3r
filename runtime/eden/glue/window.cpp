// SPDX-License-Identifier: GPL-3.0-or-later
// The game window as Eden's renderer sees it. The runtime owns the real window (SDL3) and its
// events; this only wraps the native handles it passes in B3GpuHost::window.
#include <atomic>

#include "common/frontend/graphics_context.h"
#include "glue.h"

namespace b3 {
namespace {

class HostWindow final : public Core::Frontend::EmuWindow {
public:
    explicit HostWindow(const B3GpuWindow& w) {
        using Core::Frontend::WindowSystemType;
        switch (w.system) {
        case B3GPU_WINDOW_WIN32: window_info.type = WindowSystemType::Windows; break;
        case B3GPU_WINDOW_X11: window_info.type = WindowSystemType::X11; break;
        case B3GPU_WINDOW_WAYLAND: window_info.type = WindowSystemType::Wayland; break;
        default: window_info.type = WindowSystemType::Headless; break;
        }
        window_info.display_connection = w.display;
        window_info.render_surface = w.surface;
        window_info.render_surface_scale = w.scale > 0 ? w.scale : 1.0f;
        Resize(w.width, w.height);
    }

    bool Valid() const { return window_info.render_surface != nullptr; }
    void Resize(int width, int height) {
        if (width > 0 && height > 0) {
            UpdateCurrentFramebufferLayout(static_cast<u32>(width), static_cast<u32>(height));
        }
    }
    void SetShown(bool s) { shown = s; }

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override { return shown; }

private:
    std::atomic<bool> shown{true};
};

HostWindow* g_window; // never destroyed, like the system

} // namespace

Core::Frontend::EmuWindow* CreateGameWindow(const B3GpuWindow& w) {
    auto* win = new HostWindow(w);
    if (!win->Valid()) {
        delete win;
        return nullptr;
    }
    g_window = win;
    return win;
}

} // namespace b3

extern "C" void b3gpu_window_resized(int width, int height) {
    if (b3::g_window) {
        b3::g_window->Resize(width, height);
    }
}

extern "C" void b3gpu_window_shown(int shown) {
    if (b3::g_window) {
        b3::g_window->SetShown(shown != 0);
    }
}
