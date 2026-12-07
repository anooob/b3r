#pragma once
// High-level emulation of the Horizon kernel: handles, threads, synchronisation and
// the memory system calls. Guest threads run on host threads; all kernel state is
// protected by one lock (system calls are rare compared to guest code).
#include <atomic>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "b3cpu.h"
#include "profile.hpp"

namespace rt {

struct KObject {
    virtual ~KObject() = default;
    virtual bool signaled() const { return false; }
    virtual const char* kind() const = 0;
};

struct KEvent : KObject {
    std::atomic<bool> sig{false};
    bool signaled() const override { return sig; }
    const char* kind() const override { return "event"; }
};

// Shared memory created by a service. Writes go to the backing store and to every
// current guest mapping (guest memory is flat, so mappings are copies kept in sync).
struct KSharedMemory : KObject {
    std::vector<uint8_t> data;
    std::vector<uint64_t> maps;
    explicit KSharedMemory(size_t size) : data(size) {}
    void write(size_t off, const void* src, size_t n);
    template <class T>
    void put(size_t off, const T& v) { write(off, &v, sizeof v); }
    const char* kind() const override { return "shared memory"; }
};

// Guest memory lent to a service (svcCreateTransferMemory). Services access it in place.
struct KTransferMemory : KObject {
    uint64_t addr = 0, size = 0;
    uint32_t perm = 0;
    const char* kind() const override { return "transfer memory"; }
};

struct HostFiber;
struct KThread : KObject {
    CPU cpu{};
    uint64_t entry = 0, arg = 0, stack_top = 0, tls = 0, id = 0, affinity = 1;
    int prio = 44, core = 0;
    uint32_t handle = 0;
    bool started = false, exited = false, cancel = false;
    std::jmp_buf exit_jmp;
    CPU* active = &cpu;  // registers of the fiber running on this thread (fiber.cpp)
    HostFiber *fiber = nullptr, *left_fiber = nullptr;

    enum Wait { None, Mutex, CondVar, Arbiter, Sync } wait = None;
    uint64_t wait_addr = 0, wait_key = 0;
    uint32_t wait_tag = 0;
    bool woken = false;
    uint32_t wake_result = 0;
    std::condition_variable cv;

    bool signaled() const override { return exited; }
    const char* kind() const override { return "thread"; }
};

struct ProcessInfo {
    uint64_t stack_size = 0x100000;
    int prio = 44, core = 0;
    uint64_t program_id = 0;
};

class Kernel {
public:
    // Creates the main thread at `entry` and runs until the guest process exits.
    int boot(uint64_t entry, const ProcessInfo& pi);
    void svc(CPU* c, uint32_t imm, uint64_t pc);
    static void thread_entry_trampoline(void* p);  // host thread entry
    // Adds an object to the handle table. Callers (IPC handlers) run with the kernel lock held.
    uint32_t new_handle(std::shared_ptr<KObject> o) { return add_handle(std::move(o)); }
    // Event signalling for services. *_locked variants assume the kernel lock is held
    // (true inside IPC handlers); the others take it (for host-side threads).
    void signal_locked(KEvent& e) { e.sig = true; wake_sync_waiters(); }
    void clear_locked(KEvent& e) { e.sig = false; }
    template <class F>
    void locked(F&& f) { lock_timed("locked"); std::lock_guard g(k_, std::adopt_lock); f(); }
    void signal(KEvent& e) { lock_timed("signal"); std::lock_guard g(k_, std::adopt_lock); signal_locked(e); }
    // For GPU threads, which may hold renderer locks that a guest thread inside a system call is
    // waiting for: sets the flag at once and wakes waiters from a helper thread.
    void signal_async(KEvent& e);
    // Runs f without the kernel lock, from inside an IPC handler (for calls that may block).
    template <class F>
    void unlocked(F&& f) {
        if (!prof::g_on) {
            k_.unlock();
            f();
            k_.lock();
            return;
        }
        prof::hold_pause();
        k_.unlock();
        const uint64_t t0 = prof::now_ns();
        f();
        prof::event("call", prof::hold_detail(), t0, prof::now_ns());
        lock_timed(prof::hold_detail());
        prof::hold_resume();
    }
    // Takes the kernel lock; with B3_PROFILE, notes how long that took.
    void lock_timed(const char* why) {
        if (!prof::g_on) return k_.lock();
        const uint64_t t0 = prof::now_ns();
        k_.lock();
        prof::lock_wait(why, t0, prof::now_ns());
    }

private:
    using Lock = std::unique_lock<std::mutex>;

    uint32_t add_handle(std::shared_ptr<KObject> o);
    std::shared_ptr<KObject> get(uint32_t h);
    template <class T>
    std::shared_ptr<T> get_as(uint32_t h) { return std::dynamic_pointer_cast<T>(get(h)); }
    uint64_t kmap_alloc(uint64_t size, uint32_t state, uint32_t perm);

    std::shared_ptr<KThread> create_thread(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core);
    void start_thread(std::shared_ptr<KThread> t);
    static void thread_main(KThread* t);
    [[noreturn]] void exit_current_thread();

    // waiting
    uint32_t block(Lock& lk, KThread* t, int64_t timeout_ns);
    void wake(KThread* t, uint32_t result);
    KThread* pick(KThread::Wait kind, uint64_t addr_or_key);
    int count_waiters(KThread::Wait kind, uint64_t addr_or_key);
    void wake_sync_waiters();
    void unlock_mutex(uint64_t addr);

    // system calls
    uint32_t svc_set_heap_size(CPU* c);
    uint32_t svc_map_memory(CPU* c, bool map);
    uint32_t svc_query_memory(CPU* c);
    uint32_t svc_create_thread(CPU* c);
    uint32_t svc_get_info(CPU* c);
    uint32_t svc_map_physical(CPU* c, bool map);

    std::mutex k_;
    std::unordered_map<uint32_t, std::shared_ptr<KObject>> handles_;
    std::vector<std::shared_ptr<KThread>> threads_;
    std::vector<KThread*> waiters_;
    std::map<uint64_t, uint64_t> aliases_;  // MapMemory: dst -> src
    uint32_t next_handle_ = 0x200;
    uint64_t next_thread_id_ = 0x100;
    uint64_t heap_size_ = 0;
    uint64_t kmap_next_ = 0;
    int live_threads_ = 0;
    std::condition_variable all_exited_;
    ProcessInfo pi_;
};

Kernel& kernel();
CPU* current_cpu();

}  // namespace rt
