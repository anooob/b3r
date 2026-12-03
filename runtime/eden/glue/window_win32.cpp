// SPDX-License-Identifier: GPL-3.0-or-later
// Game window (Win32). The window lives on its own thread, which pumps its messages.
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <format>
#include <mutex>
#include <thread>

#include <windows.h>

#include "common/frontend/graphics_context.h"
#include "glue.h"

namespace b3 {
namespace {

class Win32Window final : public Core::Frontend::EmuWindow {
public:
    Win32Window(int width, int height) {
        std::unique_lock lk{m};
        std::thread([this, width, height] { Run(width, height); }).detach();
        cv.wait(lk, [this] { return done; });
        if (hwnd) {
            window_info.type = Core::Frontend::WindowSystemType::Windows;
            window_info.render_surface = hwnd;
        }
    }
    ~Win32Window() override = default;

    bool Valid() const { return hwnd != nullptr; }
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override { return shown; }

private:
    static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        switch (msg) {
        case WM_SIZE:
            if (self) {
                self->shown = wp != SIZE_MINIMIZED;
                if (LOWORD(lp) && HIWORD(lp)) {
                    self->UpdateCurrentFramebufferLayout(LOWORD(lp), HIWORD(lp));
                }
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER: { // once per second
            wchar_t title[64];
            const u32 fps = g_game_frames.exchange(0);
            swprintf_s(title, L"b3port - %u fps", fps);
            SetWindowTextW(h, title);
            static const bool log_fps = std::getenv("B3_FPS") != nullptr;
            if (log_fps) {
                g_host.log(std::format("[fps] {}", fps).c_str());
            }
            return 0;
        }
        case WM_CLOSE:
            g_host.quit();
            return 0;
        default:
            return DefWindowProcW(h, msg, wp, lp);
        }
    }

    void Run(int width, int height) {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        WNDCLASSW wc{};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.lpszClassName = L"b3port";
        RegisterClassW(&wc);
        RECT r{0, 0, width, height};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        HWND h = CreateWindowExW(0, wc.lpszClassName, L"b3port", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                 r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        if (h) {
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            UpdateCurrentFramebufferLayout(width, height);
            ShowWindow(h, SW_SHOWNORMAL);
            SetTimer(h, 1, 1000, nullptr);
        }
        {
            std::scoped_lock lk{m};
            hwnd = h;
            done = true;
        }
        cv.notify_all();
        MSG msg;
        while (h && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    HWND hwnd = nullptr;
    std::atomic<bool> shown{true};
};

} // namespace

Core::Frontend::EmuWindow* CreateGameWindow(int width, int height) {
    auto* w = new Win32Window(width, height);
    return w->Valid() ? w : nullptr;
}

} // namespace b3
