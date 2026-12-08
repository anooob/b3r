// SPDX-License-Identifier: GPL-3.0-or-later
// C interface between the runtime and the GPU library (b3gpu), which contains Eden's GPU
// emulation and its nvdrv / nvnflinger services. Neither side sees the other's headers.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#ifdef B3GPU_BUILD
#define B3GPU_API __declspec(dllexport)
#else
#define B3GPU_API __declspec(dllimport)
#endif
#else
#define B3GPU_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

// The game window. The runtime makes it (SDL3, runtime/src/platform.cpp); the GPU library only
// renders into it through Vulkan.
enum { B3GPU_WINDOW_NONE, B3GPU_WINDOW_WIN32, B3GPU_WINDOW_X11, B3GPU_WINDOW_WAYLAND };
typedef struct {
    int system;         // B3GPU_WINDOW_*
    void* display;      // X11 Display* or wl_display*; null on Windows
    void* surface;      // HWND, X11 Window (the number as a pointer) or wl_surface*
    float scale;        // pixel density, 1 at 96 dpi
    int width, height;  // drawable size in pixels
} B3GpuWindow;

// Post-process anti-aliasing on the presented frame (same order as b3::AntiAliasing).
enum { B3GPU_AA_NONE, B3GPU_AA_FXAA, B3GPU_AA_SMAA };
// Filter that scales the frame to the window (same order as b3::ScalingFilter).
enum {
    B3GPU_FILTER_AREA,
    B3GPU_FILTER_BILINEAR,
    B3GPU_FILTER_BICUBIC,
    B3GPU_FILTER_LANCZOS,
    B3GPU_FILTER_FSR,
    B3GPU_FILTER_NEAREST
};

// Services the runtime provides. All callbacks may be called from any thread.
typedef struct {
    uint8_t* guest_base;  // guest address A is at guest_base + A (may be write-protected)
    uint8_t* phys_base;   // always-writable view of the first 8 GiB
    const char* data_dir;  // writable folder for shader caches and logs
    uint64_t program_id;
    uint8_t* (*phys_ptr)(uint64_t addr);  // null if not mapped
    void (*mark_cached)(uint64_t addr, uint64_t size, int cached);
    // Reports the guest writes since the last call to pages that were marked as cached.
    void (*collect_lifted)(void (*f)(void* user, uint64_t addr, uint64_t size), void* user);
    void* (*event_create)(void);
    void (*event_destroy)(void* ev);
    void (*event_signal)(void* ev);
    void (*event_clear)(void* ev);
    void (*log)(const char* msg);
    B3GpuWindow window;
    float resolution_scale;  // render resolution multiplier: 0.5, 0.75, 1, 1.5, 2, 3 or 4
    int anti_aliasing;       // B3GPU_AA_*
    int scaling_filter;      // B3GPU_FILTER_*
    int async_shaders;       // 1: skip draws whose pipeline is still compiling instead of waiting
    // Frames a second at which frames at swap interval 1 are composed; 0 = as soon as they are
    // queued. Longer swap intervals and the vsync event stay at 60 Hz.
    int frame_rate_limit;
    int logging;  // 1: Eden's log, to <data>/gpu/log/eden_log.txt and the console; 0: none
} B3GpuHost;

// The interface ID b3gpu was built with: a hash of this header (runtime/cmake/b3gpu_interface.cmake).
// b3port checks it before anything else, so a b3gpu.dll from another version is refused.
B3GPU_API const char* b3gpu_interface_id(void);
// Eden's commit b3gpu was built from.
B3GPU_API const char* b3gpu_eden_commit(void);

// Creates the renderer and the services. Returns 0 on failure.
B3GPU_API int b3gpu_init(const B3GpuHost* host);
// The window's drawable size changed, or it was minimised (shown = 0) or restored. Any thread.
B3GPU_API void b3gpu_window_resized(int width, int height);
B3GPU_API void b3gpu_window_shown(int shown);
// The guest is about to write to a page that was marked as cached.
B3GPU_API void b3gpu_guest_write(uint64_t page);

// nvdrv: results are NvResult values. Events are the handles made by event_create.
B3GPU_API void b3gpu_nv_initialize(void);
B3GPU_API int32_t b3gpu_nv_open(const char* path);  // -1 if the device is unknown
B3GPU_API uint32_t b3gpu_nv_close(int32_t fd);
// kind 1, 2 (in2 used) or 3 (out2 used), as in Ioctl / Ioctl2 / Ioctl3.
B3GPU_API uint32_t b3gpu_nv_ioctl(int kind, int32_t fd, uint32_t cmd, const uint8_t* in, size_t in_size,
                                  const uint8_t* in2, size_t in2_size, uint8_t* out, size_t out_size, uint8_t* out2,
                                  size_t out2_size);
B3GPU_API uint32_t b3gpu_nv_query_event(int32_t fd, uint32_t event_id, void** event);

// vi / binder
B3GPU_API uint64_t b3gpu_vi_create_layer(void);
B3GPU_API int b3gpu_vi_destroy_layer(uint64_t layer);
// Adds the layer to the display and returns its producer binder id (0 if there is no such layer).
B3GPU_API int32_t b3gpu_vi_open_layer(uint64_t layer);
B3GPU_API int b3gpu_vi_close_layer(uint64_t layer);
B3GPU_API int b3gpu_vi_set_layer_visible(uint64_t layer, int visible);
B3GPU_API int b3gpu_vi_set_layer_z(uint64_t layer, int32_t z);
B3GPU_API void b3gpu_vi_link_vsync(void* event);  // event is signalled at 60 Hz
B3GPU_API void b3gpu_binder_transact(int32_t id, uint32_t code, const uint8_t* in, size_t in_size, uint8_t* out,
                                     size_t out_size, uint32_t flags);
B3GPU_API void b3gpu_binder_adjust_refcount(int32_t id, int32_t delta, int32_t type);
B3GPU_API void* b3gpu_binder_native_handle(int32_t id, uint32_t type);  // null if none

#ifdef __cplusplus
}
#endif
