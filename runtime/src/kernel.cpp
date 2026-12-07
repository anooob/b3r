#include "kernel.hpp"

#include "fiber.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <random>
#include <string>
#include <thread>

#include "ipc.hpp"
#include "memory.hpp"
#include "runtime.hpp"

#ifdef _WIN32
#define NOMINMAX
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace rt {
namespace {

// Result codes (module 1 = kernel): (desc << 9) | 1
constexpr uint32_t R_OK = 0, R_INVALID_SIZE = 0xCA01, R_INVALID_ADDRESS = 0xCC01, R_OUT_OF_MEMORY = 0xD001,
                   R_INVALID_MEMORY = 0xD401, R_INVALID_STATE = 0xFA01, R_INVALID_PRIORITY = 0xE001, R_INVALID_HANDLE = 0xE401,
                   R_TIMED_OUT = 0xEA01, R_CANCELLED = 0xEC01, R_INVALID_ENUM = 0xF001;
constexpr uint32_t kHasWaiters = 0x40000000;
constexpr uint32_t kCurrentThread = 0xFFFF8001;  // pseudo-handle (0xFFFF8000 is the current process)

// Guest address-space layout (39-bit). Code is loaded at 0x80000000 by the build script.
constexpr uint64_t kAslrBase = 0x8000000, kAslrSize = 0x7FF8000000 - 0x8000000;
// Code and heap must lie below kPhysWindow (8 GiB): that is the memory the GPU can address.
constexpr uint64_t kHeapBase = 0x100000000, kHeapSize = 0x100000000;
constexpr uint64_t kAliasBase = 0x2000000000, kAliasSize = 0x1000000000;
constexpr uint64_t kStackBase = 0x3000000000, kStackSize = 0x100000000;
constexpr uint64_t kKmapBase = 0x3100000000, kKmapSize = 0x100000000;
constexpr uint64_t kTotalMemory = 0xCD500000;  // application memory pool
constexpr size_t kHostStack = 64ull << 20;

thread_local KThread* t_cur = nullptr;

// For the slow-frame profiler: the kernel lock is released while a thread waits on its cv.
struct HoldPause {
    HoldPause() { if (prof::g_on) prof::hold_pause(); }
    ~HoldPause() { if (prof::g_on) prof::hold_resume(); }
};

const char* svc_name(uint32_t n) {
    switch (n) {
    case 0x01: return "SetHeapSize";
    case 0x02: return "SetMemoryPermission";
    case 0x03: return "SetMemoryAttribute";
    case 0x04: return "MapMemory";
    case 0x05: return "UnmapMemory";
    case 0x06: return "QueryMemory";
    case 0x07: return "ExitProcess";
    case 0x08: return "CreateThread";
    case 0x09: return "StartThread";
    case 0x0A: return "ExitThread";
    case 0x0B: return "SleepThread";
    case 0x0C: return "GetThreadPriority";
    case 0x0D: return "SetThreadPriority";
    case 0x0E: return "GetThreadCoreMask";
    case 0x0F: return "SetThreadCoreMask";
    case 0x10: return "GetCurrentProcessorNumber";
    case 0x11: return "SignalEvent";
    case 0x12: return "ClearEvent";
    case 0x13: return "MapSharedMemory";
    case 0x14: return "UnmapSharedMemory";
    case 0x15: return "CreateTransferMemory";
    case 0x16: return "CloseHandle";
    case 0x17: return "ResetSignal";
    case 0x18: return "WaitSynchronization";
    case 0x19: return "CancelSynchronization";
    case 0x1A: return "ArbitrateLock";
    case 0x1B: return "ArbitrateUnlock";
    case 0x1C: return "WaitProcessWideKeyAtomic";
    case 0x1D: return "SignalProcessWideKey";
    case 0x1E: return "GetSystemTick";
    case 0x1F: return "ConnectToNamedPort";
    case 0x21: return "SendSyncRequest";
    case 0x22: return "SendSyncRequestWithUserBuffer";
    case 0x24: return "GetProcessId";
    case 0x25: return "GetThreadId";
    case 0x26: return "Break";
    case 0x27: return "OutputDebugString";
    case 0x29: return "GetInfo";
    case 0x2C: return "MapPhysicalMemory";
    case 0x2D: return "UnmapPhysicalMemory";
    case 0x2F: return "GetLastThreadInfo";
    case 0x32: return "SetThreadActivity";
    case 0x33: return "GetThreadContext3";
    case 0x34: return "WaitForAddress";
    case 0x35: return "SignalToAddress";
    case 0x36: return "SynchronizePreemptionState";
    case 0x45: return "CreateEvent";
    case 0x5F: return "FlushProcessDataCache";
    default: return "?";
    }
}

uint64_t ticks() {
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    return (uint64_t)((unsigned __int128)ns * 12 / 625);  // 19.2 MHz
}

void spawn_host_thread(KThread* t) {
#ifdef _WIN32
    uintptr_t h = _beginthreadex(nullptr, (unsigned)kHostStack,
                                 [](void* p) -> unsigned { Kernel::thread_entry_trampoline(p); return 0; }, t,
                                 STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) fatal(nullptr, "failed to create host thread");
    CloseHandle((HANDLE)h);
#else
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, kHostStack);
    pthread_t th;
    if (pthread_create(&th, &a, [](void* p) -> void* { Kernel::thread_entry_trampoline(p); return nullptr; }, t))
        fatal(nullptr, "failed to create host thread");
    pthread_detach(th);
    pthread_attr_destroy(&a);
#endif
}

}  // namespace

uint64_t system_tick() { return ticks(); }

Kernel& kernel() {
    static Kernel k;
    return k;
}

void KSharedMemory::write(size_t off, const void* src, size_t n) {
    if (off + n > data.size()) return;
    std::memcpy(data.data() + off, src, n);
    for (uint64_t a : maps) std::memcpy(memory().ptr(a + off), src, n);
}
CPU* current_cpu() { return t_cur ? t_cur->active : nullptr; }

void Kernel::thread_entry_trampoline(void* p) { thread_main((KThread*)p); }

// ------------------------------------------------------------------ handles and memory helpers
uint32_t Kernel::add_handle(std::shared_ptr<KObject> o) {
    uint32_t h = next_handle_++;
    handles_[h] = std::move(o);
    return h;
}

std::shared_ptr<KObject> Kernel::get(uint32_t h) {
    if (h == kCurrentThread && t_cur) {
        for (auto& t : threads_)
            if (t.get() == t_cur) return t;
    }
    auto it = handles_.find(h);
    return it == handles_.end() ? nullptr : it->second;
}

uint64_t Kernel::kmap_alloc(uint64_t size, uint32_t state, uint32_t perm) {
    size = (size + kPage - 1) & ~(kPage - 1);
    uint64_t a = memory().find_free(kmap_next_, kKmapBase + kKmapSize, size);
    if (!a || !memory().map(a, size, state, perm)) fatal(current_cpu(), "kernel map region exhausted");
    kmap_next_ = a + size + kPage;  // leave a guard page
    return a;
}

// ------------------------------------------------------------------ threads
std::shared_ptr<KThread> Kernel::create_thread(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    auto t = std::make_shared<KThread>();
    t->entry = entry;
    t->arg = arg;
    t->stack_top = stack_top & ~0xFull;
    t->prio = prio;
    t->core = core;
    t->affinity = 1ull << core;
    t->id = next_thread_id_++;
    t->tls = kmap_alloc(kPage, kThreadLocal, kRW);
    t->handle = add_handle(t);
    std::memset(&t->cpu, 0, sizeof t->cpu);
    t->cpu.mem = memory().base();
    t->cpu.sp = t->stack_top;
    t->cpu.tpidrro = t->tls;
    t->cpu.x[0] = arg;
    t->cpu.user = t.get();
    threads_.push_back(t);
    return t;
}

void Kernel::start_thread(std::shared_ptr<KThread> t) {
    t->started = true;
    live_threads_++;
    spawn_host_thread(t.get());
}

void Kernel::thread_main(KThread* t) {
    t_cur = t;
    prof::set_thread(t->id);
    if (g_trace) log("[thread %llx] start at %s", (unsigned long long)t->id, describe(t->entry).c_str());
    if (!setjmp(t->exit_jmp)) {
        rt_call(&t->cpu, t->entry);
        if (g_trace) log("[thread %llx] returned from entry", (unsigned long long)t->id);
    }
    Kernel& k = kernel();
    Lock lk(k.k_);
    t->exited = true;
    k.wake_sync_waiters();
    if (--k.live_threads_ == 0) k.all_exited_.notify_all();
}

void Kernel::exit_current_thread() {
    std::longjmp(t_cur->exit_jmp, 1);
}

int Kernel::boot(uint64_t entry, const ProcessInfo& pi) {
    pi_ = pi;
    kmap_next_ = kKmapBase;
    Lock lk(k_);
    uint64_t stack = kmap_alloc(pi.stack_size, kStack, kRW);
    auto t = create_thread(entry, 0, stack + pi.stack_size, pi.prio, pi.core);
    t->cpu.x[0] = 0;
    t->cpu.x[1] = t->handle;  // applications receive their main thread handle in X1
    log("[rt] booting at %s, main thread handle 0x%x, stack 0x%llx", describe(entry).c_str(), t->handle,
        (unsigned long long)stack);
    start_thread(t);
    all_exited_.wait(lk, [&] { return live_threads_ == 0; });
    log("[rt] all guest threads exited");
    return 0;
}

// ------------------------------------------------------------------ waiting
uint32_t Kernel::block(Lock& lk, KThread* t, int64_t timeout_ns) {
    t->woken = false;
    waiters_.push_back(t);
    HoldPause pause;  // the lock is released while waiting
    if (timeout_ns < 0) {
        t->cv.wait(lk, [&] { return t->woken; });
    } else {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout_ns);
        if (!t->cv.wait_until(lk, deadline, [&] { return t->woken; })) {
            waiters_.erase(std::remove(waiters_.begin(), waiters_.end(), t), waiters_.end());
            t->wait = KThread::None;
            return R_TIMED_OUT;
        }
    }
    return t->wake_result;
}

void Kernel::wake(KThread* t, uint32_t result) {
    waiters_.erase(std::remove(waiters_.begin(), waiters_.end(), t), waiters_.end());
    t->wait = KThread::None;
    t->wake_result = result;
    t->woken = true;
    t->cv.notify_all();
}

KThread* Kernel::pick(KThread::Wait kind, uint64_t key) {
    KThread* best = nullptr;
    for (KThread* t : waiters_) {
        if (t->wait != kind) continue;
        uint64_t k = kind == KThread::CondVar ? t->wait_key : t->wait_addr;
        if (k == key && (!best || t->prio < best->prio)) best = t;
    }
    return best;
}

int Kernel::count_waiters(KThread::Wait kind, uint64_t key) {
    int n = 0;
    for (KThread* t : waiters_)
        if (t->wait == kind && (kind == KThread::CondVar ? t->wait_key : t->wait_addr) == key) n++;
    return n;
}

void Kernel::wake_sync_waiters() {
    std::vector<KThread*> ws;
    for (KThread* t : waiters_)
        if (t->wait == KThread::Sync) ws.push_back(t);
    for (KThread* t : ws) wake(t, R_OK);
}

void Kernel::signal_async(KEvent& e) {
    // Never destroyed: the helper thread runs until the process exits.
    struct Waker {
        std::mutex m;
        std::condition_variable cv;
        bool pending = false;
    };
    static Waker* w = [this] {
        auto* x = new Waker;
        std::thread([this, x] {
            for (;;) {
                {
                    std::unique_lock l(x->m);
                    x->cv.wait(l, [&] { return x->pending; });
                    x->pending = false;
                }
                std::lock_guard g(k_);
                wake_sync_waiters();
            }
        }).detach();
        return x;
    }();
    e.sig = true;
    {
        std::lock_guard l(w->m);
        w->pending = true;
    }
    w->cv.notify_one();
}

void Kernel::unlock_mutex(uint64_t addr) {
    KThread* w = pick(KThread::Mutex, addr);
    if (!w) {
        memory().write32(addr, 0);
        return;
    }
    bool more = count_waiters(KThread::Mutex, addr) > 1;
    memory().write32(addr, w->wait_tag | (more ? kHasWaiters : 0));
    wake(w, R_OK);
}

// ------------------------------------------------------------------ system calls
uint32_t Kernel::svc_set_heap_size(CPU* c) {
    uint64_t size = c->x[1];
    if (size % 0x200000 || size > kHeapSize) return R_INVALID_SIZE;
    if (size > heap_size_) {
        if (!memory().map(kHeapBase + heap_size_, size - heap_size_, kNormal, kRW)) return R_OUT_OF_MEMORY;
    } else if (size < heap_size_) {
        memory().unmap(kHeapBase + size, heap_size_ - size);
    }
    heap_size_ = size;
    c->x[1] = kHeapBase;
    return R_OK;
}

uint32_t Kernel::svc_map_memory(CPU* c, bool map) {
    uint64_t dst = c->x[0], src = c->x[1], size = c->x[2];
    if ((dst | src | size) & (kPage - 1) || !size) return R_INVALID_ADDRESS;
    if (map) {
        // No shared physical memory in this model: the stack alias gets a copy, and the
        // source is made inaccessible (as on hardware) until UnmapMemory copies it back.
        if (!memory().map(dst, size, kStack, kRW)) return R_INVALID_MEMORY;
        std::memcpy(memory().ptr(dst), memory().ptr(src), size);
        memory().set_perm(src, size, kNone);
        aliases_[dst] = src;
    } else {
        std::memcpy(memory().ptr(src), memory().ptr(dst), size);
        fiber_release_range(dst, size);
        memory().unmap(dst, size);
        memory().set_perm(src, size, kRW);
        aliases_.erase(dst);
    }
    return R_OK;
}

uint32_t Kernel::svc_query_memory(CPU* c) {
    Region r = memory().query(c->x[2]);
    uint64_t out = c->x[0];
    memory().write64(out + 0x00, r.addr);
    memory().write64(out + 0x08, r.size);
    memory().write32(out + 0x10, r.state);
    memory().write32(out + 0x14, r.attr);
    memory().write32(out + 0x18, r.perm);
    memory().write32(out + 0x1C, 0);
    memory().write32(out + 0x20, 0);
    memory().write32(out + 0x24, 0);
    c->x[1] = 0;
    return R_OK;
}

uint32_t Kernel::svc_create_thread(CPU* c) {
    int prio = (int)(uint32_t)c->x[4], core = (int)(uint32_t)c->x[5];
    if (prio < 28 || prio > 59) return R_INVALID_PRIORITY;
    if (core == -2) core = pi_.core;
    auto t = create_thread(c->x[1], c->x[2], c->x[3], prio, core < 0 ? 0 : core);
    c->x[1] = t->handle;
    if (g_trace) log("    -> thread %llx entry %s", (unsigned long long)t->id, describe(t->entry).c_str());
    return R_OK;
}

uint32_t Kernel::svc_get_info(CPU* c) {
    uint32_t type = (uint32_t)c->x[1];
    uint64_t sub = c->x[3], out;
    switch (type) {
    case 0: out = 0b111; break;
    case 1: out = ((1ull << 60) - 1) & ~((1ull << 28) - 1); break;
    case 2: out = kAliasBase; break;
    case 3: out = kAliasSize; break;
    case 4: out = kHeapBase; break;
    case 5: out = kHeapSize; break;
    case 6: case 21: out = kTotalMemory; break;
    case 7: case 22: {
        // Games size their heap as total - used, so "used" has to match the console: loaded modules
        // (everything mapped below the heap), the main thread's stack and the heap itself.
        static const uint64_t fixed = [&] {
            uint64_t n = pi_.stack_size;
            for (uint64_t a = 0x80000000; a < kHeapBase;) {
                Region r = memory().query(a);
                uint64_t end = std::min(r.addr + r.size, kHeapBase);
                if (r.state != kFree) n += end - a;
                a = end;
            }
            return n;
        }();
        out = fixed + heap_size_;
        break;
    }
    case 8: case 9: case 10: case 16: case 17: case 20: out = 0; break;
    case 11: {
        static std::mt19937_64 rng(std::random_device{}());
        out = rng();
        (void)sub;
        break;
    }
    case 12: out = kAslrBase; break;
    case 13: out = kAslrSize; break;
    case 14: out = kStackBase; break;
    case 15: out = kStackSize; break;
    case 18: out = pi_.program_id; break;
    case 23: out = 1; break;
    case 24: out = 0x100; break;
    case 25: case 0xF0000002: out = ticks(); break;
    default:
        log("[svc] GetInfo: unknown info type 0x%x (sub 0x%llx)", type, (unsigned long long)sub);
        return R_INVALID_ENUM;
    }
    c->x[1] = out;
    return R_OK;
}

uint32_t Kernel::svc_map_physical(CPU* c, bool map) {
    uint64_t addr = c->x[0], size = c->x[1];
    if ((addr | size) & (kPage - 1) || !size) return R_INVALID_ADDRESS;
    for (uint64_t a = addr; a < addr + size;) {
        Region r = memory().query(a);
        uint64_t end = std::min(addr + size, r.addr + r.size);
        if (map && r.state == kFree && !memory().map(a, end - a, kNormal, kRW)) return R_OUT_OF_MEMORY;
        if (!map && r.state != kFree) memory().unmap(a, end - a);
        a = end;
    }
    return R_OK;
}

void Kernel::svc(CPU* c, uint32_t n, uint64_t pc) {
    KThread* t = t_cur;
    if (n == 0x0A) {  // ExitThread: must not hold any lock across longjmp
        if (g_trace) log("[svc] thread %llx: ExitThread", (unsigned long long)t->id);
        exit_current_thread();
    }
    if (n == 0x1E) {  // GetSystemTick: no result code
        c->x[0] = ticks();
        return;
    }
    if (n == 0x10) {  // GetCurrentProcessorNumber: no result code
        c->x[0] = (uint32_t)t->core;
        return;
    }
    if (n == 0x0B) {  // SleepThread
        int64_t ns = (int64_t)c->x[0];
        if (ns <= 0) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
        return;
    }
    if (g_trace)
        log("[svc] thread %llx: %s(%llx, %llx, %llx, %llx) from %s", (unsigned long long)t->id, svc_name(n),
            (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
            (unsigned long long)c->x[3], describe(c->x[30]).c_str());
    if (g_trace_bt) log("    backtrace:%s", backtrace(c).c_str());

    uint32_t r = R_OK;
    lock_timed(svc_name(n));
    Lock lk(k_, std::adopt_lock);
    struct HoldEnd {
        ~HoldEnd() { if (prof::g_on) prof::hold_end(); }
    } hold_end;  // destroyed before lk unlocks
    if (prof::g_on) prof::hold_begin(svc_name(n));
    switch (n) {
    case 0x01: r = svc_set_heap_size(c); break;
    case 0x02: memory().set_perm(c->x[0], c->x[1], (uint32_t)c->x[2]); break;
    case 0x03: memory().set_attr(c->x[0], c->x[1], (uint32_t)c->x[2], (uint32_t)c->x[3]); break;
    case 0x04: r = svc_map_memory(c, true); break;
    case 0x05: r = svc_map_memory(c, false); break;
    case 0x06: r = svc_query_memory(c); break;
    case 0x07:
        log("[rt] guest called ExitProcess");
        std::fflush(nullptr);
        std::_Exit(0);
    case 0x08: r = svc_create_thread(c); break;
    case 0x09: {
        auto th = get_as<KThread>((uint32_t)c->x[0]);
        if (!th) { r = R_INVALID_HANDLE; break; }
        if (g_trace) log("    -> start thread %llx at %s", (unsigned long long)th->id, describe(th->entry).c_str());
        start_thread(th);
        break;
    }
    case 0x0C: {
        auto th = get_as<KThread>((uint32_t)c->x[1]);
        if (!th) { r = R_INVALID_HANDLE; break; }
        c->x[1] = (uint32_t)th->prio;
        break;
    }
    case 0x0D: {
        auto th = get_as<KThread>((uint32_t)c->x[0]);
        if (!th) { r = R_INVALID_HANDLE; break; }
        th->prio = (int)(uint32_t)c->x[1];
        break;
    }
    case 0x0E: {
        auto th = get_as<KThread>((uint32_t)c->x[2]);
        if (!th) { r = R_INVALID_HANDLE; break; }
        c->x[1] = (uint32_t)th->core;
        c->x[2] = th->affinity;
        break;
    }
    case 0x0F: {
        auto th = get_as<KThread>((uint32_t)c->x[0]);
        if (!th) { r = R_INVALID_HANDLE; break; }
        int core = (int)(uint32_t)c->x[1];
        if (core >= 0) th->core = core;
        if (c->x[2]) th->affinity = c->x[2];
        break;
    }
    case 0x11: {
        auto ev = get_as<KEvent>((uint32_t)c->x[0]);
        if (!ev) { r = R_INVALID_HANDLE; break; }
        ev->sig = true;
        wake_sync_waiters();
        break;
    }
    case 0x12:
    case 0x17: {
        auto ev = get_as<KEvent>((uint32_t)c->x[0]);
        if (!ev) { r = R_INVALID_HANDLE; break; }
        if (n == 0x17 && !ev->sig) r = R_INVALID_STATE;
        ev->sig = false;
        break;
    }
    case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
        auto shm = get_as<KSharedMemory>((uint32_t)c->x[0]);
        uint64_t addr = c->x[1], size = c->x[2];
        if (!shm) { r = R_INVALID_HANDLE; break; }
        if (size != ((shm->data.size() + kPage - 1) & ~(kPage - 1))) { r = R_INVALID_SIZE; break; }
        if (!memory().map(addr, size, kShared, (uint32_t)c->x[3])) { r = R_INVALID_MEMORY; break; }
        std::memcpy(memory().ptr(addr), shm->data.data(), shm->data.size());
        shm->maps.push_back(addr);
        break;
    }
    case 0x14: {  // UnmapSharedMemory(handle, addr, size)
        auto shm = get_as<KSharedMemory>((uint32_t)c->x[0]);
        if (!shm) { r = R_INVALID_HANDLE; break; }
        uint64_t addr = c->x[1];
        std::memcpy(shm->data.data(), memory().ptr(addr), shm->data.size());
        memory().unmap(addr, c->x[2]);
        shm->maps.erase(std::remove(shm->maps.begin(), shm->maps.end(), addr), shm->maps.end());
        break;
    }
    case 0x15: {  // CreateTransferMemory(addr, size, perm) -> handle
        auto tm = std::make_shared<KTransferMemory>();
        tm->addr = c->x[1];
        tm->size = c->x[2];
        tm->perm = (uint32_t)c->x[3];
        c->x[1] = add_handle(tm);
        break;
    }
    case 0x16: handles_.erase((uint32_t)c->x[0]); break;
    case 0x18: {  // WaitSynchronization(handles, count, timeout) -> index
        uint64_t hp = c->x[1];
        int count = (int)(uint32_t)c->x[2];
        int64_t timeout = (int64_t)c->x[3];
        std::vector<std::shared_ptr<KObject>> objs;
        for (int i = 0; i < count; i++) {
            auto o = get(memory().read32(hp + 4 * i));
            if (!o) { r = R_INVALID_HANDLE; break; }
            objs.push_back(o);
        }
        if (r) break;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout < 0 ? 0 : timeout);
        for (;;) {
            int idx = -1;
            for (int i = 0; i < count; i++)
                if (objs[i]->signaled()) { idx = i; break; }
            if (idx >= 0) { c->x[1] = (uint32_t)idx; r = R_OK; break; }
            if (t->cancel) { t->cancel = false; r = R_CANCELLED; break; }
            if (timeout == 0) { r = R_TIMED_OUT; break; }
            t->wait = KThread::Sync;
            int64_t left = timeout < 0 ? -1 : std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (timeout >= 0 && left <= 0) { r = R_TIMED_OUT; break; }
            uint32_t br = block(lk, t, left);
            if (br == R_TIMED_OUT) { r = R_TIMED_OUT; break; }
        }
        break;
    }
    case 0x19: {
        auto th = get_as<KThread>((uint32_t)c->x[0]);
        if (!th) { r = R_INVALID_HANDLE; break; }
        th->cancel = true;
        if (th->wait == KThread::Sync) wake(th.get(), R_CANCELLED);
        break;
    }
    case 0x1A: {  // ArbitrateLock(owner, addr, tag)
        uint32_t owner = (uint32_t)c->x[0], tag = (uint32_t)c->x[2];
        uint64_t addr = c->x[1];
        if (addr & 3) { r = R_INVALID_ADDRESS; break; }
        if (memory().read32(addr) != (owner | kHasWaiters)) break;
        t->wait = KThread::Mutex;
        t->wait_addr = addr;
        t->wait_tag = tag;
        r = block(lk, t, -1);
        break;
    }
    case 0x1B:
        if (c->x[0] & 3) { r = R_INVALID_ADDRESS; break; }
        unlock_mutex(c->x[0]);
        break;
    case 0x1C: {  // WaitProcessWideKeyAtomic(mutex, key, tag, timeout)
        uint64_t maddr = c->x[0], key = c->x[1];
        int64_t timeout = (int64_t)c->x[3];
        unlock_mutex(maddr);
        t->wait = KThread::CondVar;
        t->wait_key = key;
        t->wait_addr = maddr;
        t->wait_tag = (uint32_t)c->x[2];
        t->woken = false;
        waiters_.push_back(t);
        memory().write32(key, 1);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout < 0 ? 0 : timeout);
        r = R_OK;
        HoldPause pause;  // the lock is released while waiting
        while (!t->woken) {
            if (timeout >= 0 && t->wait == KThread::CondVar) {
                t->cv.wait_until(lk, deadline);
                if (!t->woken && t->wait == KThread::CondVar && std::chrono::steady_clock::now() >= deadline) {
                    waiters_.erase(std::remove(waiters_.begin(), waiters_.end(), t), waiters_.end());
                    t->wait = KThread::None;
                    if (!pick(KThread::CondVar, key)) memory().write32(key, 0);
                    r = R_TIMED_OUT;  // the guest re-acquires the mutex itself
                    break;
                }
            } else {
                t->cv.wait(lk);
            }
        }
        if (t->woken) r = t->wake_result;
        break;
    }
    case 0x1D: {  // SignalProcessWideKey(key, count)
        uint64_t key = c->x[0];
        int count = (int)(uint32_t)c->x[1], woken = 0;
        while (count <= 0 || woken < count) {
            KThread* w = pick(KThread::CondVar, key);
            if (!w) break;
            woken++;
            uint64_t ma = w->wait_addr;
            for (;;) {  // acquire the mutex on the waiter's behalf
                uint32_t v = memory().read32(ma);
                if (v == 0) {
                    uint32_t e = 0;
                    if (memory().cas32(ma, e, w->wait_tag)) { wake(w, R_OK); break; }
                } else {
                    uint32_t e = v;
                    if (memory().cas32(ma, e, v | kHasWaiters)) { w->wait = KThread::Mutex; break; }
                }
            }
        }
        if (!pick(KThread::CondVar, key)) memory().write32(key, 0);
        break;
    }
    case 0x1F: {  // ConnectToNamedPort(name) -> session handle
        char name[16] = {};
        std::memcpy(name, memory().ptr(c->x[1]), 12);
        auto port = make_named_port(name);
        if (!port) { log("[rt] unknown named port \"%s\"", name); r = 0xF201; break; }
        c->x[1] = new_session_handle(port);
        break;
    }
    case 0x21:    // SendSyncRequest(session): message in the thread's TLS
    case 0x22: {  // SendSyncRequestWithUserBuffer(buffer, size, session)
        uint32_t h = (uint32_t)(n == 0x21 ? c->x[0] : c->x[2]);
        auto s = get_as<KSession>(h);
        if (!s) { r = R_INVALID_HANDLE; break; }
        if (n == 0x21) ipc_process(c, *s, c->tpidrro, 0x100);
        else ipc_process(c, *s, c->x[0], c->x[1]);
        break;
    }
    case 0x24: c->x[1] = 0x51; break;
    case 0x25: {
        auto th = get_as<KThread>((uint32_t)c->x[1]);
        if (!th) { r = R_INVALID_HANDLE; break; }
        c->x[1] = th->id;
        break;
    }
    case 0x26: {  // Break(reason, arg, size)
        uint32_t reason = (uint32_t)c->x[0];
        std::string extra;
        if (c->x[2] == 4 && c->x[1]) extra = std::format(" result 0x{:X}", memory().read32(c->x[1]));
        if (reason & 0x80000000) {
            log("[guest] Break notification 0x%x%s", reason, extra.c_str());
            break;
        }
        lk.unlock();
        fatal(c, "guest called Break(reason 0x%x, arg 0x%llx, size 0x%llx)%s", reason, (unsigned long long)c->x[1],
              (unsigned long long)c->x[2], extra.c_str());
    }
    case 0x27: {
        std::string s((const char*)memory().ptr(c->x[0]), (size_t)c->x[1]);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        log("[guest] %s", s.c_str());
        break;
    }
    case 0x29: r = svc_get_info(c); break;
    case 0x2C: r = svc_map_physical(c, true); break;
    case 0x2D: r = svc_map_physical(c, false); break;
    case 0x2F: c->x[1] = c->x[2] = c->x[3] = c->x[4] = 0; break;
    case 0x32: case 0x36: case 0x5F: break;
    case 0x33: std::memset(memory().ptr(c->x[0]), 0, 0x320); break;
    case 0x34: {  // WaitForAddress(addr, type, value, timeout)
        uint64_t addr = c->x[0];
        int type = (int)(uint32_t)c->x[1];
        int32_t value = (int32_t)(uint32_t)c->x[2];
        int64_t timeout = (int64_t)c->x[3];
        int32_t cur = (int32_t)memory().read32(addr);
        if (type == 0 || type == 1) {
            uint32_t e = (uint32_t)cur;  // the guest updates the word without the kernel lock
            while ((int32_t)e < value && type == 1 && !memory().cas32(addr, e, e - 1)) {}
            if (!((int32_t)e < value)) { r = R_INVALID_STATE; break; }
        } else if (type == 2) {
            if (cur != value) { r = R_INVALID_STATE; break; }
        } else { r = R_INVALID_ENUM; break; }
        if (timeout == 0) { r = R_TIMED_OUT; break; }
        t->wait = KThread::Arbiter;
        t->wait_addr = addr;
        r = block(lk, t, timeout);
        break;
    }
    case 0x35: {  // SignalToAddress(addr, type, value, count)
        uint64_t addr = c->x[0];
        int type = (int)(uint32_t)c->x[1], count = (int)(uint32_t)c->x[3];
        int32_t value = (int32_t)(uint32_t)c->x[2];
        if (type == 1 || type == 2) {
            int waiting = count_waiters(KThread::Arbiter, addr);
            int32_t nv = value + 1;
            if (type == 2) {
                if (count <= 0) nv = waiting > 0 ? value - 2 : value + 1;
                else if (waiting == 0) nv = value + 1;
                else nv = waiting <= count ? value - 1 : value;
            }
            uint32_t e = (uint32_t)value;
            if (!memory().cas32(addr, e, (uint32_t)nv)) { r = R_INVALID_STATE; break; }
        } else if (type != 0) { r = R_INVALID_ENUM; break; }
        for (int k = 0; count <= 0 || k < count; k++) {
            KThread* w = pick(KThread::Arbiter, addr);
            if (!w) break;
            wake(w, R_OK);
        }
        break;
    }
    case 0x45: {
        auto ev = std::make_shared<KEvent>();
        c->x[1] = add_handle(ev);
        c->x[2] = add_handle(ev);
        break;
    }
    default:
        lk.unlock();
        fatal(c, "unimplemented system call 0x%x (%s) from %s", n, svc_name(n), describe(c->x[30]).c_str());
    }
    c->x[0] = r;
    if (g_trace && r) log("    -> result 0x%x", r);
}

}  // namespace rt

extern "C" {
void rt_svc(CPU* c, uint32_t imm, uint64_t pc) { rt::kernel().svc(c, imm, pc); }
uint64_t rt_cntpct(CPU* c) { return rt::ticks(); }
}
