#include "memory.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "profile.hpp"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace rt {

Memory& memory() {
    static Memory m;
    return m;
}

#ifdef _WIN32
// Placeholder APIs (Windows 10 1803+) are loaded at run time: their import library is not in
// the default link set.
bool Memory::init() {
    using VirtualAlloc2_t = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    using MapViewOfFile3_t = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    auto alloc2 = (VirtualAlloc2_t)(void*)GetProcAddress(kb, "VirtualAlloc2");
    auto map3 = (MapViewOfFile3_t)(void*)GetProcAddress(kb, "MapViewOfFile3");
    auto fail = [](const char* what) {
        std::fprintf(stderr, "guest memory setup failed: %s (error %lu)\n", what, GetLastError());
        return false;
    };
    if (!alloc2 || !map3) return fail("Windows 10 version 1803 or later is required");
    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                    (DWORD)(kPhysWindow >> 32), (DWORD)kPhysWindow, nullptr);
    if (!sec) return fail("CreateFileMapping");
    phys_ = (uint8_t*)MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, kPhysWindow);
    if (!phys_) return fail("MapViewOfFile");
    auto* b = (uint8_t*)alloc2(GetCurrentProcess(), nullptr, kAddressSpaceSize, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                               PAGE_NOACCESS, nullptr, 0);
    if (!b) return fail("reserving the guest address space");
    if (!VirtualFree(b, kPhysWindow, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return fail("splitting the placeholder");
    if (!map3(sec, GetCurrentProcess(), b, 0, kPhysWindow, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0))
        return fail("MapViewOfFile3");
    if (!alloc2(GetCurrentProcess(), b + kPhysWindow, kAddressSpaceSize - kPhysWindow,
                MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0))
        return fail("reserving the upper guest range");
    base_ = b;
    page_.resize(kPhysWindow / kPage);
    return true;
}
static bool host_commit(uint8_t* p, uint64_t size) { return VirtualAlloc(p, size, MEM_COMMIT, PAGE_READWRITE) != nullptr; }
static void host_decommit(uint8_t* p, uint64_t size) { VirtualFree(p, size, MEM_DECOMMIT); }
static bool host_protect(uint8_t* p, uint64_t size, int access) {  // 0 none, 1 read, 2 read/write
    DWORD old;
    return VirtualProtect(p, size, access == 0 ? PAGE_NOACCESS : access == 1 ? PAGE_READONLY : PAGE_READWRITE, &old);
}
#else
bool Memory::init() {
    int fd = memfd_create("b3-guest", 0);
    if (fd < 0 || ftruncate(fd, kPhysWindow)) { std::perror("memfd"); return false; }
    void* ph = mmap(nullptr, kPhysWindow, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
    void* p = mmap(nullptr, kAddressSpaceSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ph == MAP_FAILED || p == MAP_FAILED ||
        mmap(p, kPhysWindow, PROT_NONE, MAP_SHARED | MAP_NORESERVE | MAP_FIXED, fd, 0) == MAP_FAILED) {
        std::perror("guest memory setup");
        return false;
    }
    phys_ = (uint8_t*)ph;
    base_ = (uint8_t*)p;
    page_.resize(kPhysWindow / kPage);
    return true;
}
static bool host_commit(uint8_t* p, uint64_t size) { return mprotect(p, size, PROT_READ | PROT_WRITE) == 0; }
static void host_decommit(uint8_t* p, uint64_t size) {
    madvise(p, size, MADV_DONTNEED);
    mprotect(p, size, PROT_NONE);
}
static bool host_protect(uint8_t* p, uint64_t size, int access) {
    return mprotect(p, size, access == 0 ? PROT_NONE : access == 1 ? PROT_READ : PROT_READ | PROT_WRITE) == 0;
}
#endif

// Section pages cannot be decommitted: unmapping makes the guest view inaccessible, and mapping
// again clears the pages that were in use before.
bool Memory::commit(uint64_t addr, uint64_t size) {
    uint64_t lo_end = std::min(addr + size, kPhysWindow);
    if (addr < kPhysWindow) {
        std::lock_guard g(track_);
        if (!host_commit(base_ + addr, lo_end - addr)) return false;
        for (uint64_t a = addr; a < lo_end; a += kPage) {
            uint8_t& f = page_[a / kPage];
            if (f & kTouched) std::memset(phys_ + a, 0, kPage);
            f = kTouched | kMapped;
        }
    }
    uint64_t hi = std::max(addr, kPhysWindow);
    return hi >= addr + size || host_commit(base_ + hi, addr + size - hi);
}

void Memory::decommit(uint64_t addr, uint64_t size) {
    uint64_t lo_end = std::min(addr + size, kPhysWindow);
    if (addr < kPhysWindow) {
        std::lock_guard g(track_);
        for (uint64_t a = addr; a < lo_end; a += kPage) {  // the range may include pages that were never committed
            uint8_t& f = page_[a / kPage];
            if (f & kMapped) host_protect(base_ + a, kPage, 0);
            f &= kTouched;
        }
    }
    uint64_t hi = std::max(addr, kPhysWindow);
    if (hi < addr + size) host_decommit(base_ + hi, addr + size - hi);
}

uint8_t* Memory::phys_ptr(uint64_t a) {
    if (a >= kPhysWindow) return nullptr;
    std::lock_guard g(track_);
    return page_[a / kPage] & kMapped ? phys_ + a : nullptr;
}

void Memory::mark_cached(uint64_t addr, uint64_t size, bool cached) {
    uint64_t a = addr & ~(kPage - 1), end = std::min((addr + size + kPage - 1) & ~(kPage - 1), kPhysWindow);
    std::lock_guard g(track_);
    while (a < end) {  // protect runs of mapped pages with one call
        while (a < end && !(page_[a / kPage] & kMapped)) a += kPage;
        uint64_t run = a;
        for (; a < end && (page_[a / kPage] & kMapped); a += kPage) {
            uint8_t& f = page_[a / kPage];
            f = cached ? (f | kCached) & ~kLifted : f & ~(kCached | kLifted);
        }
        if (a > run) host_protect(base_ + run, a - run, cached ? 1 : 2);
    }
}

void Memory::collect_lifted(const std::function<void(uint64_t, uint64_t)>& f) {
    std::vector<std::pair<uint64_t, std::unique_ptr<uint8_t[]>>> pages;
    {
        std::lock_guard g(track_);
        for (auto& [a, before] : lifted_) {
            uint8_t& fl = page_[a / kPage];
            if (!(fl & kLifted)) continue;  // released or protected again in the meantime
            fl &= ~kLifted;
            host_protect(base_ + a, kPage, 1);
            pages.emplace_back(a, std::move(before));
        }
        lifted_.clear();
    }
    // Later writes fault again, so comparing after protecting misses none of the earlier ones.
    for (auto& [a, before] : pages) {
        const uint8_t* now = phys_ + a;
        auto changed = [&](uint64_t o) { return std::memcmp(before.get() + o, now + o, kDirtyGrain) != 0; };
        for (uint64_t o = 0; o < kPage;) {
            if (!changed(o)) {
                o += kDirtyGrain;
                continue;
            }
            uint64_t start = o;
            while (o < kPage && changed(o)) o += kDirtyGrain;
            f(a + start, o - start);
        }
    }
}

bool Memory::handle_fault(uint64_t addr, bool write) {
    if (!write || addr >= kPhysWindow) return false;
    if (!prof::g_on) return handle_write_fault(addr);
    const uint64_t t0 = prof::now_ns();
    const bool r = handle_write_fault(addr);
    prof::fault(t0, prof::now_ns());
    return r;
}

bool Memory::handle_write_fault(uint64_t addr) {
    uint64_t page = addr & ~(kPage - 1);
    {
        std::lock_guard g(track_);
        uint8_t f = page_[page / kPage];
        if (!(f & kMapped)) return false;
        if (!(f & kCached) || (f & kLifted)) return true;  // released by another thread in the meantime
    }
    if (on_write_) on_write_(page);
    std::lock_guard g(track_);
    uint8_t& f = page_[page / kPage];
    if ((f & kMapped) && (f & kCached) && !(f & kLifted)) {
        f |= kLifted;
        auto& before = lifted_[page];  // an older copy is kept: it covers more writes
        if (!before) {
            before = std::make_unique<uint8_t[]>(kPage);
            std::memcpy(before.get(), phys_ + page, kPage);
        }
        host_protect(base_ + page, kPage, 2);
    }
    return true;
}

void Memory::carve(uint64_t addr, uint64_t size) {
    uint64_t end = addr + size;
    auto it = regions_.lower_bound(addr);
    if (it != regions_.begin()) {
        auto prev = std::prev(it);
        if (prev->second.addr + prev->second.size > addr) it = prev;
    }
    while (it != regions_.end() && it->second.addr < end) {
        Region r = it->second;
        it = regions_.erase(it);
        uint64_t rend = r.addr + r.size;
        if (r.addr < addr) {
            Region left = r;
            left.size = addr - r.addr;
            regions_[left.addr] = left;
        }
        if (rend > end) {
            Region right = r;
            right.addr = end;
            right.size = rend - end;
            regions_[right.addr] = right;
            break;
        }
    }
}

bool Memory::is_free(uint64_t addr, uint64_t size) {
    std::lock_guard g(mtx_);
    uint64_t end = addr + size;
    auto it = regions_.lower_bound(addr);
    if (it != regions_.end() && it->second.addr < end) return false;
    if (it != regions_.begin()) {
        auto prev = std::prev(it);
        if (prev->second.addr + prev->second.size > addr) return false;
    }
    return true;
}

bool Memory::map(uint64_t addr, uint64_t size, uint32_t state, uint32_t perm) {
    if ((addr | size) & (kPage - 1) || !size || addr + size > kAddressSpaceSize) return false;
    std::lock_guard g(mtx_);
    if (!is_free(addr, size)) return false;
    if (!commit(addr, size)) {
        std::fprintf(stderr, "host commit failed for 0x%llx+0x%llx\n", (unsigned long long)addr, (unsigned long long)size);
        return false;
    }
    regions_[addr] = Region{addr, size, state, perm, 0};
    return true;
}

void Memory::unmap(uint64_t addr, uint64_t size) {
    std::lock_guard g(mtx_);
    carve(addr, size);
    decommit(addr, size);
}

void Memory::set_perm(uint64_t addr, uint64_t size, uint32_t perm) {
    std::lock_guard g(mtx_);
    Region q = query(addr);
    if (q.state == kFree) return;
    carve(addr, size);
    Region r = q;
    r.addr = addr;
    r.size = size;
    r.perm = perm;
    regions_[addr] = r;
}

void Memory::set_attr(uint64_t addr, uint64_t size, uint32_t mask, uint32_t value) {
    std::lock_guard g(mtx_);
    Region q = query(addr);
    if (q.state == kFree) return;
    carve(addr, size);
    Region r = q;
    r.addr = addr;
    r.size = size;
    r.attr = (r.attr & ~mask) | (value & mask);
    regions_[addr] = r;
}

Region Memory::query(uint64_t addr) {
    std::lock_guard g(mtx_);
    if (addr >= kAddressSpaceSize) return Region{kAddressSpaceSize, 0ull - kAddressSpaceSize, kInaccessible, kNone, 0};
    auto it = regions_.upper_bound(addr);
    uint64_t lo = 0, hi = kAddressSpaceSize;
    if (it != regions_.begin()) {
        auto prev = std::prev(it);
        if (addr < prev->second.addr + prev->second.size) return prev->second;
        lo = prev->second.addr + prev->second.size;
    }
    if (it != regions_.end()) hi = it->second.addr;
    return Region{lo, hi - lo, kFree, kNone, 0};
}

uint64_t Memory::find_free(uint64_t lo, uint64_t hi, uint64_t size) {
    std::lock_guard g(mtx_);
    uint64_t a = lo;
    while (a + size <= hi) {
        Region r = query(a);
        if (r.state == kFree && r.addr + r.size >= a + size) return a;
        a = r.addr + r.size;
    }
    return 0;
}

uint64_t Memory::read64(uint64_t a) const { return __atomic_load_n((uint64_t*)(base_ + a), __ATOMIC_SEQ_CST); }
uint32_t Memory::read32(uint64_t a) const { return __atomic_load_n((uint32_t*)(base_ + a), __ATOMIC_SEQ_CST); }
void Memory::write32(uint64_t a, uint32_t v) { __atomic_store_n((uint32_t*)(base_ + a), v, __ATOMIC_SEQ_CST); }
void Memory::write64(uint64_t a, uint64_t v) { __atomic_store_n((uint64_t*)(base_ + a), v, __ATOMIC_SEQ_CST); }
bool Memory::cas32(uint64_t a, uint32_t& expected, uint32_t desired) {
    return __atomic_compare_exchange_n((uint32_t*)(base_ + a), &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

}  // namespace rt
