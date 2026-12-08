// User settings shared by b3port and b3launcher: a plain "key = value" file, by default
// settings.ini next to layout.txt. The launcher writes it; the runtime reads it at start-up.
// Unknown keys and bad values are ignored, so an old or hand-edited file never stops the game.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace b3 {

enum class DisplayMode { Windowed, Borderless, Fullscreen };
// Post-process anti-aliasing on the finished frame (Eden's FXAA / SMAA passes). Same order as
// B3GPU_AA_* in b3gpu.h.
enum class AntiAliasing { None, Fxaa, Smaa };
// How the finished frame is scaled to the window (Eden's window-adapt pass). Same order as
// B3GPU_FILTER_* in b3gpu.h. Area averages properly when shrinking (render scale above the window
// size = supersampling) and is a sharp bilinear when enlarging, so it is the default.
enum class ScalingFilter { Area, Bilinear, Bicubic, Lanczos, Fsr, Nearest };
inline constexpr ScalingFilter kScalingFilters[] = {ScalingFilter::Area,    ScalingFilter::Bilinear,
                                                    ScalingFilter::Bicubic, ScalingFilter::Lanczos,
                                                    ScalingFilter::Fsr,     ScalingFilter::Nearest};

// Render resolution multipliers Eden supports that are worth offering (its ResolutionSetup).
inline constexpr float kResolutionScales[] = {0.5f, 0.75f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f};
// Docked Switch output; the game renders at or below this, then Eden scales its render targets.
inline constexpr int kNativeWidth = 1920, kNativeHeight = 1080;
// Frame-rate limits worth offering; 0 = no limit. The game's speed does not depend on it.
inline constexpr int kFrameRateLimits[] = {30, 60, 120, 144, 165, 240, 0};

struct Settings {
    DisplayMode display_mode = DisplayMode::Windowed;
    int window_width = 1280, window_height = 720;  // windowed mode
    int fullscreen_width = 0, fullscreen_height = 0;  // exclusive fullscreen; 0 = the desktop's mode
    float fullscreen_refresh = 0;  // Hz; 0 = the desktop's refresh rate
    int display = 0;  // which monitor, in the order the system lists them
    float resolution_scale = 1.0f;  // one of kResolutionScales
    AntiAliasing anti_aliasing = AntiAliasing::None;
    ScalingFilter scaling_filter = ScalingFilter::Area;
    // A draw whose shader pipeline is still being compiled is skipped instead of waited for: no
    // stutter (or audio drift) the first time an effect appears, which may then be missing briefly.
    bool async_shaders = true;
    // Most frames a second the game may show (0 = no limit). The monitor's refresh rate still limits
    // it, as presentation waits for vertical sync. 60 is the Switch's. Game speed is the same at any
    // frame rate; screens the game itself runs at 30 or 15 fps stay at that.
    int frame_rate_limit = 60;
    // Write the game's log (b3port.log) and Eden's GPU log (<data>/gpu/log/eden_log.txt). Off, nothing
    // is written while the game runs; a crash or failed start still writes its message and the last
    // lines before it.
    bool logging = false;
};

inline std::string frame_rate_limit_name(int limit) { return limit <= 0 ? "unlimited" : std::to_string(limit); }

inline const char* display_mode_name(DisplayMode m) {
    switch (m) {
    case DisplayMode::Borderless: return "borderless";
    case DisplayMode::Fullscreen: return "fullscreen";
    default: return "windowed";
    }
}

inline const char* anti_aliasing_name(AntiAliasing a) {
    switch (a) {
    case AntiAliasing::Fxaa: return "fxaa";
    case AntiAliasing::Smaa: return "smaa";
    default: return "none";
    }
}

inline const char* scaling_filter_name(ScalingFilter f) {
    switch (f) {
    case ScalingFilter::Bilinear: return "bilinear";
    case ScalingFilter::Bicubic: return "bicubic";
    case ScalingFilter::Lanczos: return "lanczos";
    case ScalingFilter::Fsr: return "fsr";
    case ScalingFilter::Nearest: return "nearest";
    default: return "area";
    }
}

// settings.ini beside the layout file.
inline std::filesystem::path settings_path_for(const std::filesystem::path& layout) {
    return layout.parent_path() / "settings.ini";
}

inline bool load_settings(const std::filesystem::path& path, Settings& s) {
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (const size_t hash = line.find_first_of("#;"); hash != std::string::npos) line.erase(hash);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const auto trim = [](std::string t) {
            const size_t a = t.find_first_not_of(" \t\r"), b = t.find_last_not_of(" \t\r");
            return a == std::string::npos ? std::string{} : t.substr(a, b - a + 1);
        };
        const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        const auto num = [&](int& out, int lo, int hi) {
            char* end = nullptr;
            const long v = std::strtol(value.c_str(), &end, 10);
            if (end != value.c_str() && *end == 0 && v >= lo && v <= hi) out = int(v);
        };
        const auto real = [&](float& out, float lo, float hi) {
            char* end = nullptr;
            const float v = std::strtof(value.c_str(), &end);
            if (end != value.c_str() && *end == 0 && v >= lo && v <= hi) out = v;
        };
        if (key == "display_mode") {
            if (value == "windowed") s.display_mode = DisplayMode::Windowed;
            else if (value == "borderless") s.display_mode = DisplayMode::Borderless;
            else if (value == "fullscreen") s.display_mode = DisplayMode::Fullscreen;
        } else if (key == "window_width") num(s.window_width, 320, 16384);
        else if (key == "window_height") num(s.window_height, 180, 16384);
        else if (key == "fullscreen_width") num(s.fullscreen_width, 0, 16384);
        else if (key == "fullscreen_height") num(s.fullscreen_height, 0, 16384);
        else if (key == "fullscreen_refresh") real(s.fullscreen_refresh, 0, 1000);
        else if (key == "display") num(s.display, 0, 64);
        else if (key == "anti_aliasing") {
            for (AntiAliasing a : {AntiAliasing::None, AntiAliasing::Fxaa, AntiAliasing::Smaa})
                if (value == anti_aliasing_name(a)) s.anti_aliasing = a;
        } else if (key == "scaling_filter") {
            for (ScalingFilter f : kScalingFilters)
                if (value == scaling_filter_name(f)) s.scaling_filter = f;
        } else if (key == "async_shaders") {
            if (value == "on" || value == "true" || value == "1") s.async_shaders = true;
            else if (value == "off" || value == "false" || value == "0") s.async_shaders = false;
        } else if (key == "logging") {
            if (value == "on" || value == "true" || value == "1") s.logging = true;
            else if (value == "off" || value == "false" || value == "0") s.logging = false;
        } else if (key == "frame_rate_limit") {
            int v = -1;
            if (value == "unlimited") v = 0;
            else num(v, 0, 1000);
            for (int l : kFrameRateLimits)
                if (v == l) s.frame_rate_limit = l;
        } else if (key == "resolution_scale") {
            float v = 0;
            real(v, 0, 100);
            for (float r : kResolutionScales)
                if (v == r) s.resolution_scale = r;
        }
    }
    return true;
}

inline bool save_settings(const std::filesystem::path& path, const Settings& s) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    char text[2048];
    std::snprintf(text, sizeof text,
                 "# b3port settings (written by b3launcher; safe to edit by hand)\n"
                 "# windowed, borderless (fullscreen window at desktop resolution) or fullscreen (exclusive)\n"
                 "display_mode = %s\n"
                 "window_width = %d\n"
                 "window_height = %d\n"
                 "# exclusive fullscreen mode; 0 = the desktop's resolution / refresh rate\n"
                 "fullscreen_width = %d\n"
                 "fullscreen_height = %d\n"
                 "fullscreen_refresh = %g\n"
                 "display = %d\n"
                 "# render resolution multiplier: 0.5, 0.75, 1, 1.5, 2, 3 or 4 (1 = native 1920x1080 docked)\n"
                 "resolution_scale = %g\n"
                 "# none, fxaa (cheapest, slightly soft) or smaa (keeps more detail, a little more GPU time)\n"
                 "anti_aliasing = %s\n"
                 "# scaling to the window: area, bilinear, bicubic, lanczos, fsr or nearest\n"
                 "scaling_filter = %s\n"
                 "# on: never wait for a shader that is still compiling (no stutter; an effect seen for the\n"
                 "# first time may be missing for a moment); off: wait for it\n"
                 "async_shaders = %s\n"
                 "# most frames a second: 30, 60, 120, 144, 165, 240 or unlimited; game speed is the same at any\n"
                 "frame_rate_limit = %s\n"
                 "# on: write logs for finding problems (b3port.log, gpu/log/eden_log.txt); off: only crashes\n"
                 "logging = %s\n",
                 display_mode_name(s.display_mode), s.window_width, s.window_height, s.fullscreen_width,
                 s.fullscreen_height, s.fullscreen_refresh, s.display, s.resolution_scale,
                 anti_aliasing_name(s.anti_aliasing), scaling_filter_name(s.scaling_filter),
                 s.async_shaders ? "on" : "off", frame_rate_limit_name(s.frame_rate_limit).c_str(),
                 s.logging ? "on" : "off");
    std::ofstream f(path, std::ios::trunc);  // path overload: non-ASCII folders work on Windows too
    f << text;
    f.close();
    return bool(f);
}

}  // namespace b3
