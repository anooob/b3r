#pragma once
#include <cstdint>
#include <functional>
#include <set>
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
                        std::vector<uint64_t>& targets, const char** why = nullptr);

// True if the target of the indirect jump at br_pc may be computed from a local code address
// (arithmetic on registers), so it could land on any instruction of the function. False when the
// target is loaded from memory, passed in, or a constant: then it can only be another function
// or one of the function's own code_addresses, because no data pointer points into a function body.
bool is_computed_jump(const JumpTableInput& in, uint64_t fstart, uint64_t fend, uint64_t br_pc);

// Addresses inside [fstart, fend) that the function computes with ADR or ADRP+ADD.
void code_addresses(const JumpTableInput& in, uint64_t fstart, uint64_t fend, std::set<uint64_t>& out);

}  // namespace b3
