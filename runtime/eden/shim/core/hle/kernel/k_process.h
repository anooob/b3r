// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include <memory>

#include "common/assert.h"
#include "common/common_types.h"
#include "common/literals.h"
#include "common/typed_address.h"
#include "core/memory.h"

#define R_ASSERT(x) ASSERT((x).IsSuccess())

namespace Kernel {
using KProcessAddress = Common::ProcessAddress;

struct ShimResult {
    bool IsSuccess() const { return true; }
};
enum class KMemoryPermission : u32 { None = 0 };

namespace Svc {
enum class MemoryState : u32 { Free = 0, Normal = 5 };
struct PageInfo {};
struct MemoryInfo {
    u64 base_address;
    u64 size;
    MemoryState state;
};
} // namespace Svc

struct KMemoryInfo {
    Svc::MemoryInfo GetSvcMemoryInfo() const { return {}; }
};

class KProcessPageTable {
public:
    KProcessPageTable& GetBasePageTable() { return *this; }
    KProcessAddress GetHeapRegionStart() const { return KProcessAddress{0}; }
    ShimResult QueryInfo(KMemoryInfo*, Svc::PageInfo*, KProcessAddress) { return {}; }
    // The runtime does not track device-address-space locks.
    ShimResult LockForMapDeviceAddressSpace(bool*, KProcessAddress, size_t, KMemoryPermission, bool, bool) { return {}; }
    ShimResult UnlockForDeviceAddressSpace(KProcessAddress, size_t) { return {}; }
};

class KProcess {
public:
    // False skips Container::OpenSession's preallocation of one device range for the whole heap
    // (an optimisation that needs the full memory map); handles are then mapped one by one.
    bool IsApplication() const { return false; }
    u64 GetProgramId() const { return program_id; }
    Core::Memory::Memory& GetMemory() { return memory; }
    KProcessPageTable& GetPageTable() { return page_table; }

    u64 program_id{};
    Core::Memory::Memory memory;
    KProcessPageTable page_table;
};
} // namespace Kernel
