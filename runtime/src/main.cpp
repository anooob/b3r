// b3port entry point: load the user's extracted modules into guest memory at the
// addresses they were recompiled for, then boot the process at rtld's entry point.
//
//   b3port <layout.txt> [--settings <settings.ini>] [--trace]
//
// Settings (display mode, render resolution) come from settings.ini next to layout.txt unless
// --settings names another file; b3launcher edits that file.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "kernel.hpp"
#include "memory.hpp"
#include "platform.hpp"
#include "runtime.hpp"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using namespace rt;

Config& rt::config() {
    static Config c;
    return c;
}

namespace {

struct Segment {
    uint64_t offset, size;
    uint32_t perm, state;
};
struct Module {
    std::string name, image;
    uint64_t base = 0;
    std::vector<Segment> segs;
};

bool load_layout(const std::string& path, ProcessInfo& pi, std::vector<Module>& mods) {
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream s(line);
        std::string kind;
        s >> kind;
        if (kind == "process") {
            std::string stack, prog;
            s >> stack >> pi.prio >> pi.core >> prog;
            pi.stack_size = std::stoull(stack, nullptr, 16);
            config().program_id = pi.program_id = std::stoull(prog, nullptr, 16);
        } else if (kind == "module") {
            Module m;
            std::string base;
            s >> m.name >> base;
            std::getline(s >> std::ws, m.image);
            m.base = std::stoull(base, nullptr, 16);
            mods.push_back(m);
        } else if (kind == "romfs") {
            std::getline(s >> std::ws, config().romfs);
        } else if (kind == "romfs-nca") {
            std::string off, size;
            s >> off >> size;
            config().romfs_nca_offset = std::stoull(off, nullptr, 16);
            config().romfs_nca_size = std::stoull(size, nullptr, 16);
            std::getline(s >> std::ws, config().romfs_game);
        } else if (kind == "keys") {
            std::getline(s >> std::ws, config().keys);
        } else if (kind == "data") {
            std::getline(s >> std::ws, config().data_dir);
        } else if (kind == "game") {
            std::getline(s >> std::ws, config().game_lib);
        } else if (kind == "segment") {
            std::string name, off, size;
            Segment g;
            s >> name >> off >> size >> g.perm >> g.state;
            g.offset = std::stoull(off, nullptr, 16);
            g.size = std::stoull(size, nullptr, 16);
            for (auto& m : mods)
                if (m.name == name) m.segs.push_back(g);
        }
    }
    return !mods.empty();
}

bool load_module(const Module& m) {
    std::ifstream f(m.image, std::ios::binary);
    if (!f) {
        log("cannot open %s (run b3setup extract first)", m.image.c_str());
        return false;
    }
    std::vector<char> img((std::istreambuf_iterator<char>(f)), {});
    uint64_t end = 0;
    for (const Segment& s : m.segs) {
        if (!memory().map(m.base + s.offset, s.size, s.state, s.perm)) {
            log("cannot map %s segment at 0x%llx", m.name.c_str(), (unsigned long long)(m.base + s.offset));
            return false;
        }
        end = std::max(end, s.offset + s.size);
    }
    if (img.size() > end) {
        log("%s: image larger than its segments", m.name.c_str());
        return false;
    }
    std::memcpy(memory().ptr(m.base), img.data(), img.size());
    log("[rt] loaded %-8s at 0x%llx (%zu KiB)", m.name.c_str(), (unsigned long long)m.base, img.size() >> 10);
    return true;
}

// The game library's default place: next to this executable.
std::filesystem::path default_game_lib() {
#ifdef _WIN32
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    std::filesystem::path exe(std::wstring(buf, n));
    return exe.parent_path() / "b3game.dll";
#else
    return std::filesystem::read_symlink("/proc/self/exe").parent_path() / "libb3game.so";
#endif
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::string layout, settings;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--trace")) g_trace = true;
        else if (!std::strcmp(argv[i], "--settings") && i + 1 < argc) settings = argv[++i];
        else layout = argv[i];
    }
    if (const char* e = std::getenv("B3_TRACE"); e && (*e == '1' || *e == '2')) g_trace = true, g_trace_bt = *e == '2';
    if (layout.empty()) {
        std::fprintf(stderr, "usage: b3port <layout.txt> [--settings <settings.ini>] [--trace]\n");
        return 2;
    }

    ProcessInfo pi;
    std::vector<Module> mods;
    const auto fail = [](int code) {  // a failed start writes what was logged, even with logging off
        log_dump_recent();
        return code;
    };
    if (!load_layout(layout, pi, mods)) {
        log("cannot read layout %s", layout.c_str());
        return fail(2);
    }
    {
        const auto path = settings.empty() ? b3::settings_path_for(layout) : std::filesystem::path(settings);
        b3::Settings& s = config().settings;
        const bool loaded = b3::load_settings(path, s);
        // Debugging features that only show up in the log turn it on.
        const auto env_on = [](const char* name) {
            const char* v = std::getenv(name);
            return v && *v && std::strcmp(v, "0") != 0;
        };
        log_set_enabled(s.logging || g_trace || env_on("B3_LOG") || env_on("B3_PROFILE") || env_on("B3_FPS") ||
                        env_on("B3_INPUT_LOG"));
        if (loaded)
            log("[rt] settings from %s: %s, render scale %gx, anti-aliasing %s, scaling %s, async shaders %s, "
                "frame rate limit %s",
                path.string().c_str(), b3::display_mode_name(s.display_mode), s.resolution_scale,
                b3::anti_aliasing_name(s.anti_aliasing), b3::scaling_filter_name(s.scaling_filter),
                s.async_shaders ? "on" : "off", b3::frame_rate_limit_name(s.frame_rate_limit).c_str());
        else if (!settings.empty())
            log("[rt] cannot read %s; using default settings", settings.c_str());
    }
    platform_start();  // window and gamepads, on their own thread
    if (!memory().init()) return fail(1);
    install_crash_handler();
    for (const Module& m : mods)
        if (!load_module(m)) return fail(1);
    if (!load_game(config().game_lib.empty() ? default_game_lib() : std::filesystem::path(std::u8string(config().game_lib.begin(), config().game_lib.end())))) return fail(1);
    init_dispatch();
    return kernel().boot(mods.front().base, pi);
}
