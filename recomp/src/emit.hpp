#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace b3 {

// Direct control-flow facts about one instruction, used to place labels.
struct Flow {
    enum Kind { None, Jump, CondJump, Call, IndirectJump, IndirectCall, Return, Stop };
    Kind kind = None;
    uint64_t target = 0;
};
Flow flow_of(uint32_t w, uint64_t pc);

// Emits C for one function, instruction by instruction.
class Emitter {
public:
    uint64_t fstart = 0, fend = 0;
    std::function<bool(uint64_t)> is_function;  // address is a known function start
    std::function<uint32_t(uint64_t)> word;     // instruction word at an address (0 outside the image)
    std::function<bool(uint64_t)> is_label;     // address needs a label in this function
    bool ij_switch = false;                     // unresolved indirect jumps go through the function's b3_ij switch
    bool check_calls = false;                   // debugging: verify callee-saved registers after each call
    const std::map<uint64_t, std::vector<uint64_t>>* jump_tables = nullptr;  // resolved BR targets
    std::string out;

    // Appends C for the instruction; returns false (and appends a trap) if unsupported.
    bool emit(uint32_t w, uint64_t pc);

private:
    bool emit_dp_imm(uint32_t w, uint64_t pc);
    bool emit_branch_sys(uint32_t w, uint64_t pc);
    bool emit_ldst(uint32_t w, uint64_t pc);
    bool emit_dp_reg(uint32_t w, uint64_t pc);
    bool emit_fp(uint32_t w, uint64_t pc);
    bool emit_simd(uint32_t w, uint64_t pc);
    bool emit_simd_ldst(uint32_t w, uint64_t pc);

    std::string jump_to(uint64_t t) const;
    std::string call_to(uint64_t t, uint64_t ret) const;
    std::string indirect_jump(const std::string& target_expr) const;
    void line(const std::string& s) { out += "    "; out += s; out += '\n'; }
};

std::string fn_name(uint64_t addr);
std::string label_name(uint64_t addr);

}  // namespace b3
