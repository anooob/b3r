// SPDX-License-Identifier: GPL-3.0-or-later
// Stand-in for the Eden header of the same path: only what its nvdrv and nvnflinger sources use.
#pragma once
#include "common/guest_memory_access.h"

namespace Core::Memory {
// Guest process memory, implemented over the runtime's address space (glue/host.cpp).
class Memory final : public GuestMemoryAccess {
public:
    u8* GetPointerSilent(Common::ProcessAddress vaddr) override;
    u8* GetSpan(VAddr src_addr, std::size_t size) override;
    bool ReadBlock(Common::ProcessAddress src, void* dst, std::size_t size) override;
    bool ReadBlockUnsafe(Common::ProcessAddress src, void* dst, std::size_t size) override;
    bool WriteBlock(Common::ProcessAddress dst, const void* src, std::size_t size) override;
    bool WriteBlockUnsafe(Common::ProcessAddress dst, const void* src, std::size_t size) override;
    bool ZeroBlock(Common::ProcessAddress dst, std::size_t size) override;
    void Write32(Common::ProcessAddress addr, u32 data) override;
    void RasterizerMarkRegionCached(Common::ProcessAddress vaddr, u64 size, bool cached) override;
};
} // namespace Core::Memory
