// Jump-table resolution for `BR Xn` by backward pattern matching.
//
// Recognised shape (what clang emits for dense switches):
//     cmp   wI, #N            ; bound
//     b.hi  default           ; (or b.hs / b.ls / b.lo)
//     ...
//     adrp  xT, table ; add xT, xT, :lo12:table
//     [adr  xB, base]         ; or base == table
//     ldr{b,h,,sw} wE, [xT, xI{, lsl #k}]
//     add   xD, xB, xE{, sxtw|lsl #s}
//     br    xD
// The table is read from the image and every target must fall inside the function.
#include "jumptable.hpp"

#include <set>
#include <unordered_map>
#include <unordered_set>

#include "emit.hpp"
#include "emit_util.hpp"

namespace b3 {
using namespace util;
namespace {

constexpr int kWindow = 40;         // instructions searched backwards for the jump sequence itself
constexpr int kConstWindow = 400;   // table/base addresses may be hoisted far above (e.g. out of a loop)
constexpr uint64_t kMaxScan = 1024; // entries read from a table whose bound is unknown

bool writes_reg(uint32_t w, int r) {
    uint32_t op0 = (w >> 25) & 0xF;
    int rd = w & 31;
    if ((w >> 26) == 0x25 || (w & 0xFFFFFC1F) == 0xD63F0000) return r <= 18 || r == 30;  // BL / BLR clobber
    if ((op0 & 0b1110) == 0b1000 || (op0 & 0b0111) == 0b0101) return rd == r;            // data processing
    if ((op0 & 0b0101) == 0b0100) {                                                      // loads and stores
        bool V = (w >> 26) & 1;
        int rn = (w >> 5) & 31;
        if ((w & 0x3A000000) == 0x28000000) {  // pair
            bool L = (w >> 22) & 1, wb = ((w >> 23) & 3) == 1 || ((w >> 23) & 3) == 3;
            return (wb && rn == r) || (L && !V && (rd == r || (int)((w >> 10) & 31) == r));
        }
        if ((w & 0x3B000000) == 0x38000000 || (w & 0x3B000000) == 0x39000000) {
            bool wb = !((w >> 24) & 1) && !((w >> 21) & 1) && (((w >> 10) & 3) == 1 || ((w >> 10) & 3) == 3);
            bool load = ((w >> 22) & 3) != 0;
            return (wb && rn == r) || (load && !V && rd == r);
        }
        if ((w & 0x3B000000) == 0x18000000) return !V && rd == r;  // literal
        if ((w & 0x3F000000) == 0x08000000) return rd == r || (int)((w >> 16) & 31) == r;
        return false;
    }
    if ((op0 & 0b0111) == 0b0111) {  // FP/SIMD -> general register moves and conversions
        if ((w & 0x5F20FC00) == 0x1E200000 || (w & 0x9FE08400) == 0x0E000400) return rd == r;
        return false;
    }
    if ((w & 0xFFF00000) == 0xD5300000) return rd == r;  // MRS
    return false;
}

// Instructions that write NZCV (or may, like calls).
bool sets_flags(uint32_t w) {
    bool S = (w >> 29) & 1;
    if (S && ((w & 0x1F000000) == 0x11000000 || (w & 0x1F000000) == 0x0B000000)) return true;  // ADDS/SUBS
    if ((w & 0x7F800000) == 0x72000000 || (w & 0x7F000000) == 0x6A000000) return true;         // ANDS
    if (S && (w & 0x1FE00000) == 0x1A000000) return true;                                     // ADCS/SBCS
    if (S && (w & 0x1FE00000) == 0x1A400000) return true;                                     // CCMP/CCMN
    if ((w & 0x5F203C00) == 0x1E202000 || (w & 0x5F200C00) == 0x1E200400) return true;        // FCMP/FCCMP
    if ((w & 0xFFFFFFE0) == 0xD51B4200 || (w & 0xFFF8F01F) == 0xD500401F) return true;        // MSR NZCV, CFINV/flag ops
    if ((w & 0xFC000000) == 0x94000000 || (w & 0xFFFFFC1F) == 0xD63F0000) return true;        // calls
    return false;
}

struct Ctx {
    const JumpTableInput& in;
    uint64_t fstart, fend;
    Ctx(const JumpTableInput& i, uint64_t s, uint64_t e) : in(i), fstart(s), fend(e) {}

    // pc of the closest instruction before `pc` that writes register r, or 0.
    // A wrongly chosen definition can only yield a wrong target set, and every
    // switch keeps a default that traps loudly in rt_dispatch, so errors are visible.
    uint64_t find_def(int r, uint64_t pc, int window = kWindow) const {
        for (int k = 1; k <= window; k++) {
            uint64_t p = pc - 4 * k;
            if (p < fstart) return 0;
            if (writes_reg(in.word(p), r)) return p;
        }
        return 0;
    }

    // Compile-time constant value of register r just before pc (ADRP/ADD/ADR/MOV chains).
    bool const_value(int r, uint64_t pc, uint64_t& out, int depth = 0) const {
        if (depth > 4) return false;
        uint64_t d = find_def(r, pc, kConstWindow);
        if (!d) return false;
        uint32_t w = in.word(d);
        if ((w & 0x9F000000) == 0x90000000) {  // ADRP
            out = (d & ~0xFFFull) + ((uint64_t)sext((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3), 21) << 12);
            return true;
        }
        if ((w & 0x9F000000) == 0x10000000) {  // ADR
            out = d + (uint64_t)sext((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3), 21);
            return true;
        }
        if ((w & 0xFF800000) == 0x91000000) {  // ADD Xd, Xn, #imm
            uint64_t imm = (w >> 10) & 0xFFF, base;
            if ((w >> 22) & 1) imm <<= 12;
            if (!const_value((w >> 5) & 31, d, base, depth + 1)) return false;
            out = base + imm;
            return true;
        }
        if ((w & 0xFFE0FFE0) == 0xAA0003E0) return const_value((w >> 16) & 31, d, out, depth + 1);  // MOV Xd, Xm
        return false;
    }

    // Branch sources inside the function for each target (built on first use).
    mutable std::unordered_map<uint64_t, std::vector<uint64_t>> branch_preds;
    mutable bool preds_built = false;

    void build_preds() const {
        if (preds_built) return;
        preds_built = true;
        for (uint64_t p = fstart; p < fend; p += 4) {
            Flow f = flow_of(in.word(p), p);
            if ((f.kind == Flow::Jump || f.kind == Flow::CondJump) && f.target >= fstart && f.target < fend)
                branch_preds[f.target].push_back(p);
        }
    }

    bool falls_through(uint64_t p) const {
        Flow::Kind k = flow_of(in.word(p), p).kind;
        return k != Flow::Jump && k != Flow::IndirectJump && k != Flow::Return && k != Flow::Stop;
    }

    // Constant values of register r that reach the instruction at use_pc along the control-flow
    // graph (for addresses set up far away, e.g. a table address kept in a callee-saved register
    // across a loop, or different tables on different paths). Fails if any reaching definition is
    // not a constant or the function entry is reached without one.
    bool reaching_consts(int r, uint64_t use_pc, std::set<uint64_t>& vals, int depth = 0) const {
        if (depth > 4) return false;
        build_preds();
        std::vector<uint64_t> work;
        std::unordered_set<uint64_t> seen;
        auto push_preds = [&](uint64_t p) {
            if (p > fstart && falls_through(p - 4)) work.push_back(p - 4);
            auto it = branch_preds.find(p);
            if (it != branch_preds.end()) work.insert(work.end(), it->second.begin(), it->second.end());
            return p > fstart || it != branch_preds.end();
        };
        if (use_pc == fstart) return false;
        push_preds(use_pc);
        while (!work.empty()) {
            uint64_t p = work.back();
            work.pop_back();
            if (!seen.insert(p).second) continue;
            if (writes_reg(in.word(p), r)) {
                uint64_t v;
                uint32_t w = in.word(p);
                if (const_value(r, p + 4, v)) {
                    vals.insert(v);
                } else if ((w & 0xFFE0FFE0) == 0xAA0003E0) {  // MOV Xr, Xm (e.g. restoring a saved copy)
                    if (!reaching_consts((w >> 16) & 31, p, vals, depth + 1)) return false;
                } else {
                    return false;
                }
                if (vals.size() > 16) return false;
                continue;
            }
            if (p == fstart) return false;  // reaches the entry: value comes from the caller
            push_preds(p);
        }
        return !vals.empty();
    }

    bool const_any(int r, uint64_t pc, std::set<uint64_t>& vals) const {
        uint64_t v;
        if (const_value(r, pc, v)) {
            vals.insert(v);
            return true;
        }
        return reaching_consts(r, pc, vals);
    }

    // Number of table entries from the bounds check guarding index register `idx`.
    static bool is_cmp_imm(uint32_t w, int idx, uint64_t& imm) {
        if ((w & 0x7F80001F) != 0x7100001F || (int)((w >> 5) & 31) != idx) return false;  // CMP wI/xI, #imm
        imm = (w >> 10) & 0xFFF;
        if ((w >> 22) & 1) imm <<= 12;
        return true;
    }

    static bool count_from(int cond, uint64_t imm, uint64_t& count) {
        if (cond == 8 || cond == 9) count = imm + 1;   // HI / LS
        else if (cond == 2 || cond == 3) count = imm;  // HS / LO
        else return false;
        return count > 0 && count <= 4096;
    }

    // Comparison reaching the conditional branch at b_pc along the control-flow graph, for a bound
    // check in another block than the branch. Every path must end in the same CMP of idx, with no
    // other flag write or write to idx in between.
    bool cmp_reaching(int idx, uint64_t b_pc, uint64_t& imm_out) const {
        build_preds();
        std::vector<uint64_t> work;
        std::unordered_set<uint64_t> seen;
        bool found = false;
        auto push_preds = [&](uint64_t p) {
            if (p > fstart && falls_through(p - 4)) work.push_back(p - 4);
            auto it = branch_preds.find(p);
            if (it != branch_preds.end()) work.insert(work.end(), it->second.begin(), it->second.end());
        };
        push_preds(b_pc);
        while (!work.empty()) {
            uint64_t p = work.back();
            work.pop_back();
            if (!seen.insert(p).second) continue;
            if (seen.size() > 20000) return false;
            uint32_t w = in.word(p);
            uint64_t imm;
            if (is_cmp_imm(w, idx, imm)) {
                if (found && imm != imm_out) return false;
                imm_out = imm;
                found = true;
                continue;
            }
            if (sets_flags(w) || writes_reg(w, idx) || p == fstart) return false;
            push_preds(p);
        }
        return found;
    }

    bool find_bound(int idx, uint64_t pc, uint64_t& count) const {
        int cond = -1;
        for (int k = 1; k <= kWindow; k++) {
            uint64_t p = pc - 4 * k;
            if (p < fstart) return false;
            uint32_t w = in.word(p);
            uint64_t imm;
            if ((w & 0xFF000010) == 0x54000000 && cond < 0) {
                cond = w & 15;
                // The comparison may sit in another block when the branch starts a block.
                if (cmp_reaching(idx, p, imm)) return count_from(cond, imm, count);
            }
            if (is_cmp_imm(w, idx, imm)) return count_from(cond, imm, count);
            if (writes_reg(w, idx)) {
                if ((w & 0x7FE0FFE0) == 0x2A0003E0 && (int)(w & 31) == idx) {  // MOV wI, wJ / xI, xJ: follow the copy
                    idx = (w >> 16) & 31;
                    continue;
                }
                if ((w & 0xFFFFFC00) == 0x92407C00 && (int)(w & 31) == idx) {  // AND xI, xJ, #0xffffffff (zero-extend)
                    idx = (w >> 5) & 31;
                    continue;
                }
                return false;
            }
        }
        return false;
    }
};

}  // namespace

bool is_indirect_tail_call(const JumpTableInput& in, uint64_t fstart, uint64_t br_pc) {
    Ctx cx{in, fstart, fstart};
    uint64_t d = cx.find_def((in.word(br_pc) >> 5) & 31, br_pc);
    if (!d) return false;
    uint32_t w = in.word(d);
    // LDR Xt, [Xn, #imm] (unsigned offset), LDUR, or pre/post-indexed: a pointer loaded from an
    // object, vtable or GOT slot. Register-offset loads are excluded (could be pointer tables).
    return (w & 0xFFC00000) == 0xF9400000 || (w & 0xFFE00000) == 0xF8400000;
}

bool resolve_jump_table(const JumpTableInput& in, uint64_t fstart, uint64_t fend, uint64_t br_pc,
                        std::vector<uint64_t>& targets, const char** why) {
#define FAIL(r) do { if (why) *why = r; return false; } while (0)
    Ctx cx{in, fstart, fend};
    uint32_t brw = in.word(br_pc);
    int rd = (brw >> 5) & 31;
    uint64_t d = cx.find_def(rd, br_pc);
    if (!d) FAIL("no def of target");
    uint32_t w = in.word(d);
    for (int hop = 0; hop < 4 && (w & 0xFFE0FFE0) == 0xAA0003E0; hop++) {  // MOV Xd, Xm: follow the copy
        d = cx.find_def((w >> 16) & 31, d);
        if (!d) FAIL("no def of target");
        w = in.word(d);
    }

    int ra, rb, shift;
    bool add_signed32 = false;
    if ((w & 0xFFE00000) == 0x8B000000) {  // ADD Xd, Xa, Xb, LSL #s
        ra = (w >> 5) & 31;
        rb = (w >> 16) & 31;
        shift = (w >> 10) & 0x3F;
    } else if ((w & 0xFFE00000) == 0x8B200000) {  // ADD Xd, Xa, Wb, {S,U}XTW #s
        int option = (w >> 13) & 7;
        if (option != 6 && option != 2 && option != 3 && option != 7) FAIL("add extend");
        ra = (w >> 5) & 31;
        rb = (w >> 16) & 31;
        shift = (w >> 10) & 7;
        add_signed32 = option == 6;
    } else {
        FAIL("target not add");
    }

    uint64_t ld = cx.find_def(rb, d);
    if (!ld) FAIL("no def of entry");
    uint32_t lw = in.word(ld);
    if ((lw & 0x3B200C00) != 0x38200800 || ((lw >> 26) & 1)) FAIL("entry not reg-offset load");  // load, register offset
    int size = lw >> 30, opc = (lw >> 22) & 3, option = (lw >> 13) & 7, S = (lw >> 12) & 1;
    if (opc == 0 || (opc == 2 && size == 3) || !(option & 2)) FAIL("entry load form");
    if (size > 0 && !S) FAIL("unscaled index");  // index must be scaled by the entry size
    int esize = 1 << size;
    bool entry_signed = opc >= 2 || add_signed32;
    int tbl = (lw >> 5) & 31, idx = (lw >> 16) & 31;

    std::set<uint64_t> tables, bases;
    uint64_t count;
    if (!cx.const_any(tbl, ld, tables)) FAIL("table not constant");
    if (ra == tbl) bases = tables;
    else if (!cx.const_any(ra, d, bases)) FAIL("base not constant");
    // Without a recognised bounds check, read entries up to the first one that cannot be a target
    // (outside the function or misaligned). Every real entry is a valid target, so the entries read
    // are a superset of the real table: at worst a few extra labels, never a missing case.
    bool bounded = cx.find_bound(idx, ld, count);
    if (!bounded) count = kMaxScan;
    if (ra == tbl ? false : tables.size() * bases.size() > 16) FAIL("too many tables");

    std::set<uint64_t> uniq;
    for (uint64_t table : tables)
        for (uint64_t base : bases) {
            if (ra == tbl && base != table) continue;
            uint64_t i = 0;
            for (; i < count; i++) {
                uint64_t raw;
                bool ok = in.read(table + i * esize, esize, raw);
                uint64_t t = 0;
                if (ok) {
                    int64_t e = entry_signed ? sext(raw, esize * 8) : (int64_t)raw;
                    if (add_signed32) e = (int64_t)(int32_t)e;
                    t = base + ((uint64_t)e << shift);
                    ok = t >= fstart && t < fend && !(t & 3);
                }
                if (!ok) {
                    if (bounded) FAIL("target outside function");
                    break;
                }
                uniq.insert(t);
            }
            if (!bounded && (i == 0 || i == count)) FAIL("no bound");
        }
    targets.assign(uniq.begin(), uniq.end());
    return !targets.empty();
#undef FAIL
}

bool is_computed_jump(const JumpTableInput& in, uint64_t fstart, uint64_t fend, uint64_t br_pc) {
    Ctx cx{in, fstart, fend};
    int r = (in.word(br_pc) >> 5) & 31;
    uint64_t pc = br_pc, v;
    for (int hop = 0; hop < 8; hop++) {
        if (cx.const_value(r, pc, v)) return false;  // a constant: listed by code_addresses if in this function
        uint64_t d = cx.find_def(r, pc);
        if (!d) return false;  // value from the caller or from far away: not derived from a local address
        uint32_t w = in.word(d);
        if ((w & 0x7FE0FFE0) == 0x2A0003E0 || (w & 0xFFE0FFE0) == 0xAA0003E0) {  // MOV: follow the copy
            r = (w >> 16) & 31;
            pc = d;
            continue;
        }
        uint32_t op0 = (w >> 25) & 0xF;
        if ((op0 & 0b0101) == 0b0100 && !((w >> 26) & 1)) return false;  // loaded from memory
        if ((w & 0xFC000000) == 0x94000000 || (w & 0xFFFFFC1F) == 0xD63F0000) return false;  // result of a call
        return true;  // arithmetic: could be a local address plus an offset
    }
    return true;
}

void code_addresses(const JumpTableInput& in, uint64_t fstart, uint64_t fend, std::set<uint64_t>& out) {
    Ctx cx{in, fstart, fend};
    for (uint64_t p = fstart; p < fend; p += 4) {
        uint32_t w = in.word(p);
        uint64_t v;
        bool adr = (w & 0x9F000000) == 0x10000000, add = (w & 0xFF800000) == 0x91000000;
        if (!adr && !add) continue;
        if (cx.const_value(w & 31, p + 4, v) && v >= fstart && v < fend && !(v & 3)) out.insert(v);
    }
}

}  // namespace b3
