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

#include "emit_util.hpp"

namespace b3 {
using namespace util;
namespace {

constexpr int kWindow = 40;         // instructions searched backwards for the jump sequence itself
constexpr int kConstWindow = 400;   // table/base addresses may be hoisted far above (e.g. out of a loop)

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

struct Ctx {
    const JumpTableInput& in;
    uint64_t fstart;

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

    // Number of table entries from the bounds check guarding index register `idx`.
    bool find_bound(int idx, uint64_t pc, uint64_t& count) const {
        int cond = -1;
        for (int k = 1; k <= kWindow; k++) {
            uint64_t p = pc - 4 * k;
            if (p < fstart) return false;
            uint32_t w = in.word(p);
            if ((w & 0xFF000010) == 0x54000000 && cond < 0) cond = w & 15;
            if ((w & 0x7F80001F) == 0x7100001F && (int)((w >> 5) & 31) == idx) {  // CMP wI/xI, #imm
                uint64_t imm = (w >> 10) & 0xFFF;
                if ((w >> 22) & 1) imm <<= 12;
                if (cond == 8 || cond == 9) count = imm + 1;       // HI / LS
                else if (cond == 2 || cond == 3) count = imm;      // HS / LO
                else return false;
                return count > 0 && count <= 4096;
            }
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
    Ctx cx{in, fstart};
    uint64_t d = cx.find_def((in.word(br_pc) >> 5) & 31, br_pc);
    if (!d) return false;
    uint32_t w = in.word(d);
    // LDR Xt, [Xn, #imm] (unsigned offset), LDUR, or pre/post-indexed: a pointer loaded from an
    // object, vtable or GOT slot. Register-offset loads are excluded (could be pointer tables).
    return (w & 0xFFC00000) == 0xF9400000 || (w & 0xFFE00000) == 0xF8400000;
}

bool resolve_jump_table(const JumpTableInput& in, uint64_t fstart, uint64_t fend, uint64_t br_pc,
                        std::vector<uint64_t>& targets) {
    Ctx cx{in, fstart};
    uint32_t brw = in.word(br_pc);
    int rd = (brw >> 5) & 31;
    uint64_t d = cx.find_def(rd, br_pc);
    if (!d) return false;
    uint32_t w = in.word(d);

    int ra, rb, shift;
    bool add_signed32 = false;
    if ((w & 0xFFE00000) == 0x8B000000) {  // ADD Xd, Xa, Xb, LSL #s
        ra = (w >> 5) & 31;
        rb = (w >> 16) & 31;
        shift = (w >> 10) & 0x3F;
    } else if ((w & 0xFFE00000) == 0x8B200000) {  // ADD Xd, Xa, Wb, {S,U}XTW #s
        int option = (w >> 13) & 7;
        if (option != 6 && option != 2 && option != 3 && option != 7) return false;
        ra = (w >> 5) & 31;
        rb = (w >> 16) & 31;
        shift = (w >> 10) & 7;
        add_signed32 = option == 6;
    } else {
        return false;
    }

    uint64_t ld = cx.find_def(rb, d);
    if (!ld) return false;
    uint32_t lw = in.word(ld);
    if ((lw & 0x3B200C00) != 0x38200800 || ((lw >> 26) & 1)) return false;  // load, register offset
    int size = lw >> 30, opc = (lw >> 22) & 3, option = (lw >> 13) & 7, S = (lw >> 12) & 1;
    if (opc == 0 || (opc == 2 && size == 3) || !(option & 2)) return false;
    if (size > 0 && !S) return false;  // index must be scaled by the entry size
    int esize = 1 << size;
    bool entry_signed = opc >= 2 || add_signed32;
    int tbl = (lw >> 5) & 31, idx = (lw >> 16) & 31;

    uint64_t table, base, count;
    if (!cx.const_value(tbl, ld, table)) return false;
    if (ra == tbl) base = table;
    else if (!cx.const_value(ra, d, base)) return false;
    if (!cx.find_bound(idx, ld, count)) return false;

    std::set<uint64_t> uniq;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t raw;
        if (!in.read(table + i * esize, esize, raw)) return false;
        int64_t e = entry_signed ? sext(raw, esize * 8) : (int64_t)raw;
        if (add_signed32) e = (int64_t)(int32_t)e;
        uint64_t t = base + ((uint64_t)e << shift);
        if (t < fstart || t >= fend || (t & 3)) return false;
        uniq.insert(t);
    }
    targets.assign(uniq.begin(), uniq.end());
    return !targets.empty();
}

}  // namespace b3
