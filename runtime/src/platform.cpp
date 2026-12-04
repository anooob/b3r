// Platform layer on SDL3. A dedicated thread initialises SDL, creates the window and pumps its
// events for the life of the process; Vulkan renders into the window from the GPU library's own
// threads, through the native handles passed in B3GpuHost::window.
#include "platform.hpp"

#include <SDL3/SDL.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "input.hpp"
#include "runtime.hpp"

namespace rt {
namespace {

std::mutex g_lock;
std::condition_variable g_cv;
bool g_up = false;  // the platform thread has finished starting (with or without a window)
B3GpuWindow g_window{};

std::atomic<bool> g_gpu{false};
std::atomic<int> g_width{0}, g_height{0};
std::atomic<bool> g_minimized{false};
std::atomic<uint32_t> g_frames{0};

bool env_on(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && *v != '0';
}

B3GpuWindow describe(SDL_Window* w) {
    B3GpuWindow d{};
    const SDL_PropertiesID p = SDL_GetWindowProperties(w);
    if (void* hwnd = SDL_GetPointerProperty(p, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr)) {
        d.system = B3GPU_WINDOW_WIN32;
        d.surface = hwnd;
    } else if (void* wl = SDL_GetPointerProperty(p, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)) {
        d.system = B3GPU_WINDOW_WAYLAND;
        d.display = wl;
        d.surface = SDL_GetPointerProperty(p, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    } else if (void* x11 = SDL_GetPointerProperty(p, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr)) {
        d.system = B3GPU_WINDOW_X11;
        d.display = x11;
        d.surface = reinterpret_cast<void*>(
            static_cast<uintptr_t>(SDL_GetNumberProperty(p, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)));
    }
    d.scale = SDL_GetWindowDisplayScale(w);
    SDL_GetWindowSizeInPixels(w, &d.width, &d.height);
    return d;
}

SDL_DisplayID pick_display(int index) {
    int n = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&n);
    const SDL_DisplayID id = ids && index >= 0 && index < n ? ids[index] : SDL_GetPrimaryDisplay();
    SDL_free(ids);
    return id;
}

// The mode for exclusive fullscreen from the settings: the requested size and refresh rate, or the
// closest the display offers; the desktop's mode when none is set or nothing matches.
bool fullscreen_mode(SDL_DisplayID display, const b3::Settings& s, SDL_DisplayMode& mode) {
    if (s.fullscreen_width > 0 && s.fullscreen_height > 0 &&
        SDL_GetClosestFullscreenDisplayMode(display, s.fullscreen_width, s.fullscreen_height, s.fullscreen_refresh, true,
                                            &mode))
        return true;
    if (const SDL_DisplayMode* d = SDL_GetDesktopDisplayMode(display)) {
        mode = *d;
        return true;
    }
    return false;
}

// Fullscreen as the settings ask (exclusive or borderless), or back to a window.
void set_fullscreen(SDL_Window* w, bool on) {
    const b3::Settings& s = config().settings;
    if (on) {
        SDL_DisplayMode mode{};
        const bool exclusive = s.display_mode == b3::DisplayMode::Fullscreen &&
                               fullscreen_mode(SDL_GetDisplayForWindow(w), s, mode);
        // A null mode is borderless: a window covering the display at the desktop's resolution.
        if (!SDL_SetWindowFullscreenMode(w, exclusive ? &mode : nullptr))
            log("[platform] cannot set the fullscreen mode: %s", SDL_GetError());
        else if (exclusive)
            log("[platform] exclusive fullscreen %dx%d @ %g Hz", mode.w, mode.h, mode.refresh_rate);
    }
    SDL_SetWindowFullscreen(w, on);
    SDL_SyncWindow(w);
    on ? SDL_HideCursor() : SDL_ShowCursor();
}

SDL_Window* create_window() {
    const b3::Settings& s = config().settings;
    const SDL_DisplayID display = pick_display(s.display);
    const SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetStringProperty(p, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "b3port");
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, s.window_width);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, s.window_height);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);  // shown once in its final mode
    SDL_Window* w = SDL_CreateWindowWithProperties(p);
    SDL_DestroyProperties(p);
    if (!w) return nullptr;
    // B3_FULLSCREEN=1 still works without a settings file (borderless, as before).
    if (s.display_mode != b3::DisplayMode::Windowed || env_on("B3_FULLSCREEN")) set_fullscreen(w, true);
    SDL_ShowWindow(w);
    SDL_SyncWindow(w);
    return w;
}

void handle(SDL_Window* w, const SDL_Event& e) {
    switch (e.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        log("[rt] window closed");
        std::fflush(nullptr);
        std::_Exit(0);
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        g_width = e.window.data1, g_height = e.window.data2;
        if (g_gpu) b3gpu_window_resized(e.window.data1, e.window.data2);
        break;
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_MAXIMIZED:
        g_minimized = e.type == SDL_EVENT_WINDOW_MINIMIZED;
        if (g_gpu) b3gpu_window_shown(!g_minimized);
        break;
    case SDL_EVENT_KEY_DOWN:
        if (!e.key.repeat &&
            (e.key.scancode == SDL_SCANCODE_F11 || (e.key.scancode == SDL_SCANCODE_RETURN && (e.key.mod & SDL_KMOD_ALT))))
            set_fullscreen(w, !(SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN));
        break;
    default:
        input_event(e);
        break;
    }
}

void run() {
    // Gamepads keep working while another window has the focus (the keyboard does not).
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_APP_NAME, "b3port");
    SDL_Window* w = nullptr;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        log("[platform] SDL video start-up failed (%s); gamepads only", SDL_GetError());
        if (!SDL_Init(SDL_INIT_GAMEPAD)) log("[platform] SDL gamepad start-up failed too (%s)", SDL_GetError());
    } else {
        w = create_window();
        if (!w) log("[platform] cannot create the window: %s", SDL_GetError());
    }
    {
        std::scoped_lock lk{g_lock};
        if (w) {
            g_window = describe(w);
            g_width = g_window.width, g_height = g_window.height;
            log("[platform] window %dx%d (%s) on %s", g_window.width, g_window.height,
                b3::display_mode_name(config().settings.display_mode), SDL_GetCurrentVideoDriver());
        }
        g_up = true;
    }
    g_cv.notify_all();

    const bool log_fps = env_on("B3_FPS");
    uint64_t next_title = SDL_GetTicks() + 1000;
    for (;;) {
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, 4)) {
            do handle(w, e);
            while (SDL_PollEvent(&e));
        }
        input_update(w && (SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS));
        if (const uint64_t now = SDL_GetTicks(); now >= next_title) {
            next_title = now + 1000;
            const uint32_t fps = g_frames.exchange(0);
            if (g_gpu && w) {
                char title[64];
                std::snprintf(title, sizeof title, "b3port - %u fps", fps);
                SDL_SetWindowTitle(w, title);
            }
            if (log_fps && g_gpu) log("[fps] %u", fps);
        }
    }
}

}  // namespace

void platform_start() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread(run).detach();
        std::unique_lock lk{g_lock};
        g_cv.wait(lk, [] { return g_up; });
    });
}

B3GpuWindow platform_window() {
    platform_start();
    std::scoped_lock lk{g_lock};
    return g_window;
}

void platform_gpu_ready() {
    g_gpu = true;
    // Whatever changed while the GPU library was starting (the event thread forwards from now on).
    b3gpu_window_resized(g_width, g_height);
    b3gpu_window_shown(!g_minimized);
}

void platform_frame_queued() { g_frames++; }

}  // namespace rt
