// Guest-address -> recompiled function lookup, logging and crash reporting.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include "fiber.hpp"
#include "frame_timing.hpp"
#include "kernel.hpp"
#include "memory.hpp"
#include "b3_build_id.h"
#include "runtime.hpp"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <csignal>
#include <ucontext.h>
#endif

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace rt {

bool g_trace = false, g_trace_bt = false;
static std::mutex g_log_mtx;
static std::atomic<bool> g_log_on{false};
static std::deque<std::string> g_log_recent;  // logging off: the newest lines, for a crash report
constexpr size_t kLogRecent = 64;
static std::vector<std::pair<uint64_t, b3_fn>> g_fns;
// Module table of the game library (b3game.dll / libb3game.so), set by load_game().
static const B3Module* b3_modules = nullptr;
static int b3_module_count = 0;

// Writes the kept lines; the caller holds g_log_mtx.
static void write_recent(const char* title) {
    if (g_log_recent.empty()) return;
    if (title) std::fprintf(stderr, "%s\n", title);
    for (const std::string& l : g_log_recent) std::fprintf(stderr, "%s\n", l.c_str());
    g_log_recent.clear();
    std::fflush(stderr);
}

void log_set_enabled(bool on) {
    std::lock_guard g(g_log_mtx);
    g_log_on = on;
    if (on) write_recent(nullptr);
}

bool log_enabled() { return g_log_on; }

void log_dump_recent() {
    std::lock_guard g(g_log_mtx);
    write_recent("last log lines (logging is off):");
}

void log(const char* fmt, ...) {
    const uint64_t t0 = prof::g_on ? prof::now_ns() : 0;
    {
        std::lock_guard g(g_log_mtx);
        va_list ap;
        va_start(ap, fmt);
        if (g_log_on) {
            std::vfprintf(stderr, fmt, ap);
            std::fputc('\n', stderr);
            std::fflush(stderr);
        } else {
            char buf[512];
            std::vsnprintf(buf, sizeof buf, fmt, ap);
            if (g_log_recent.size() == kLogRecent) g_log_recent.pop_front();
            g_log_recent.emplace_back(buf);
        }
        va_end(ap);
    }
    if (prof::g_on) prof::event("log write", fmt, t0, prof::now_ns());
}

std::string describe(uint64_t addr) {
    const B3Module* best = nullptr;
    for (int i = 0; i < b3_module_count; i++)
        if (b3_modules[i].base <= addr && (!best || b3_modules[i].base > best->base)) best = &b3_modules[i];
    if (!best) return std::format("0x{:X}", addr);
    return std::format("{}+0x{:X}", best->name, addr - best->base);
}

// Frame records: x29 points at {previous x29, return address}
std::string backtrace(CPU* c) {
    std::string s;
    uint64_t fp = c->x[29];
    for (int i = 0; i < 24 && fp && !(fp & 7) && memory().query(fp).state != kFree; i++) {
        uint64_t next = memory().read64(fp), ret = memory().read64(fp + 8);
        s += " " + describe(ret);
        if (next <= fp) break;
        fp = next;
    }
    return s;
}

void dump_cpu(CPU* c) {
    if (!c) return;
    std::lock_guard g(g_log_mtx);
    std::fprintf(stderr, "  last function entered: %s (0x%llx)\n", describe(c->dbg_fn).c_str(), (unsigned long long)c->dbg_fn);
    for (int i = 0; i < 31; i += 4) {
        std::fprintf(stderr, "  ");
        for (int k = i; k < i + 4 && k < 31; k++) std::fprintf(stderr, "x%-2d=%016llx ", k, (unsigned long long)c->x[k]);
        std::fprintf(stderr, "\n");
    }
    std::fprintf(stderr, "  sp=%016llx lr=%s nzcv=%d%d%d%d tpidrro=%llx\n", (unsigned long long)c->sp,
                 describe(c->x[30]).c_str(), c->n, c->z, c->c, c->v_, (unsigned long long)c->tpidrro);
    std::fprintf(stderr, "  backtrace:%s\n", backtrace(c).c_str());
    std::fflush(stderr);
}

void fatal(CPU* c, const char* fmt, ...) {
    {
        std::lock_guard g(g_log_mtx);
        write_recent("last log lines (logging is off):");
        va_list ap;
        va_start(ap, fmt);
        std::fprintf(stderr, "\nFATAL: ");
        std::vfprintf(stderr, fmt, ap);
        std::fprintf(stderr, "\n");
        va_end(ap);
    }
    dump_cpu(c);
    std::fflush(stderr);
    std::_Exit(1);
}

bool load_game(const std::filesystem::path& lib) {
    const auto u8 = lib.u8string();
    const std::string name(u8.begin(), u8.end());  // path::string() can throw on Windows
    void* entry = nullptr;
#ifdef _WIN32
    // The library imports the rt_* functions from b3port.exe, which is already loaded.
    HMODULE h = LoadLibraryExW(lib.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) {
        log("cannot load the game library %s (error %lu); build it with tools/build_port.py", name.c_str(),
            GetLastError());
        return false;
    }
    entry = (void*)GetProcAddress(h, B3_GAME_ENTRY);
#else
    void* h = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        log("cannot load the game library %s: %s", name.c_str(), dlerror());
        return false;
    }
    entry = dlsym(h, B3_GAME_ENTRY);
#endif
    if (!entry) {
        log("%s is not a game library (no %s)", name.c_str(), B3_GAME_ENTRY);
        return false;
    }
    int abi = 0;
    b3_modules = ((b3_game_modules_fn)entry)(&b3_module_count, &abi);
    if (abi != B3_ABI_VERSION) {
        log("%s was built for runtime ABI %d, this runtime is ABI %d: rebuild it with tools/build_port.py",
            name.c_str(), abi, B3_ABI_VERSION);
        return false;
    }
    // The library must come from the recompiler this runtime was built with (B3_RECOMP_ID): a new
    // version of the port can change the generated code without changing the ABI.
#ifdef _WIN32
    void* info_entry = (void*)GetProcAddress(h, B3_GAME_INFO_ENTRY);
#else
    void* info_entry = dlsym(h, B3_GAME_INFO_ENTRY);
#endif
    const std::string info = info_entry ? ((b3_game_build_info_fn)info_entry)() : "";
    const std::string built_by = info.substr(0, info.find('\n')), want = std::string("recomp ") + B3_RECOMP_ID;
    if (built_by != want) {
        const char* any = std::getenv("B3_ANY_GAME_BUILD");
        log("%s: %s was built by recompiler %s, this runtime expects %s; rebuild it with tools/build_port.py%s",
            any && *any == '1' ? "warning" : "error", name.c_str(),
            built_by.empty() ? "(unknown, older version)" : built_by.substr(7).c_str(), B3_RECOMP_ID,
            any && *any == '1' ? " (loading it anyway: B3_ANY_GAME_BUILD=1)" : "");
        if (!(any && *any == '1')) return false;
    }
    log("[rt] game library %s (recompiler %s)", name.c_str(), B3_RECOMP_ID);
    return true;
}

void init_dispatch() {
    for (int i = 0; i < b3_module_count; i++) {
        const B3Module& m = b3_modules[i];
        for (uint64_t k = 0; k < *m.count; k++) g_fns.emplace_back(m.addrs[k], m.ptrs[k]);
    }
    std::sort(g_fns.begin(), g_fns.end(), [](auto& a, auto& b) { return a.first < b.first; });
    for (auto& [addr, fn] : g_fns)
        if (is_fiber_dispatch(addr)) {
            fn = fiber_dispatch;
            log("[rt] fiber switch function at %s replaced", describe(addr).c_str());
        }
    log("[rt] %zu recompiled functions in %d modules", g_fns.size(), b3_module_count);
    for (int i = 0; i < b3_module_count; i++)
        if (!std::strcmp(b3_modules[i].name, "main")) install_frame_timing(b3_modules[i].base, config().settings.frame_rate_limit);
}

b3_fn lookup(uint64_t addr) {
    auto it = std::lower_bound(g_fns.begin(), g_fns.end(), addr, [](auto& e, uint64_t a) { return e.first < a; });
    return (it != g_fns.end() && it->first == addr) ? it->second : nullptr;
}

void replace_function(uint64_t addr, b3_fn fn) {
    auto it = std::lower_bound(g_fns.begin(), g_fns.end(), addr, [](auto& e, uint64_t a) { return e.first < a; });
    if (it != g_fns.end() && it->first == addr) it->second = fn;
}

#ifdef _WIN32
static LONG WINAPI crash_filter(EXCEPTION_POINTERS* ep) {
    auto* er = ep->ExceptionRecord;
    uint64_t fault = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
    uint8_t* base = memory().base();
    CPU* c = current_cpu();
    if (fault >= (uint64_t)base && fault < (uint64_t)base + kAddressSpaceSize)
        fatal(c, "host exception 0x%lx: guest memory access at 0x%llx (%s) is not mapped", er->ExceptionCode,
              (unsigned long long)(fault - (uint64_t)base), er->ExceptionInformation[0] ? "write" : "read");
    fatal(c, "host exception 0x%lx at host address %p (fault address %p)", er->ExceptionCode, er->ExceptionAddress, (void*)fault);
}
// Runs before any other handler: guest writes to GPU-cached pages are resolved and retried.
static LONG WINAPI write_fault_handler(EXCEPTION_POINTERS* ep) {
    auto* er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t fault = er->ExceptionInformation[1], base = (uint64_t)memory().base();
    if (fault < base || fault >= base + kAddressSpaceSize) return EXCEPTION_CONTINUE_SEARCH;
    return memory().handle_fault(fault - base, er->ExceptionInformation[0] == 1) ? EXCEPTION_CONTINUE_EXECUTION
                                                                                 : EXCEPTION_CONTINUE_SEARCH;
}
void install_crash_handler() {
    AddVectoredExceptionHandler(1, write_fault_handler);
    SetUnhandledExceptionFilter(crash_filter);
}
#else
static void on_signal(int sig, siginfo_t* si, void* uc) {
    uint64_t fault = (uint64_t)si->si_addr, base = (uint64_t)memory().base();
    if (sig == SIGSEGV && fault >= base && fault < base + kAddressSpaceSize) {
        bool write = ((ucontext_t*)uc)->uc_mcontext.gregs[REG_ERR] & 2;
        if (memory().handle_fault(fault - base, write)) return;
    }
    if (fault >= base && fault < base + kAddressSpaceSize)
        fatal(current_cpu(), "signal %d: guest memory access at 0x%llx is not mapped", sig, (unsigned long long)(fault - base));
    fatal(current_cpu(), "signal %d at %p", sig, si->si_addr);
}
void install_crash_handler() {
    struct sigaction sa = {};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
}
#endif

}  // namespace rt

// ---- ABI entry points used by recompiled code ----
extern "C" {
void rt_call(CPU* c, uint64_t target) {
    b3_fn f = rt::lookup(target);
    if (!f) {
        uint32_t w = target < rt::kAddressSpaceSize ? rt::memory().read32(target) : 0;
        if (w == 0 || w == 0xE7FFDEFE || (w & 0xFFE0001F) == 0xD4200000)
            rt::fatal(c, "game aborted: execution reached a trap/padding word (0x%08x) at %s, right after a call that "
                         "does not return (the game's own panic path after a failed check)",
                      w, rt::describe(target).c_str());
        rt::fatal(c, "call to 0x%llx (%s): no recompiled function there", (unsigned long long)target, rt::describe(target).c_str());
    }
    f(c);
}
void rt_dispatch(CPU* c, uint64_t target) { rt_call(c, target); }
// Checking builds only: a call came back with different callee-saved registers.
void rt_check_failed(CPU* c, const uint64_t* s, uint64_t target, uint64_t ret) {
    static std::atomic<int> count{0};
    if (count++ >= 40) return;
    std::string d;
    for (int i = 0; i < 11; i++)
        if (s[i] != c->x[19 + i]) d += std::format(" x{}: {:x} -> {:x}", 19 + i, s[i], c->x[19 + i]);
    if (s[11] != c->sp) d += std::format(" sp: {:x} -> {:x}", s[11], c->sp);
    rt::log("[check] call to %s returned to %s with%s", rt::describe(target).c_str(), rt::describe(ret).c_str(), d.c_str());
}
void rt_unimpl(CPU* c, uint64_t pc, uint32_t insn) {
    rt::fatal(c, "unsupported instruction 0x%08x at %s", insn, rt::describe(pc).c_str());
}
void rt_brk(CPU* c, uint32_t imm, uint64_t pc) { rt::fatal(c, "guest trap (brk #0x%x) at %s", imm, rt::describe(pc).c_str()); }
uint64_t rt_sysreg_read(CPU* c, uint32_t key, uint64_t pc) {
    if (key == 0x5801) return 0x84448004;  // CTR_EL0 of the Cortex-A57: 64-byte cache lines
    rt::fatal(c, "read of unknown system register 0x%x at %s", key, rt::describe(pc).c_str());
}
void rt_sysreg_write(CPU* c, uint32_t key, uint64_t v, uint64_t pc) {
    rt::fatal(c, "write of unknown system register 0x%x at %s", key, rt::describe(pc).c_str());
}
}
