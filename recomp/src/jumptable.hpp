#pragma once
#include <cstdint>
#include <functional>
#include <vector>

namespace b3 {

struct JumpTableInput {
    std::function<uint32_t(uint64_t)> word;                    // instruction at address
    std::function<bool(uint64_t, int, uint64_t&)> read;        // little-endian read of 1/2/4/8 bytes
};

// Tries to resolve the targets of the indirect branch at br_pc. Returns false if the
// code does not match a recognised jump-table pattern (caller falls back).
// True if the indirect branch at br_pc jumps to a pointer loaded from memory at a fixed
// offset (virtual-call or GOT tail call): it leaves the function, so needs no labels.
bool is_indirect_tail_call(const JumpTableInput& in, uint64_t fstart, uint64_t br_pc);

bool resolve_jump_table(const JumpTableInput& in, uint64_t fstart, uint64_t fend, uint64_t br_pc,
                        std::vector<uint64_t>& targets);

}  // namespace b3
