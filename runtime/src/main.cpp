// b3port entry point: load the user's extracted modules into guest memory at the
// addresses they were recompiled for, then boot the process at rtld's entry point.
//
//   b3port <layout.txt> [--trace]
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
        } else if (kind == "data") {
            std::getline(s >> std::ws, config().data_dir);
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
        log("cannot open %s (run tools/b3.py extract first)", m.image.c_str());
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

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::string layout;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--trace")) g_trace = true;
        else layout = argv[i];
    }
    if (const char* e = std::getenv("B3_TRACE"); e && (*e == '1' || *e == '2')) g_trace = true, g_trace_bt = *e == '2';
    if (layout.empty()) {
        std::fprintf(stderr, "usage: b3port <layout.txt> [--trace]\n");
        return 2;
    }

    ProcessInfo pi;
    std::vector<Module> mods;
    if (!load_layout(layout, pi, mods)) {
        log("cannot read layout %s", layout.c_str());
        return 2;
    }
    platform_start();  // window and gamepads, on their own thread
    if (!memory().init()) return 1;
    install_crash_handler();
    for (const Module& m : mods)
        if (!load_module(m)) return 1;
    init_dispatch();
    return kernel().boot(mods.front().base, pi);
}
