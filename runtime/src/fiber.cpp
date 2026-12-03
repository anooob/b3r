// Fibers. nn::os switches fibers by swapping the stack pointer and the callee-saved registers
// (nn::os::detail::DispatchFiberContext). Recompiled code keeps its return path on the host
// stack, so that function is replaced by one that also switches host fibers. The saved context
// keeps the guest layout, because nn::os writes the first context of a new fiber itself.
#include "fiber.hpp"

#include <atomic>
#include <map>
#include <mutex>
#include <thread>

#include "kernel.hpp"
#include "memory.hpp"
#include "runtime.hpp"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <ucontext.h>
#endif

namespace rt {

constexpr size_t kFiberHostStack = 16ull << 20;  // reserved; pages are committed on use
constexpr uint64_t kContextSize = 0xF0;

// Host side of one guest fiber (or of a thread's own stack). Code suspended on it holds a pointer
// to its CPU, so the register file moves between CPU objects at every switch.
struct HostFiber {
    CPU* cpu = nullptr;
    std::atomic<bool> suspended{false};  // set once its stack is no longer running
    bool thread = false;
#ifdef _WIN32
    void* handle = nullptr;
    ~HostFiber() {
        if (!thread) {
            if (handle) DeleteFiber(handle);
            delete cpu;
        }
    }
#else
    ucontext_t ctx;
    void* stack = nullptr;
    ~HostFiber() {
        if (!thread) {
            if (stack) munmap(stack, kFiberHostStack);
            delete cpu;
        }
    }
#endif
};

static std::mutex g_mtx;
static std::map<uint64_t, HostFiber*> g_saved;  // guest context address -> suspended host fiber

static KThread* thread_of(CPU* c) { return static_cast<KThread*>(c->user); }

// Runs first on the new stack: the fiber that was left can be resumed from now on.
static void after_switch(CPU* c) {
    KThread* t = thread_of(c);
    if (t->left_fiber) t->left_fiber->suspended.store(true, std::memory_order_release);
    t->left_fiber = nullptr;
}

static void run_fiber(HostFiber* f) {
    after_switch(f->cpu);
    rt_call(f->cpu, f->cpu->x[30]);
    fatal(f->cpu, "a fiber returned from its entry function");
}

#ifdef _WIN32
static void WINAPI fiber_entry(void* p) { run_fiber(static_cast<HostFiber*>(p)); }
static void make_thread_fiber(HostFiber* f) { f->handle = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH); }
static void make_fiber(HostFiber* f) {
    f->handle = CreateFiberEx(64 << 10, kFiberHostStack, FIBER_FLAG_FLOAT_SWITCH, fiber_entry, f);
    if (!f->handle) fatal(f->cpu, "CreateFiberEx failed (%lu)", GetLastError());
}
static void host_switch(HostFiber*, HostFiber* to) { SwitchToFiber(to->handle); }
#else
static void fiber_entry(unsigned lo, unsigned hi) { run_fiber((HostFiber*)((uint64_t)hi << 32 | lo)); }
static void make_thread_fiber(HostFiber*) {}
static void make_fiber(HostFiber* f) {
    f->stack = mmap(nullptr, kFiberHostStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (f->stack == MAP_FAILED) fatal(f->cpu, "cannot allocate a fiber stack");
    getcontext(&f->ctx);
    f->ctx.uc_stack.ss_sp = f->stack;
    f->ctx.uc_stack.ss_size = kFiberHostStack;
    f->ctx.uc_link = nullptr;
    makecontext(&f->ctx, (void (*)())fiber_entry, 2, (unsigned)(uint64_t)f, (unsigned)((uint64_t)f >> 32));
}
static void host_switch(HostFiber* from, HostFiber* to) { swapcontext(&from->ctx, &to->ctx); }
#endif

// Context: {x0, x19..x30, 0, q8..q15}
static void save_context(CPU* c) {
    c->sp -= kContextSize;
    uint8_t* p = memory().ptr(c->sp);
    uint64_t zero = 0;
    std::memcpy(p, &zero, 8);
    std::memcpy(p + 0x08, &c->x[19], 12 * 8);
    std::memcpy(p + 0x68, &zero, 8);
    std::memcpy(p + 0x70, &c->v[8], 8 * 16);
}
static void load_context(CPU* c, uint64_t ctx) {
    uint8_t* p = memory().ptr(ctx);
    std::memcpy(&c->x[0], p, 8);
    std::memcpy(&c->x[19], p + 0x08, 12 * 8);
    std::memcpy(&c->v[8], p + 0x70, 8 * 16);
    c->sp = ctx + kContextSize;
}

void fiber_release_range(uint64_t addr, uint64_t size) {
    std::lock_guard g(g_mtx);
    for (auto it = g_saved.lower_bound(addr); it != g_saved.end() && it->first < addr + size;) {
        if (it->second->suspended && !it->second->thread) delete it->second;
        it = g_saved.erase(it);
    }
}

// void DispatchFiberContext(Context** save_current, Context** next)
void fiber_dispatch(CPU* c) {
    KThread* t = thread_of(c);
    if (!t->fiber) {
        t->fiber = new HostFiber;
        t->fiber->thread = true;
        t->fiber->cpu = c;
        make_thread_fiber(t->fiber);
    }
    HostFiber* from = t->fiber;
    const uint64_t next_at = c->x[1];
    save_context(c);
    memory().write64(c->x[0], c->sp);
    const uint64_t next = memory().read64(next_at);

    // The first context of a fiber is written by nn::os with the FiberType in x0; the ones saved
    // here have 0 there.
    HostFiber* to = nullptr;
    const bool resume = memory().read64(next) == 0;
    if (uint64_t fiber_type = memory().read64(next)) {
        fiber_release_range(memory().read64(fiber_type + 0x40), memory().read64(fiber_type + 0x48));
        to = new HostFiber;
        to->cpu = new CPU;
        to->cpu->user = t;
        make_fiber(to);
    }
    {
        std::lock_guard g(g_mtx);
        from->suspended = false;
        g_saved[c->sp] = from;
        if (!to) {
            auto it = g_saved.find(next);
            if (it == g_saved.end()) fatal(c, "switch to an unknown fiber context 0x%llx", (unsigned long long)next);
            to = it->second;
            g_saved.erase(it);
        }
    }
    if (to == from) {
        load_context(c, next);
        return;
    }
    // A fiber that another thread is just leaving becomes usable once that thread is off its stack.
    if (resume)
        while (!to->suspended.load(std::memory_order_acquire)) std::this_thread::yield();
    CPU regs = *c;
    load_context(&regs, next);
    *to->cpu = regs;
    t->fiber = to;
    t->active = to->cpu;
    t->left_fiber = from;
    host_switch(from, to);
    after_switch(c);  // resumed, possibly by another thread: c->user was updated by the switcher
}

// Recognises DispatchFiberContext by its code: it is the only place that does
// mov x2, sp; str x2, [x0]; ldr x2, [x1]; mov sp, x2 after saving the registers.
bool is_fiber_dispatch(uint64_t fn) {
    if (memory().query(fn + 0x40).state == kFree) return false;
    return memory().read32(fn) == 0xD103C3FF && memory().read32(fn + 0x34) == 0x910003E2 &&
           memory().read32(fn + 0x38) == 0xF9000002 && memory().read32(fn + 0x3C) == 0xF9400022 &&
           memory().read32(fn + 0x40) == 0x9100005F;
}

}  // namespace rt
