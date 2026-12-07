#pragma once
// Guest address space: a 39-bit range reserved in the host process. Guest address A
// lives at base() + A. Pages are committed when the guest maps them; the mapping
// table answers svcQueryMemory.
//
// The first kPhysWindow bytes are backed by a shared section that is mapped twice:
// once in the guest range, and once at phys_base(), which is always writable. The GPU
// uses the second view, so pages of the guest view can be write-protected to detect
// guest writes to data the GPU has cached. Everything the GPU can see (module data,
// heap) lives in this window.
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace rt {

constexpr uint64_t kPage = 0x1000;
constexpr uint64_t kAddressSpaceSize = 1ull << 39;
constexpr uint64_t kPhysWindow = 1ull << 33;
constexpr uint64_t kDirtyGrain = 64;  // granularity of reported guest writes, as in Eden's GPUDirtyMemoryManager

// svc::MemoryState values reported to the guest
enum State : uint32_t {
    kFree = 0x00, kIo = 0x01, kStatic = 0x02, kCode = 0x03, kCodeData = 0x04, kNormal = 0x05, kShared = 0x06,
    kAlias = 0x07, kAliasCode = 0x08, kAliasCodeData = 0x09, kIpc = 0x0A, kStack = 0x0B, kThreadLocal = 0x0C,
    kTransfered = 0x0D, kSharedTransfered = 0x0E, kSharedCode = 0x0F, kInaccessible = 0x10,
};
enum Perm : uint32_t { kNone = 0, kR = 1, kW = 2, kX = 4, kRW = 3, kRX = 5 };

struct Region {
    uint64_t addr = 0, size = 0;
    uint32_t state = kFree, perm = kNone, attr = 0;
};

class Memory {
public:
    bool init();
    uint8_t* base() const { return base_; }
    uint8_t* ptr(uint64_t a) const { return base_ + a; }

    // Commits [addr, addr+size) zero-filled and records it. Returns false on overlap with mapped memory.
    bool map(uint64_t addr, uint64_t size, uint32_t state, uint32_t perm);
    void unmap(uint64_t addr, uint64_t size);
    void set_perm(uint64_t addr, uint64_t size, uint32_t perm);
    void set_attr(uint64_t addr, uint64_t size, uint32_t mask, uint32_t value);
    Region query(uint64_t addr);
    bool is_free(uint64_t addr, uint64_t size);
    // Finds a free, page-aligned range of `size` bytes inside [lo, hi).
    uint64_t find_free(uint64_t lo, uint64_t hi, uint64_t size);

    uint64_t read64(uint64_t a) const;
    uint32_t read32(uint64_t a) const;
    void write32(uint64_t a, uint32_t v);
    void write64(uint64_t a, uint64_t v);
    bool cas32(uint64_t a, uint32_t& expected, uint32_t desired);

    // ---- GPU write tracking (pages below kPhysWindow) ----
    uint8_t* phys_base() const { return phys_; }
    // Host pointer for GPU access, or null if the page is unmapped or outside the window.
    uint8_t* phys_ptr(uint64_t a);
    // Marks pages as cached by the GPU (guest writes fault) or releases them.
    void mark_cached(uint64_t addr, uint64_t size, bool cached);
    // Called on the faulting thread when the guest writes to a cached page.
    void set_write_handler(std::function<void(uint64_t page)> h) { on_write_ = std::move(h); }
    // Pages that stayed cached after the handler ran were made writable so that the guest could
    // go on. This protects them again and reports the kDirtyGrain pieces of each that changed
    // since the fault. Whole pages would be wrong: the GPU would replace results it wrote to the
    // rest of the page with the stale bytes in guest memory.
    void collect_lifted(const std::function<void(uint64_t addr, uint64_t size)>& f);
    // Access-violation entry point; returns true if the access can be retried.
    bool handle_fault(uint64_t addr, bool write);

private:
    bool handle_write_fault(uint64_t addr);
    enum PageFlag : uint8_t { kTouched = 1, kMapped = 2, kCached = 4, kLifted = 8 };
    bool commit(uint64_t addr, uint64_t size);
    void decommit(uint64_t addr, uint64_t size);
    void carve(uint64_t addr, uint64_t size);  // remove records overlapping the range (splitting edges)
    uint8_t* base_ = nullptr;
    uint8_t* phys_ = nullptr;
    std::vector<uint8_t> page_;  // PageFlag bits for the window, guarded by track_
    std::unordered_map<uint64_t, std::unique_ptr<uint8_t[]>> lifted_;  // page -> its content at the fault
    std::mutex track_;
    std::function<void(uint64_t)> on_write_;
    std::map<uint64_t, Region> regions_;
    std::recursive_mutex mtx_;
};

Memory& memory();

}  // namespace rt
