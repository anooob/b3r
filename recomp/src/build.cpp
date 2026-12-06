// b3recomp build: compile the generated C into the game library with only clang and lld.
//
//   b3recomp build <gen_dir> <out_lib> --runtime-lib <b3port.lib> [--toolchain DIR] [--include DIR]
//                  [--obj-dir DIR] [--opt 0-3] [--jobs N] [--define NAME[=VALUE]]...
//
// <gen_dir> holds modules.c and one folder per module with the files `b3recomp gen` wrote. Every
// .c file under it is compiled (largest first, several at a time) and the objects are linked into
// <out_lib> (b3game.dll on Windows, libb3game.so elsewhere).
//
// No C library, Windows SDK, MSVC, CMake or Ninja is needed: the code is compiled with
// -nostdlibinc against clang's own headers plus include/freestanding (string.h and math.h mapped to
// compiler builtins), and linked with /nodefaultlib. The library imports the rt_* functions from
// the runtime (--runtime-lib: b3port.lib, written by the runtime's build) and, on Windows, a few
// math functions from ucrtbase.dll, which every Windows 10 and later system has.
//
// Incremental: an object is reused when it is newer than its source and the headers the source
// includes, and the compile flags are unchanged. clang writes objects through a temporary file, so
// an interrupted build leaves only complete objects and the next run resumes where it stopped.
//
// Versioning: every module folder must carry the gen.stamp of this recompiler (B3_RECOMP_ID, a
// hash of the recompiler's sources and headers). The library gets a build stamp, both compiled in
// (b3_game_build_info) and written next to it (b3game.stamp), whose first line is
// "recomp <B3_RECOMP_ID>". b3port and b3launcher are built with the same ID and refuse a library
// from another recompiler, so a new release of the port rebuilds the game code.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "b3_build_id.h"
#include "build.hpp"

namespace fs = std::filesystem;

namespace b3 {
namespace {

#ifdef _WIN32
constexpr const char* kExe = ".exe";
constexpr const char* kObj = ".obj";
#else
constexpr const char* kExe = "";
constexpr const char* kObj = ".o";
#endif

// Support code linked into every game library. _fltused is a symbol the Microsoft ABI expects
// in any module that uses floating point (normally defined by the C runtime).
const char* kSupportSource = R"(/* b3game support code, written by b3recomp build */
#ifdef _WIN32
int _fltused = 0;
#endif
)";

#ifdef _WIN32
// C library functions the compiler may still call after inlining what SSE4.1 can do (fma without
// FMA hardware, round, ldexp, large copies). They come from ucrtbase.dll, which is part of
// Windows 10 and later; the import library is made from this list with `lld-link /lib`.
const char* kUcrtDef = R"(LIBRARY ucrtbase.dll
EXPORTS
    ceil
    ceilf
    floor
    floorf
    fma
    fmaf
    ldexp
    memcmp
    memcpy
    memmove
    memset
    rint
    rintf
    round
    roundf
    sqrt
    sqrtf
    trunc
    truncf
)";
#endif

fs::path upath(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
// UTF-8 text of a path (path::string() would use the ANSI code page on Windows and can throw).
std::string u8s(const fs::path& p) {
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::string quote(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
    std::string q = "\"";
    size_t bs = 0;
    for (char ch : a) {
        if (ch == '\\') { bs++; continue; }
        if (ch == '"') q.append(bs * 2 + 1, '\\');
        else q.append(bs, '\\');
        bs = 0;
        q += ch;
    }
    q.append(bs * 2, '\\');
    return q + "\"";
}

// Runs a program with stdout and stderr going to `log` (or discarded when empty). Returns its exit
// code, or -1 when it could not be started.
int run(const std::vector<std::string>& args, const fs::path& log) {
#ifdef _WIN32
    std::string cmd;
    for (const auto& a : args) cmd += (cmd.empty() ? "" : " ") + quote(a);
    std::wstring wcmd = upath(cmd).wstring();
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = CreateFileW(log.empty() ? L"NUL" : log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return -1;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    // The program path is passed separately so that a toolchain folder with spaces works.
    std::wstring app = upath(args[0]).wstring();
    BOOL ok = CreateProcessW(app.c_str(), wcmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(out);
    if (!ok) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
#else
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    std::string lp = log.empty() ? "/dev/null" : u8s(log);
    posix_spawn_file_actions_addopen(&fa, 1, lp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid;
    int rc = posix_spawn(&pid, args[0].c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return -1;
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
#endif
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

void write_if_changed(const fs::path& p, const std::string& content) {
    if (fs::exists(p) && read_file(p) == content) return;
    std::ofstream(p, std::ios::binary) << content;
}

// Finds a tool: --toolchain, then a toolchain folder next to b3recomp (the release bundle),
// then $B3_LLVM_BIN, the usual LLVM install folder and PATH.
fs::path find_tool(const std::string& name, const fs::path& toolchain, const fs::path& self_dir) {
    std::vector<fs::path> dirs;
    if (!toolchain.empty()) dirs.push_back(toolchain);
    else {
        dirs.push_back(self_dir / "toolchain");
        if (const char* e = std::getenv("B3_LLVM_BIN"); e && *e) dirs.push_back(e);
#ifdef _WIN32
        dirs.push_back("C:/Program Files/LLVM/bin");
#endif
        if (const char* p = std::getenv("PATH")) {
            std::string s = p;
#ifdef _WIN32
            const char sep = ';';
#else
            const char sep = ':';
#endif
            for (size_t i = 0, j; i <= s.size(); i = j + 1) {
                j = s.find(sep, i);
                if (j == std::string::npos) j = s.size();
                if (j > i) dirs.push_back(s.substr(i, j - i));
            }
        }
    }
    for (const auto& d : dirs) {
        fs::path p = (d / (name + kExe)).make_preferred();
        std::error_code ec;
        if (fs::is_regular_file(p, ec)) return p;
    }
    throw std::runtime_error(toolchain.empty() ? name + " not found (install LLVM or pass --toolchain DIR)"
                                               : name + " not found in " + u8s(toolchain));
}

// Local headers a generated file includes ("functions.h", ...), from its first lines.
std::vector<fs::path> local_includes(const fs::path& src) {
    std::vector<fs::path> r;
    std::ifstream f(src);
    std::string line;
    for (int i = 0; i < 8 && std::getline(f, line); i++) {
        if (!line.starts_with("#include \"")) continue;
        size_t e = line.find('"', 10);
        if (e != std::string::npos) r.push_back(src.parent_path() / line.substr(10, e - 10));
    }
    return r;
}

uint64_t available_memory() {
#ifdef _WIN32
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys : 0;
#else
    long pages = sysconf(_SC_AVPHYS_PAGES), size = sysconf(_SC_PAGE_SIZE);
    return pages > 0 && size > 0 ? (uint64_t)pages * (uint64_t)size : 0;
#endif
}

struct Job {
    fs::path src, obj;
    std::string rel;  // shown in progress lines
    uintmax_t size = 0;
};

// FNV-1a, 64 bits: a change detector for stamps, not a security hash.
struct Fnv {
    uint64_t h = 0xCBF29CE484222325ull;
    void add(const void* data, size_t n) {
        const uint8_t* p = (const uint8_t*)data;
        for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    }
    std::string hex() const { return std::format("{:016x}", h); }
};

}  // namespace

std::string file_hash(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return "missing";
    Fnv h;
    std::vector<char> buf(1 << 20);
    while (f) {
        f.read(buf.data(), (std::streamsize)buf.size());
        h.add(buf.data(), (size_t)f.gcount());
    }
    return h.hex();
}

std::string text_hash(const std::string& s) {
    Fnv h;
    h.add(s.data(), s.size());
    return h.hex();
}

std::string read_text(const fs::path& p) { return read_file(p); }

void write_text(const fs::path& p, const std::string& s) { std::ofstream(p, std::ios::binary) << s; }

int cmd_build(const BuildOptions& o) {
    const auto t0 = std::chrono::steady_clock::now();
    auto secs = [](auto since) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count(); };
    const fs::path gen = fs::absolute(o.gen_dir), out = fs::absolute(o.out_lib);
    if (!fs::is_directory(gen)) throw std::runtime_error("no generated code in " + u8s(gen));
    if (o.runtime_lib.empty()) throw std::runtime_error("--runtime-lib is required (b3port.lib from the runtime build)");
#ifdef _WIN32
    const fs::path runtime_lib = fs::absolute(o.runtime_lib);
    if (!fs::is_regular_file(runtime_lib)) throw std::runtime_error("runtime import library not found: " + u8s(runtime_lib));
#endif
    const fs::path include = fs::absolute(o.include_dir);
    if (!fs::is_regular_file(include / "b3cpu.h") || !fs::is_regular_file(include / "freestanding" / "math.h"))
        throw std::runtime_error("b3cpu.h or freestanding/ not found in " + u8s(include) + " (pass --include DIR)");
    const fs::path objdir = o.obj_dir.empty() ? out.parent_path() / "game-obj" : fs::absolute(o.obj_dir);
    fs::create_directories(objdir);

    const fs::path clang = find_tool("clang", o.toolchain, o.self_dir);
#ifdef _WIN32
    const fs::path linker = find_tool("lld-link", o.toolchain, o.self_dir);
#else
    const fs::path linker = find_tool("ld.lld", o.toolchain, o.self_dir);
#endif
    // clang's own headers (stddef.h, stdint.h), found relative to clang itself.
    fs::path resource;
    {
        fs::path tmp = objdir / "resource-dir.txt";
        if (run({u8s(clang), "-print-resource-dir"}, tmp) != 0) throw std::runtime_error("cannot run " + u8s(clang));
        std::string s = read_file(tmp);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        resource = s;
        fs::remove(tmp);
        if (!fs::is_regular_file(resource / "include" / "stdint.h"))
            throw std::runtime_error("clang's headers are missing (" + u8s(resource / "include") + ")");
    }

    // -msse4.1 inlines ceil/floor/trunc/rint (the GPU library already needs SSE4.1);
    // -fno-math-errno inlines sqrt.
    std::vector<std::string> flags = {"-c", std::format("-O{}", o.opt), "-w", "-mcx16", "-msse4.1", "-fno-math-errno",
                                      "-nostdlibinc",
                                      "-isystem", u8s(resource / "include"),
                                      "-I", u8s(include / "freestanding"), "-I", u8s(include), "-DB3_GAME"};
#ifdef _WIN32
    flags.insert(flags.begin(), "--target=x86_64-pc-windows-msvc");
#else
    flags.insert(flags.end(), {"-fPIC", "-fvisibility=hidden"});
#endif
    for (const auto& d : o.defines) flags.push_back("-D" + d);

    // Changed flags or compiler: every object is stale.
    std::string stamp = u8s(clang) + "\n";
    for (const auto& f : flags) stamp += f + "\n";
    const fs::path stamp_path = objdir / "flags.txt";
    const bool flags_changed = read_file(stamp_path) != stamp;

    // Build stamp of the library: the recompiler build ID, the options and the stamps of the
    // generated modules. It is compiled into the library (b3_game_build_info) and written next to
    // it, so the runtime and the launcher can tell which recompiler built it without loading it.
    std::string build_stamp = std::format("recomp {}\nopt {}\n", B3_RECOMP_ID, o.opt);
    for (const auto& d : o.defines) build_stamp += "define " + d + "\n";
    {
        std::vector<fs::path> mods;
        for (const auto& de : fs::directory_iterator(gen))
            if (de.is_directory()) mods.push_back(de.path());
        std::sort(mods.begin(), mods.end());
        for (const auto& m : mods) {
            const std::string gs = read_file(m / kGenStamp), name = u8s(m.filename());
            if (gs.empty())
                throw std::runtime_error(std::format("{} has no {}: generate it again (b3recomp gen)", u8s(m), kGenStamp));
            const std::string want = std::format("recomp {}\n", B3_RECOMP_ID);
            if (!gs.starts_with(want))
                throw std::runtime_error(std::format("{} was generated by another version of b3recomp ({}); this one is {}: "
                                                     "generate it again (b3recomp gen)",
                                                     u8s(m), gs.substr(0, gs.find('\n')), B3_RECOMP_ID));
            build_stamp += std::format("module {} {}\n", name, text_hash(gs));
        }
        if (mods.empty()) throw std::runtime_error("no generated modules in " + u8s(gen));
        build_stamp += std::format("modules.c {}\n", file_hash(gen / "modules.c"));
    }
    const fs::path out_stamp = fs::path(out).replace_extension(".stamp");

    // Sources: the support file, the build-info file, modules.c and every module's generated files.
    write_if_changed(objdir / "b3game_support.c", kSupportSource);
    {
        std::string lit;
        for (char ch : build_stamp) lit += ch == '\n' ? std::string("\\n") : ch == '"' || ch == '\\' ? std::string("\\") + ch : std::string(1, ch);
        write_if_changed(objdir / "b3game_info.c",
                         "/* written by b3recomp build */\n#include \"b3cpu.h\"\n"
                         "B3_GAME_API const char* b3_game_build_info(void) { return \"" + lit + "\"; }\n");
    }
    std::vector<Job> jobs;
    auto add = [&](const fs::path& src, const std::string& rel) {
        std::string name = rel;
        std::replace(name.begin(), name.end(), '/', '_');
        jobs.push_back({src, objdir / (name.substr(0, name.size() - 2) + kObj), rel, fs::file_size(src)});
    };
    add(objdir / "b3game_support.c", "b3game_support.c");
    add(objdir / "b3game_info.c", "b3game_info.c");
    {
        std::vector<fs::path> srcs;
        for (const auto& de : fs::recursive_directory_iterator(gen))
            if (de.is_regular_file() && de.path().extension() == ".c") srcs.push_back(de.path());
        std::sort(srcs.begin(), srcs.end());
        if (srcs.empty()) throw std::runtime_error("no .c files in " + u8s(gen));
        for (const auto& s : srcs) add(s, fs::relative(s, gen).generic_string());
    }

    // Remove objects of sources that no longer exist (earlier chunking).
    {
        std::set<fs::path> keep;
        for (const auto& j : jobs) keep.insert(j.obj);
        for (const auto& de : fs::directory_iterator(objdir))
            if (de.path().extension() == kObj && !keep.count(de.path())) fs::remove(de.path());
    }

    // Up-to-date check against the source, its local includes and the shared headers.
    fs::file_time_type headers = fs::last_write_time(include / "b3cpu.h");
    for (const char* h : {"freestanding/math.h", "freestanding/string.h"})
        headers = std::max(headers, fs::last_write_time(include / h));
    std::vector<Job> todo;
    for (const auto& j : jobs) {
        std::error_code ec;
        auto ot = fs::last_write_time(j.obj, ec);
        bool stale = flags_changed || ec || ot < fs::last_write_time(j.src) || ot < headers;
        if (!stale)
            for (const auto& h : local_includes(j.src))
                if (fs::exists(h) && ot < fs::last_write_time(h)) stale = true;
        if (stale) todo.push_back(j);
    }
    if (flags_changed) {
        for (const auto& j : jobs) fs::remove(j.obj);
        std::ofstream(stamp_path, std::ios::binary) << stamp;
    }
    // Nothing to compile and the library carries this build's stamp: nothing to do.
    if (todo.empty() && fs::exists(out) && read_file(out_stamp) == build_stamp) {
        std::printf("[build] %s is up to date (%s)\n", u8s(out.filename()).c_str(), u8s(out_stamp.filename()).c_str());
        return 0;
    }
    // Largest first: the slow files start early instead of holding up the end of the build.
    std::sort(todo.begin(), todo.end(), [](const Job& a, const Job& b) { return a.size > b.size; });

    unsigned jobs_n = o.jobs;
    if (!jobs_n) {
        // The largest generated files peak at about 450 MiB in clang at -O2; budget 1 GiB per job.
        unsigned cores = std::max(1u, std::thread::hardware_concurrency());
        uint64_t mem = available_memory();
        unsigned by_mem = mem ? (unsigned)std::max<uint64_t>(1, mem / (1ull << 30)) : cores;
        jobs_n = std::min(cores, by_mem);
    }
    jobs_n = std::max(1u, std::min<unsigned>(jobs_n, (unsigned)std::max<size_t>(1, todo.size())));
    std::printf("[build] %zu files, %zu to compile with %u jobs (%s, -O%d)\n", jobs.size(), todo.size(), jobs_n,
                u8s(clang).c_str(), o.opt);
    std::fflush(stdout);

    std::atomic<size_t> next{0}, done{0};
    std::atomic<bool> failed{false};
    std::mutex out_mtx;
    std::string first_error;
    auto worker = [&]() {
        for (;;) {
            if (failed) return;
            size_t i = next++;
            if (i >= todo.size()) return;
            const Job& j = todo[i];
            const auto t = std::chrono::steady_clock::now();
            std::vector<std::string> args = {u8s(clang)};
            args.insert(args.end(), flags.begin(), flags.end());
            args.insert(args.end(), {u8s(j.src), "-o", u8s(j.obj)});
            fs::path log = fs::path(j.obj).replace_extension(".log");
            int rc = run(args, log);
            std::lock_guard g(out_mtx);
            if (rc != 0) {
                if (!failed.exchange(true)) {
                    first_error = std::format("compiling {} failed (exit code {})\n{}", j.rel, rc,
                                              rc == -1 ? "could not start " + u8s(clang) : read_file(log));
                }
                return;
            }
            std::error_code ec;
            fs::remove(log, ec);
            size_t n = ++done;
            std::printf("[%zu/%zu] %s (%.1f s)\n", n, todo.size(), j.rel.c_str(), secs(t));
            std::fflush(stdout);
        }
    };
    {
        std::vector<std::thread> pool;
        for (unsigned k = 0; k < jobs_n; k++) pool.emplace_back(worker);
        for (auto& t : pool) t.join();
    }
    if (failed) {
        std::fprintf(stderr, "%s\n", first_error.c_str());
        return 1;
    }

    // Link. Objects go through a response file: there are hundreds of them.
    std::printf("[build] linking %s\n", u8s(out).c_str());
    std::fflush(stdout);
    const auto tl = std::chrono::steady_clock::now();
    fs::path rsp = objdir / "link.rsp", tmp = out;
    tmp += ".tmp";
    {
        std::ofstream r(rsp, std::ios::binary);
        for (const auto& j : jobs) r << quote(u8s(j.obj)) << "\n";
    }
    std::vector<std::string> link;
#ifdef _WIN32
    const fs::path ucrt_def = objdir / "ucrtbase.def", ucrt_lib = objdir / "ucrtbase.lib";
    write_if_changed(ucrt_def, kUcrtDef);
    if (!fs::exists(ucrt_lib) || fs::last_write_time(ucrt_lib) < fs::last_write_time(ucrt_def)) {
        fs::path log = objdir / "ucrtbase.log";
        if (run({u8s(linker), "/lib", "/def:" + u8s(ucrt_def), "/machine:x64", "/out:" + u8s(ucrt_lib)}, log) != 0) {
            std::fprintf(stderr, "cannot create %s\n%s\n", u8s(ucrt_lib).c_str(), read_file(log).c_str());
            return 1;
        }
    }
    // No entry point and no C runtime: the library only holds code and constant tables.
    link = {u8s(linker), "/dll", "/noentry", "/nodefaultlib", "/machine:x64", "/noimplib", "/incremental:no", "/Brepro",
            "/out:" + u8s(tmp), "@" + u8s(rsp), u8s(runtime_lib), u8s(ucrt_lib)};
#else
    link = {u8s(linker), "-shared", "-o", u8s(tmp), "@" + u8s(rsp)};
#endif
    fs::path link_log = objdir / "link.log";
    int rc = run(link, link_log);
    if (rc != 0) {
        std::fprintf(stderr, "linking failed (exit code %d)\n%s\n", rc, read_file(link_log).c_str());
        return 1;
    }
    std::error_code ec;
    fs::rename(tmp, out, ec);
    if (ec) {
        fs::remove(tmp);
        std::fprintf(stderr, "cannot replace %s (is the game still running?): %s\n", u8s(out).c_str(), ec.message().c_str());
        return 1;
    }
    write_text(out_stamp, build_stamp);
    std::printf("[build] %s: %zu compiled, %zu up to date, link %.1f s, total %.1f s\n", u8s(out.filename()).c_str(),
                todo.size(), jobs.size() - todo.size(), secs(tl), secs(t0));
    return 0;
}

}  // namespace b3
